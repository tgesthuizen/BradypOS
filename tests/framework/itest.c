#include "itest.h"

#include <l4/ipc.h>
#include <l4/schedule.h>
#include <stddef.h>

/*
 * See itest.h for the protocol description and the thread-model notes.
 *
 * Implementation notes:
 * - Output goes directly to the PL011 UART0 registers. The rp2040js
 *   emulator forwards every UARTDR write to stdout, and on real hardware
 *   the pl011 driver (usr/pl011) has already initialized UART0 at boot.
 * - L4_my_utcb() is overridden (the libl4 default is weak) to resolve the
 *   calling thread's UTCB from its stack pointer, like usr/root does.
 */

#define ITEST_UART0_BASE 0x40034000u
#define ITEST_UART_DR 0x00u
#define ITEST_UART_FR 0x18u
#define ITEST_UART_FR_TXFF (1u << 5)

/* UTCB stride inside the binary's 512-byte __utcb page. sizeof(L4_utcb_t)
 * is 140 bytes, so 160 leaves room for the kernel's 160-byte checks. */
#define ITEST_UTCB_STRIDE 160u

/* Message label used by children to report completion to their parent
 * (itest_thread_join). Test-specific labels must not use this value. */
#define ITEST_LABEL_THREAD_DONE 0xD0Eu

/* Root protocol: exit notification sent to the pager (root) when the
 * main thread finishes all cases. Root forwards it to the thread that
 * spawned us via ROOT_SPAWN (e.g. the sequential test driver).
 * Must match ROOT_EXIT_NOTIFY in usr/root/include/root.h. */
#define ITEST_ROOT_EXIT_NOTIFY 0x50u

extern L4_utcb_t __utcb;

enum slot_state
{
    SLOT_FREE = 0,
    SLOT_STARTING,
    SLOT_RUNNING,
    SLOT_DONE,
};

struct itest_slot
{
    unsigned char *stack_base;
    unsigned stack_size;
    L4_utcb_t *utcb;
    itest_thread_fn fn;
    void *arg;
    L4_thread_id parent_id;
    L4_thread_id tid;
    volatile int exit_code;
    volatile enum slot_state state;
};

static struct itest_slot slots[ITEST_MAX_THREADS];

static unsigned char child_stacks[ITEST_MAX_THREADS - 1][ITEST_CHILD_STACK_SIZE]
    __attribute__((aligned(32)));

static char line_buf[192];

static bool current_failed;
static const char *current_detail;

/* ------------------------------------------------------------------------- */
/* UART output                                                               */
/* ------------------------------------------------------------------------- */

static void uart_putc(char c)
{
    volatile unsigned *const uart_fr =
        (volatile unsigned *)(ITEST_UART0_BASE + ITEST_UART_FR);
    volatile unsigned *const uart_dr =
        (volatile unsigned *)(ITEST_UART0_BASE + ITEST_UART_DR);
    while ((*uart_fr & ITEST_UART_FR_TXFF) != 0)
    {
    }
    *uart_dr = (unsigned)(unsigned char)c;
}

void itest_print_line(const char *line)
{
    /* Userspace threads run privileged (the kernel never sets
     * CONTROL.nPRIV), so masking interrupts here keeps the whole line
     * atomic with respect to every other thread in the system. The leading
     * newline makes sure the line starts at a line boundary even if another
     * thread left a partial line on the UART. */
    asm volatile("cpsid i" ::: "memory");
    uart_putc('\n');
    for (const char *p = line; *p != '\0'; ++p)
        uart_putc(*p);
    uart_putc('\n');
    asm volatile("cpsie i" ::: "memory");
}

static char *append_str(char *p, const char *s)
{
    while (*s != '\0')
        *p++ = *s++;
    return p;
}

