#include "itest.h"

#include <l4/ipc.h>
#include <l4/schedule.h>
#include <service.h>
#include <stddef.h>
#include <string.h>
#include <term.h>

/*
 * See itest.h for the protocol description and the thread-model notes.
 *
 * Implementation notes:
 * - Output goes through the term service (the pl011 driver, usr/pl011)
 *   via IPC -- tests never touch UART hardware directly; the UART driver
 *   owns that device. The rp2040js emulator forwards every UARTDR write
 *   to stdout, so the host runner sees the same byte stream as before.
 * - L4_my_utcb() is overridden (the libl4 default is weak) to resolve the
 *   calling thread's UTCB from its stack pointer, like usr/root does.
 */

/* Message label used by children to report completion to their parent
 * (itest_thread_join). Test-specific labels must not use this value. */
#define ITEST_LABEL_THREAD_DONE 0xD0Eu

/* Root protocol: exit notification sent to the pager (root) when the
 * main thread finishes all cases. Root forwards it to the thread that
 * spawned us via ROOT_SPAWN (e.g. the sequential test driver).
 * Must match ROOT_EXIT_NOTIFY in usr/root/include/root.h. */
#define ITEST_ROOT_EXIT_NOTIFY 0x50u

/* Root protocol: raw thread lifecycle ops. Unprivileged suite mains
 * may not invoke
 * ThreadControl/SpaceControl themselves (L4 X.2 §2.4/§2.5), so the
 * framework asks root to perform the narrow create/delete operations.
 * Must match usr/root/include/root.h. */
#define ITEST_ROOT_THREAD_CREATE 0x53u
#define ITEST_ROOT_THREAD_DELETE 0x54u
#define ITEST_ROOT_THREAD_CREATE_CALLER_AS 0u
#define ITEST_ROOT_THREAD_CREATE_FRESH_AS 1u
/* Reply labels, must match enum root_thread_return_codes. */
#define ITEST_ROOT_ERROR 2u
#define ITEST_ROOT_THREAD_CREATE_RET 4u
#define ITEST_ROOT_THREAD_DELETE_RET 5u

extern L4_utcb_t __utcb;

static bool running_privileged(void); /* defined with L4_my_utcb below */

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

/* Maximum content bytes of one protocol line. Each line is emitted as a
 * single TERM_WRITE message framed with a leading and a trailing newline,
 * and pl011's acceptor (usr/pl011/pl011.c, IPC_BUFFER_SIZE) rejects string
 * items larger than the posted acceptor length, so content + 2 framing
 * bytes must fit the acceptor: 126 + 2 = 128. Longer logical lines are
 * wrapped into multiple physical lines by the emitters below; every
 * physical line is complete and self-describing, so concurrent printers
 * can only interleave at line boundaries, which the host runner parses
 * line by line. */
#define ITEST_LINE_MAX 126u

static char line_buf[ITEST_LINE_MAX + 1];

static bool current_failed;
static const char *current_detail;

/* ------------------------------------------------------------------------- */
/* Term service output                                                       */
/* ------------------------------------------------------------------------- */

/* Maximum bytes per TERM_WRITE message: one framed line (ITEST_LINE_MAX
 * content + 2 newline framing bytes). Must stay <= pl011's IPC_BUFFER_SIZE
 * -- the kernel rejects larger string items with message_overflow. Longer
 * writes are chunked; lines that fit in one chunk are emitted as a single
 * IPC and therefore cannot interleave with output from other threads or
 * binaries (pl011 processes one message at a time). */
#define ITEST_TERM_CHUNK (ITEST_LINE_MAX + 2u)

/* Root's well-known thread id -- the same constant usr/pl011 uses for
 * SERV_REGISTER. Using it instead of __utcb.t_pager keeps service
 * discovery working even before this binary's UTCB is initialized. */
#define ITEST_ROOT_THREAD L4_global_id(L4_USER_THREAD_START, 1)

static L4_thread_id term_service;

static L4_thread_id fetch_term_service(void)
{
    union
    {
        char c[4];
        unsigned u;
    } name;
    memcpy(&name.c, "term", sizeof(name.c));
    L4_load_mr(
        SERV_GET_OP,
        (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = SERV_GET}.raw);
    L4_load_mr(SERV_GET_NAME, name.u);
    L4_thread_id from;
    const L4_msg_tag_t tag = L4_ipc(ITEST_ROOT_THREAD, ITEST_ROOT_THREAD,
                                    L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(tag) || tag.label != SERV_GET_RET || tag.u != 1 ||
        tag.t != 0)
    {
        return L4_NILTHREAD;
    }
    unsigned tid;
    L4_store_mr(SERV_GET_RET_TID, &tid);
    return (L4_thread_id)tid;
}

static void ensure_term_service(void)
{
    /* pl011 registers "term" with root during its startup; if we were
     * spawned before it ran, retry until it shows up. Yielding is
     * required so pl011 gets scheduled (the scheduler is cooperative). */
    while (L4_is_nil_thread(term_service))
    {
        term_service = fetch_term_service();
        if (L4_is_nil_thread(term_service))
            L4_yield();
    }
}

/* Sends `size` bytes at `buf` to the term-protocol server `server` as
 * chunked TERM_WRITE messages. Returns true when the server accepted all
 * bytes, false on IPC errors, protocol violations, or when the server
 * kept replying 0 bytes past the retry budget of include/term.h.
 *
 * A 0-byte reply is transient, not an error: the server's TX path is
 * non-blocking (it fills the HW TX FIFO once and replies with the count
 * actually written), so the reply is 0 whenever clients emit faster than
 * the baud rate drains the FIFO. Giving up there silently drops output,
 * so yield (letting the UART drain and other threads run) and retry
 * within the time-based budget of include/term.h. */
static bool term_write_to(L4_thread_id server, const char *buf, size_t size)
{
    unsigned zero_replies = 0;
    unsigned long stall_start = 0;
    while (size)
    {
        const size_t chunk = size > ITEST_TERM_CHUNK ? ITEST_TERM_CHUNK : size;
        L4_load_mr(
            TERM_WRITE_OP,
            (L4_msg_tag_t){.u = 1, .t = 2, .flags = 0, .label = TERM_WRITE}
                .raw);
        L4_load_mr(TERM_WRITE_FLAGS, 0);
        const struct L4_simple_string_item item = {.c = 0,
                                                   .type =
                                                       L4_data_type_string_item,
                                                   .compound = 0,
                                                   .length = chunk,
                                                   .ptr = (unsigned)buf};
        L4_load_string_item(TERM_WRITE_BUF, &item);
        L4_thread_id from;
        const L4_msg_tag_t answer =
            L4_ipc(server, server, L4_timeouts(L4_never, L4_never), &from);
        if (L4_ipc_failed(answer) || answer.label != TERM_WRITE_RET)
        {
            return false;
        }
        unsigned written;
        L4_store_mr(TERM_WRITE_RET_SIZE, &written);
        if (written > chunk)
        {
            /* Protocol violation: the server claims to have written more
             * bytes than we sent. */
            return false;
        }
        if (written == 0)
        {
            if (zero_replies == 0)
                stall_start = (unsigned long)L4_system_clock().raw;
            ++zero_replies;
            if (term_write_retry_exhausted(zero_replies, stall_start))
            {
                return false;
            }
            L4_yield();
            continue;
        }
        zero_replies = 0;
        buf += written;
        size -= written;
    }
    return true;
}

static bool term_write(const char *buf, size_t size)
{
    ensure_term_service();
    return term_write_to(term_service, buf, size);
}

/* Test hook: same client logic as the framework's own output path, but
 * against an explicit server thread. Lets suites exercise the 0-byte
 * retry policy against a mock term server -- the real pl011 never
 * replies 0 on the rp2040js emulator, whose UART drains instantly. See
 * itest.h. */
bool itest_term_write_to(L4_thread_id server, const char *buf, size_t size)
{
    return term_write_to(server, buf, size);
}

/* Defined below; used by itest_print_line to fail loudly when the term
 * service persistently refuses output. */
static void park_forever(void) __attribute__((noreturn));