static char *append_uint(char *p, unsigned v)
{
    char tmp[10];
    unsigned n = 0;
    if (v == 0)
    {
        *p++ = '0';
        return p;
    }
    while (v != 0)
    {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (n != 0)
        *p++ = tmp[--n];
    return p;
}

static char *append_hex(char *p, unsigned v)
{
    *p++ = '0';
    *p++ = 'x';
    for (int shift = 28; shift >= 0; shift -= 4)
    {
        const unsigned digit = (v >> shift) & 0xf;
        *p++ = (char)(digit < 10 ? '0' + digit : 'a' + digit - 10);
    }
    return p;
}

/* Diagnostic helper: prints "<prefix><value in hex>" as a line. */
void itest_print_hex_line(const char *prefix, unsigned value)
{
    char *p = line_buf;
    p = append_str(p, prefix);
    p = append_hex(p, value);
    *p = '\0';
    itest_print_line(line_buf);
}

/* ------------------------------------------------------------------------- */
/* Per-thread UTCB resolution                                                */
/* ------------------------------------------------------------------------- */

static struct itest_slot *find_slot_by_sp(void)
{
    register unsigned char *const sp asm("sp");
    for (unsigned i = 1; i < ITEST_MAX_THREADS; ++i)
    {
        if (slots[i].state != SLOT_FREE && sp >= slots[i].stack_base &&
            sp < slots[i].stack_base + slots[i].stack_size)
        {
            return &slots[i];
        }
    }
    return NULL;
}

/* Strong override of the weak default in lib/l4/utcb.c. The main thread
 * always uses the binary's __utcb symbol; children use their slot UTCB. */
L4_utcb_t *L4_my_utcb(void)
{
    struct itest_slot *const slot = find_slot_by_sp();
    return slot != NULL ? slot->utcb : &__utcb;
}

/* ------------------------------------------------------------------------- */
/* Thread helpers                                                            */
/* ------------------------------------------------------------------------- */

static unsigned get_got(void)
{
    unsigned got;
    asm volatile("mov %0, r9" : "=r"(got));
    return got;
}

static void park_forever(void) __attribute__((noreturn));
static void park_forever(void)
{
    /* Block receiving from ourselves: nobody ever sends to us, and a
     * L4_never timeout registers no kalarm event, so this parks the thread
     * without consuming CPU time. */
    L4_thread_id from;
    while (1)
        L4_ipc(L4_NILTHREAD, L4_my_global_id(), L4_timeouts(L4_never, L4_never),
               &from);
}

/* Send ROOT_EXIT_NOTIFY to the pager (root) and delete our own thread.
 * Used by the main thread after all cases have run, so that a sequential
 * test driver (which spawned us via ROOT_SPAWN) is notified and can
 * proceed to the next suite. Deleting the thread frees the TCB slot.
 *
 * Child threads still use park_forever() — they are joined and deleted
 * by the main thread before it exits. */
static void itest_main_exit(int code) __attribute__((noreturn));
static void itest_main_exit(int code)
{
    const L4_thread_id pager = L4_my_utcb()->t_pager;
    if (pager != L4_NILTHREAD)
    {
        L4_set_msg_tag((L4_msg_tag_t){
            .u = 1, .t = 0, .flags = 0, .label = ITEST_ROOT_EXIT_NOTIFY});
        L4_load_mr(1, (unsigned)code);
        L4_thread_id from;
        /* Blocking send: the exit code MUST be delivered.  A non-blocking
         * send could silently fail if root is momentarily busy, losing
         * the exit code and hanging the sequential driver forever. */
        L4_ipc(pager, L4_NILTHREAD, L4_timeouts(L4_never, L4_zero_time), &from);
    }
    /* Delete own thread to free the TCB slot for the next suite. */
    L4_thread_control(L4_my_global_id(), L4_NILTHREAD, (L4_thread_id)-1,
                      (L4_thread_id)-1, (void *)-1);
    park_forever(); /* in case the delete fails */
}

static void itest_thread_finish(struct itest_slot *slot, int code)
    __attribute__((noreturn));

static void itest_thread_entry_c(void) __attribute__((noreturn, used));
static void itest_thread_entry_c(void)
{
    struct itest_slot *const slot = find_slot_by_sp();
    if (slot == NULL)
        park_forever();
    const itest_thread_fn fn = slot->fn;
    void *const arg = slot->arg;
    fn(arg);
    itest_thread_finish(slot, slot->exit_code);
}

/* Entry point for child threads. The kernel's pager start protocol leaves
 * SP pointing at the two words the parent prepared: [SP] = child UTCB,
 * [SP + 4] = GOT base (r9). */
__attribute__((naked)) static void itest_thread_trampoline(void)
{
    asm volatile("pop {r0, r1}\n\t"
                 "movs r9, r1\n\t"
                 "bl %c[entry]\n\t"
                 :
                 : [entry] ""(itest_thread_entry_c));
}

static void itest_thread_finish(struct itest_slot *slot, int code)
{
    slot->exit_code = code;
    slot->state = SLOT_DONE;
    /* Notify the parent; itest_thread_join() receives this message. If the
     * parent is not ready yet we block until it joins. */
    L4_set_msg_tag((L4_msg_tag_t){
        .u = 1, .t = 0, .flags = 0, .label = ITEST_LABEL_THREAD_DONE});
    L4_load_mr(1, (unsigned)code);
    L4_thread_id from;
    L4_ipc(slot->parent_id, L4_NILTHREAD, L4_timeouts(L4_never, L4_never),
           &from);
    park_forever();
}

void itest_thread_exit(int code)
{
    struct itest_slot *const slot = find_slot_by_sp();
    if (slot == NULL)
        park_forever();
    itest_thread_finish(slot, code);
}

L4_thread_id itest_thread_spawn(unsigned slot, itest_thread_fn fn, void *arg)
{
    if (slot == 0 || slot >= ITEST_MAX_THREADS ||
        slots[slot].state != SLOT_FREE)
    {
        return L4_NILTHREAD;
    }
    struct itest_slot *const s = &slots[slot];
    const L4_thread_id my_id = L4_my_global_id();
    if (my_id == L4_NILTHREAD)
        return L4_NILTHREAD;
    const L4_thread_id child_id =
        L4_global_id(L4_thread_no(my_id) + ITEST_THREAD_NO_STRIDE * slot, 1);

    s->fn = fn;
    s->arg = arg;
    s->exit_code = 0;
    s->parent_id = my_id;
    s->utcb =
        (L4_utcb_t *)((unsigned char *)&__utcb + ITEST_UTCB_STRIDE * slot);
    s->stack_base = child_stacks[slot - 1];
    s->stack_size = ITEST_CHILD_STACK_SIZE;
    s->tid = child_id;
    s->state = SLOT_STARTING;

    /* Create the thread in our own address space with us as scheduler and
     * pager. The UTCB location must lie inside the 512-byte UTCB fpage that
     * root assigned to this binary (checked by the kernel). */
    if (L4_thread_control(child_id, my_id, my_id, my_id, s->utcb) != 1)
        goto fail;
    /* The create path does not initialize the child's UTCB. Re-invoking
     * thread-control on the now-existing thread takes the modify path,
     * which calls write_utcb() and fills in global_id, pager, ... */
    if (L4_thread_control(child_id, my_id, my_id, my_id, s->utcb) != 1)
        goto fail_delete;

    /* Pager start protocol: the kernel starts a TS_ACTIVE thread when its
     * pager sends a message with tag u=2, label=0, mr[1]=entry point and
     * mr[2]=stack pointer. The kernel places the new thread's exception
     * frame *below* mr[2], so after the exception return SP == mr[2] and
     * the trampoline pops {utcb, got} from there. Leave 8 bytes of headroom
     * above the pair so SP always stays strictly inside the stack. */
    unsigned *const top = (unsigned *)(s->stack_base + s->stack_size);
    unsigned *const sp = top - 4;
    sp[0] = (unsigned)s->utcb;
    sp[1] = get_got();

    /* The child cannot run before the start message has been sent, so it
     * is safe to publish the slot state now. */
    s->state = SLOT_RUNNING;
    L4_set_msg_tag((L4_msg_tag_t){.u = 2, .t = 0, .flags = 0, .label = 0});
    L4_load_mr(1, (unsigned)&itest_thread_trampoline);
    L4_load_mr(2, (unsigned)sp);
    L4_thread_id from;
    const L4_msg_tag_t tag = L4_ipc(
        child_id, L4_NILTHREAD, L4_timeouts(L4_zero_time, L4_zero_time), &from);
    if (L4_ipc_failed(tag))
        goto fail_delete;
    return child_id;

fail_delete:
    L4_thread_control(child_id, L4_NILTHREAD, L4_NILTHREAD, L4_NILTHREAD,
                      (void *)-1);
fail:
    s->state = SLOT_FREE;
    return L4_NILTHREAD;
}

int itest_thread_join(unsigned slot)
{
    if (slot == 0 || slot >= ITEST_MAX_THREADS)
        return -1;
    struct itest_slot *const s = &slots[slot];
    if (s->state != SLOT_RUNNING && s->state != SLOT_DONE)
        return -1;
    L4_thread_id from;
    const L4_msg_tag_t tag =
        L4_ipc(L4_NILTHREAD, s->tid, L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(tag) || tag.label != ITEST_LABEL_THREAD_DONE)
        return -1;
    unsigned code;
    L4_store_mr(1, &code);
    s->state = SLOT_DONE;
    return (int)code;
}

bool itest_thread_delete(unsigned slot)
{
    if (slot == 0 || slot >= ITEST_MAX_THREADS)
        return false;
    struct itest_slot *const s = &slots[slot];
    if (s->state == SLOT_FREE)
        return false;
    /* dest exists + nil space specifier => delete */
    const unsigned ret = L4_thread_control(s->tid, L4_NILTHREAD, L4_NILTHREAD,
                                           L4_NILTHREAD, (void *)-1);
    if (ret != 1)
        return false;
    s->state = SLOT_FREE;
    return true;
}

/* ------------------------------------------------------------------------- */
/* Timing helpers                                                            */
/* ------------------------------------------------------------------------- */

unsigned long itest_clock(void) { return (unsigned long)L4_system_clock().raw; }

/* ------------------------------------------------------------------------- */
/* Test case runner                                                          */
/* ------------------------------------------------------------------------- */

void itest_check(bool condition, const char *detail)
{
    if (!condition && !current_failed)
    {
        current_failed = true;
        current_detail = detail;
    }
}

static void report_case_result(const char *suite, const char *case_name)
{
    char *p = line_buf;
    p = append_str(p, "TEST ");
    p = append_str(p, suite);
    *p++ = '.';
    p = append_str(p, case_name);
    if (current_failed)
    {
        p = append_str(p, " FAIL ");
        p = append_str(p, current_detail != NULL ? current_detail
                                                 : "check-failed");
    }
    else
    {
        p = append_str(p, " PASS");
    }
    *p = '\0';
    itest_print_line(line_buf);
}

void itest_run(const char *suite, const struct itest_case *cases,
               unsigned count)
{
    if (L4_my_global_id() == L4_NILTHREAD)
    {
        /* The kernel/root never initialized our UTCB; nothing can work. */
        char *p = line_buf;
        p = append_str(p, "TEST ");
        p = append_str(p, suite);
        p = append_str(p, ".init FAIL utcb-not-initialized");
        *p = '\0';
        itest_print_line(line_buf);
        p = line_buf;
        p = append_str(p, "ITEST-DONE ");
        p = append_str(p, suite);
        p = append_str(p, " 0 ");
        p = append_uint(p, count + 1);
        *p = '\0';
        itest_print_line(line_buf);
        park_forever();
    }

    /* Announce the case list so the host runner knows what to expect. */
    char *p = line_buf;
    p = append_str(p, "ITEST-CASES ");
    p = append_str(p, suite);
    for (unsigned i = 0; i < count; ++i)
    {
        *p++ = ' ';
        p = append_str(p, cases[i].name);
    }
    *p = '\0';
    itest_print_line(line_buf);

    unsigned passed = 0;
    unsigned failed = 0;
    for (unsigned i = 0; i < count; ++i)
    {
        current_failed = false;
        current_detail = NULL;
        cases[i].fn();
        if (current_failed)
            ++failed;
        else
            ++passed;
        report_case_result(suite, cases[i].name);
    }

    /* Cases must clean up their children (join + delete). Report any
     * leaked child thread as a failure so the tcb slot does not silently
     * stay allocated (the kernel only has 16 thread slots). */
    for (unsigned slot = 1; slot < ITEST_MAX_THREADS; ++slot)
    {
        if (slots[slot].state == SLOT_RUNNING || slots[slot].state == SLOT_DONE)
        {
            char *q = line_buf;
            q = append_str(q, "TEST ");
            q = append_str(q, suite);
            q = append_str(q, ".cleanup FAIL child-thread-leaked");
            *q = '\0';
            itest_print_line(line_buf);
            ++failed;
            itest_thread_delete(slot);
        }
    }

    p = line_buf;
    p = append_str(p, "ITEST-DONE ");
    p = append_str(p, suite);
    *p++ = ' ';
    p = append_uint(p, passed);
    *p++ = ' ';
    p = append_uint(p, failed);
    *p = '\0';
    itest_print_line(line_buf);

    /* Notify the pager (root) so a sequential driver can proceed to the
     * next suite, then delete our thread to free the TCB slot. */
    itest_main_exit(failed > 0 ? 1 : 0);
}

/* ------------------------------------------------------------------------- */
/* crt0                                                                      */
/* ------------------------------------------------------------------------- */

/* Program entry point, reached via the kernel's pager start protocol with
 * SP pointing at {utcb, got} (see usr/root/exec.c). r1 holds the GOT base,
 * which PIE code keeps in r9. */
__attribute__((naked)) void _start(void)
{
    asm volatile("pop {r0, r1}\n\t"
                 "movs r9, r1\n\t"
                 "movs r2, #0\n\t"
                 "movs lr, r2\n\t"
                 "bl %c[suite_main]\n\t"
                 :
                 : [suite_main] ""(itest_suite_main));
}