void itest_print_line(const char *line)
{
    /* Frame the line with newlines (leading one keeps the line on a line
     * boundary even if a previous writer left a partial line) and emit it
     * through the term service as a single message. Callers bound their
     * lines to ITEST_LINE_MAX; cap defensively here as well. Printing
     * happens from one thread at a time per binary -- child threads report
     * to their parent via IPC instead of printing. The byte stream is
     * identical to the old direct-UART output. */
    static char frame[ITEST_LINE_MAX + 2];
    size_t n = strlen(line);
    if (n > ITEST_LINE_MAX)
        n = ITEST_LINE_MAX;
    frame[0] = '\n';
    memcpy(frame + 1, line, n);
    frame[n + 1] = '\n';
    if (!term_write(frame, n + 2))
    {
        /* The term service kept refusing the write (IPC error or the
         * retry budget of include/term.h expired).
         * Dropping the line could hide a FAIL from the host runner and
         * let a broken suite pass, so fail loudly instead: parking makes
         * the runner time out and report the suite as failed. */
        park_forever();
    }
}

/* Bounds-checked line building: all append helpers take the end of the
 * line buffer and never write past it. Callers write the terminating NUL
 * at the returned pointer, which is <= end; line_buf has one spare byte
 * beyond ITEST_LINE_MAX for that NUL. */
static char *append_str(char *p, const char *end, const char *s)
{
    while (*s != '\0' && p < end)
        *p++ = *s++;
    return p;
}

static char *append_char(char *p, const char *end, char c)
{
    if (p < end)
        *p++ = c;
    return p;
}

static char *append_uint(char *p, const char *end, unsigned v)
{
    char tmp[10];
    unsigned n = 0;
    if (v == 0)
        return append_char(p, end, '0');
    while (v != 0)
    {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (n != 0)
        p = append_char(p, end, tmp[--n]);
    return p;
}

static char *append_hex(char *p, const char *end, unsigned v)
{
    p = append_char(p, end, '0');
    p = append_char(p, end, 'x');
    for (int shift = 28; shift >= 0; shift -= 4)
    {
        const unsigned digit = (v >> shift) & 0xf;
        p = append_char(p, end,
                        (char)(digit < 10 ? '0' + digit : 'a' + digit - 10));
    }
    return p;
}

/* Diagnostic helper: prints "<prefix><value in hex>" as a line. */
void itest_print_hex_line(const char *prefix, unsigned value)
{
    char *p = line_buf;
    const char *const end = line_buf + ITEST_LINE_MAX;
    p = append_str(p, end, prefix);
    p = append_hex(p, end, value);
    *p = '\0';
    itest_print_line(line_buf);
}

/* Raw TERM_WRITE client (include/term.h protocol): sends `size` bytes
 * at `buf` to the term service without itest_print_line()'s newline
 * framing, via the same chunked-write client logic as the framework's
 * own output path. Exposed so suites can verify the UART TX path
 * byte-exactly (itest_shell); see itest.h. */
bool itest_term_write(const void *buf, unsigned size)
{
    ensure_term_service();
    if (L4_is_nil_thread(term_service))
        return false;
    return term_write_to(term_service, (const char *)buf, size);
}

/* TERM_READ client (include/term.h protocol): posts a string-item
 * acceptor over `buf`, requests up to `size` bytes and returns the
 * number of bytes the driver copied into `buf` (0 when its RX ring was
 * empty), or -1 on IPC/protocol errors. Mirrors the readline() client
 * in usr/bsh/bsh.c. */
int itest_term_read(void *buf, unsigned size)
{
    ensure_term_service();
    if (L4_is_nil_thread(term_service) || size == 0)
        return -1;
    const struct L4_simple_string_item acceptor_item = {
        .c = 0,
        .type = L4_data_type_string_item,
        .compound = 0,
        .length = size,
        .ptr = (unsigned)buf};
    L4_load_br(0, L4_string_items_acceptor.raw);
    L4_load_br_string_item(1, &acceptor_item);
    L4_load_mr(
        TERM_READ_OP,
        (L4_msg_tag_t){.u = 2, .t = 0, .flags = 0, .label = TERM_READ}.raw);
    L4_load_mr(TERM_READ_FLAGS, 0);
    L4_load_mr(TERM_READ_SIZE, size);
    L4_thread_id from;
    const L4_msg_tag_t answer = L4_ipc(term_service, term_service,
                                       L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(answer) || answer.label != TERM_READ_RET)
        return -1;
    struct L4_simple_string_item item;
    L4_store_string_item(TERM_READ_RET_STR, &item);
    if (item.ptr != (unsigned)buf || item.length > size)
        return -1;
    return (int)item.length;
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

/* Strong override of the weak default in lib/l4/utcb.c. Children use
 * their slot UTCB (resolved from the stack pointer); the main thread
 * uses the UTCB address root passed as the r0 word of the pager start
 * protocol at entry (captured in main_utcb_addr below). For ordinary
 * spawns that is this binary's __utcb symbol; for privileged spawns
 * (main runs inside root's own address space) it is root's
 * UTCB-area slot, which lies outside this binary's image. */
static unsigned main_utcb_addr;

/* True when this suite main runs as a privileged thread inside root's
 * own address space: root passed a UTCB address that is not
 * this binary's __utcb symbol. Detected at runtime so one framework
 * binary serves both spawn modes. */
static bool running_privileged(void)
{
    return main_utcb_addr != (unsigned)&__utcb;
}

L4_utcb_t *L4_my_utcb(void)
{
    struct itest_slot *const slot = find_slot_by_sp();
    if (slot != NULL)
        return slot->utcb;
    return main_utcb_addr != 0 ? (L4_utcb_t *)main_utcb_addr : &__utcb;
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

/* Send ROOT_EXIT_NOTIFY to the pager (root) and park forever.
 * Used by the main thread after all cases have run, so that a sequential
 * test driver (which spawned us via ROOT_SPAWN) is notified and can
 * proceed to the next suite. Root deletes our thread and reclaims our
 * pages when it processes the notification (usr/root/root.c), so we must
 * NOT delete ourselves here -- root frees our stack pages as part of the
 * reclaim.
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
    /* Park without burning CPU until root deletes us (blocked receive
     * from ourselves; nobody ever sends to us). */
    park_forever();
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

/* ----- root protocol client helpers -------------------------------------- */

/* Call-style request/reply to root: send + receive in one IPC (like
 * fetch_term_service), so root's zero-timeout reply is delivered while
 * we are already receive-blocked on it. The caller sets the tag and MRs
 * beforehand; the reply tag is returned and the reply MRs can be read. */
static L4_msg_tag_t root_call(void)
{
    L4_thread_id from;
    return L4_ipc(ITEST_ROOT_THREAD, ITEST_ROOT_THREAD,
                  L4_timeouts(L4_never, L4_never), &from);
}

/* ROOT_THREAD_CREATE via root. `mode` is ITEST_ROOT_THREAD_CREATE_CALLER_AS
 * or _FRESH_AS; `utcb_loc` is only used in caller-AS mode. Returns true on
 * success; in fresh-AS mode *utcb_out (when non-NULL) receives the child's
 * UTCB address root picked from its own pool. */
static bool root_thread_create(L4_thread_id dest, unsigned mode,
                               unsigned utcb_loc, unsigned *utcb_out)
{
    L4_set_msg_tag((L4_msg_tag_t){
        .u = 3, .t = 0, .flags = 0, .label = ITEST_ROOT_THREAD_CREATE});
    L4_load_mr(1, (unsigned)dest);
    L4_load_mr(2, mode);
    L4_load_mr(3, utcb_loc);
    const L4_msg_tag_t reply = root_call();
    if (L4_ipc_failed(reply) || reply.label != ITEST_ROOT_THREAD_CREATE_RET ||
        reply.u < 2)
        return false;
    unsigned status;
    L4_store_mr(1, &status);
    if (status != 1)
        return false;
    if (mode == ITEST_ROOT_THREAD_CREATE_FRESH_AS && utcb_out != NULL &&
        reply.u >= 3)
        L4_store_mr(3, utcb_out);
    return true;
}

static bool root_thread_delete(L4_thread_id dest)
{
    L4_set_msg_tag((L4_msg_tag_t){
        .u = 1, .t = 0, .flags = 0, .label = ITEST_ROOT_THREAD_DELETE});
    L4_load_mr(1, (unsigned)dest);
    const L4_msg_tag_t reply = root_call();
    if (L4_ipc_failed(reply) || reply.label != ITEST_ROOT_THREAD_DELETE_RET ||
        reply.u < 1)
        return false;
    unsigned status;
    L4_store_mr(1, &status);
    return status == 1;
}

/* Public wrappers for suites that need a child in a FRESH address space
 * (pager-resolve and payload-atomicity cases): root creates
 * the thread, picks the UTCB area from its own pool, sets the caller as
 * pager and scheduler, and configures the AS (pinned KIP + UTCB area).
 * The caller then maps the child's code/stack pages itself through the
 * pager-message path and starts it with the pager start protocol. */
bool itest_root_thread_create_fresh(L4_thread_id dest, unsigned *utcb_out)
{
    return root_thread_create(dest, ITEST_ROOT_THREAD_CREATE_FRESH_AS, 0,
                              utcb_out);
}

bool itest_root_thread_delete(L4_thread_id dest)
{
    return root_thread_delete(dest);
}

/* Create the child thread. Unprivileged mains ask root to
 * create it in this binary's address space (root performs the
 * privileged ThreadControl; the kernel validates the UTCB location
 * against this AS's UTCB area). Privileged mains create it directly in
 * OUR address space -- root's initial AS, which already maps this
 * binary's segments, so no map items or SpaceControl are needed
 * (spec p.23: the SpaceSpecifier names the AS the child joins; spec
 * p.7 then treats the child as privileged like us). Returns true on
 * success. */
static bool spawn_create(L4_thread_id child_id, struct itest_slot *s)
{
    const L4_thread_id my_id = L4_my_global_id();
    if (!running_privileged())
        return root_thread_create(child_id, ITEST_ROOT_THREAD_CREATE_CALLER_AS,
                                  (unsigned)s->utcb, NULL);

    /* Two-step like root's own spawn: the create path joins our AS and
     * activates the thread (pager set) but does not write the UTCB, so
     * re-invoke to take the modify path, which validates the UTCB
     * again and writes it. */
    if (L4_thread_control(child_id, my_id, my_id, my_id, (void *)s->utcb) != 1)
        return false;
    if (L4_thread_control(child_id, my_id, my_id, my_id, (void *)s->utcb) != 1)
    {
        L4_thread_control(child_id, L4_NILTHREAD, L4_NILTHREAD, L4_NILTHREAD,
                          (void *)-1);
        return false;
    }
    return true;
}

/* Delete a child thread: privileged mains delete directly;
 * unprivileged mains ask root (which only honors threads it created for
 * this requester). */
static bool spawn_delete(L4_thread_id child_id)
{
    if (running_privileged())
        return L4_thread_control(child_id, L4_NILTHREAD, L4_NILTHREAD,
                                 L4_NILTHREAD, (void *)-1) == 1;
    return root_thread_delete(child_id);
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
    /* Child UTCB = our own UTCB + stride * slot. For unprivileged mains
     * our UTCB is this binary's __utcb (slot 0 of its UTCB area); for
     * privileged mains it is root's UTCB-area slot, and the
     * child slots above ours in root's 1024-byte area (+576/+768) are
     * free -- all 64-byte aligned, hence valid local IDs, and inside
     * the AS's UTCB-area fpage, which the kernel validates. */
    s->utcb =
        (L4_utcb_t *)((unsigned char *)L4_my_utcb() + ITEST_UTCB_STRIDE * slot);
    s->stack_base = child_stacks[slot - 1];
    s->stack_size = ITEST_CHILD_STACK_SIZE;
    s->tid = child_id;
    s->state = SLOT_STARTING;

    /* Create the child thread: privileged mains create it
     * directly in a fresh self-configured address space; unprivileged
     * mains ask root to create it in this address space with us as
     * scheduler and pager. */
    if (!spawn_create(child_id, s))
        goto fail;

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
    spawn_delete(child_id);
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
    if (!spawn_delete(s->tid))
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
    const char *const end = line_buf + ITEST_LINE_MAX;
    p = append_str(p, end, "TEST ");
    p = append_str(p, end, suite);
    p = append_char(p, end, '.');
    p = append_str(p, end, case_name);
    if (current_failed)
    {
        const char *detail =
            current_detail != NULL ? current_detail : "check-failed";
        p = append_str(p, end, " FAIL ");
        /* Append as much of the detail as fits on the TEST line (the
         * runner only logs the detail text), then emit the rest as plain
         * wrapped lines right after. Those match no protocol pattern and
         * are ignored by the runner, but stay visible in the raw UART
         * log; the indentation keeps them from being mistaken for
         * protocol lines. */
        while (*detail != '\0' && p < end)
            *p++ = *detail++;
        *p = '\0';
        itest_print_line(line_buf);
        while (*detail != '\0')
        {
            char *q = line_buf;
            q = append_str(q, end, "  ");
            while (*detail != '\0' && q < end)
                *q++ = *detail++;
            *q = '\0';
            itest_print_line(line_buf);
        }
    }
    else
    {
        p = append_str(p, end, " PASS");
        *p = '\0';
        itest_print_line(line_buf);
    }
}

void itest_run(const char *suite, const struct itest_case *cases,
               unsigned count)
{
    if (L4_my_global_id() == L4_NILTHREAD)
    {
        /* The kernel/root never initialized our UTCB; nothing can work. */
        char *p = line_buf;
        const char *const end = line_buf + ITEST_LINE_MAX;
        p = append_str(p, end, "TEST ");
        p = append_str(p, end, suite);
        p = append_str(p, end, ".init FAIL utcb-not-initialized");
        *p = '\0';
        itest_print_line(line_buf);
        p = line_buf;
        p = append_str(p, end, "ITEST-DONE ");
        p = append_str(p, end, suite);
        p = append_str(p, end, " 0 ");
        p = append_uint(p, end, count + 1);
        *p = '\0';
        itest_print_line(line_buf);
        park_forever();
    }

    /* Announce the case list so the host runner knows what to expect.
     * Long lists are wrapped into multiple self-describing ITEST-CASES
     * lines (the runner accumulates repeated announcements for a suite);
     * case names are never split across lines. */
    {
        char *p = line_buf;
        const char *const end = line_buf + ITEST_LINE_MAX;
        p = append_str(p, end, "ITEST-CASES ");
        p = append_str(p, end, suite);
        for (unsigned i = 0; i < count; ++i)
        {
            const char *name = cases[i].name;
            /* Wrap before a name that would no longer fit (space+name). */
            if ((unsigned)(end - p) < 1 + strlen(name))
            {
                *p = '\0';
                itest_print_line(line_buf);
                p = line_buf;
                p = append_str(p, end, "ITEST-CASES ");
                p = append_str(p, end, suite);
            }
            p = append_char(p, end, ' ');
            p = append_str(p, end, name);
        }
        *p = '\0';
        itest_print_line(line_buf);
    }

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
            const char *const end = line_buf + ITEST_LINE_MAX;
            q = append_str(q, end, "TEST ");
            q = append_str(q, end, suite);
            q = append_str(q, end, ".cleanup FAIL child-thread-leaked");
            *q = '\0';
            itest_print_line(line_buf);
            ++failed;
            itest_thread_delete(slot);
        }
    }

    char *p = line_buf;
    const char *const end = line_buf + ITEST_LINE_MAX;
    p = append_str(p, end, "ITEST-DONE ");
    p = append_str(p, end, suite);
    p = append_char(p, end, ' ');
    p = append_uint(p, end, passed);
    p = append_char(p, end, ' ');
    p = append_uint(p, end, failed);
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
 * which PIE code keeps in r9; r0 holds the UTCB address root chose for
 * this thread (this binary's __utcb for ordinary spawns, root's UTCB-area
 * slot for privileged spawns) -- captured here so L4_my_utcb()
 * can return the true UTCB address. */
static void itest_crt0_start(unsigned utcb_addr) __attribute__((noreturn));
static void itest_crt0_start(unsigned utcb_addr)
{
    main_utcb_addr = utcb_addr;
    itest_suite_main();
    __builtin_unreachable();
}

__attribute__((naked)) void _start(void)
{
    asm volatile("pop {r0, r1}\n\t"
                 "movs r9, r1\n\t"
                 "movs r2, #0\n\t"
                 "movs lr, r2\n\t"
                 "bl %c[start]\n\t"
                 :
                 : [start] ""(itest_crt0_start));
}
