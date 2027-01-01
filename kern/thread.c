#include <kern/debug.h>
#include <kern/hardware.h>
#include <kern/irq.h>
#include <kern/kalarm.h>
#include <kern/memory.h>
#include <kern/mpu.h>
#include <kern/platform.h>
#include <kern/softirq.h>
#include <kern/systhread.h>
#include <kern/thread.h>
#include <l4/errors.h>
#include <l4/ipc.h>
#include <l4/kip.h>
#include <l4/space.h>
#include <l4/thread.h>
#include <stddef.h>
#include <string.h>

/* Defined in kern/kip.s. */
extern L4_kip_t the_kip;

enum
{
    THREAD_MAX_COUNT = 16,
    THREAD_IDX_INVALID,
};

static struct tcb_t tcb_store[THREAD_MAX_COUNT];
static unsigned tcb_store_allocated;
static unsigned thread_count;
static unsigned char thread_list[THREAD_MAX_COUNT];
/* Monotonic counter stamping every scheduler-heap enqueue; breaks
 * priority ties in FIFO order (see compare_thread_schedule_order). */
static unsigned sched_seq_counter;
/* Ordering for the scheduler heap: lower priority values compare higher
 * (the kernel thread at 0 preempts users at 42, which preempt idle at
 * 0xff). Priority ties are broken by enqueue sequence: the thread that
 * has waited longest (oldest seq) compares higher.
 *
 * The tie-break is what makes scheduling fair among equal-priority
 * threads. With a plain priority comparison, equal elements never swap
 * during swim/sink, while insert appends at the array end and pop
 * promotes the last element to the front: the two most recently active
 * equal-priority threads then rotate between the front and the end of
 * the array forever, and every further runnable thread buried at an
 * internal node starves indefinitely -- a spinning program could wedge
 * the whole system. The sequence number turns the ordering into a total
 * order, so the heap behaves as a proper priority queue with FIFO
 * round-robin inside each priority class: a re-enqueued (just-run)
 * thread receives the newest sequence number and drops to the back of
 * its class. The counter wraps after 2^32 enqueues (years of continuous
 * context switching); a wrap only disturbs the tie order once. */
static inline bool compare_thread_schedule_order(unsigned char lhs,
                                                 unsigned char rhs)
{
    const struct tcb_t *const l = &tcb_store[lhs];
    const struct tcb_t *const r = &tcb_store[rhs];
    if (l->priority != r->priority)
        return l->priority < r->priority;
    return l->sched_seq < r->sched_seq;
}
static struct kalarm_event reschedule_event;

#define HEAP_VALUE_TYPE unsigned char
#define HEAP_SIZE THREAD_MAX_COUNT
#define HEAP_COMPARE(l, r) compare_thread_schedule_order((l), (r))
#define HEAP_PREFIX thread_schedule
#include <heap.inc>
#undef HEAP_PREFIX
#undef HEAP_COMPARE
#undef HEAP_SIZE
#undef HEAP_VALUE_TYPE

/* Enqueue a thread into the scheduler heap, stamping it with the current
 * schedule sequence number so that equal-priority threads are served in
 * FIFO order of their enqueue time. */
static void sched_enqueue(unsigned idx)
{
    tcb_store[idx].sched_seq = sched_seq_counter++;
    thread_schedule_insert(idx);
}

static unsigned current_thread_idx;

enum icsr_bits_t
{
    ICSR_VECT_ACTIVE = (1 << 9) - 1,
    ICSR_VECT_PENDING = ((1 << 9) - 1) << 12,
    ICSR_ISR_PENDING = 1 << 22,
    ICSR_ISR_PREEMPT = 1 << 23,
    ICSR_PENDSTCLR = 1 << 25,
    ICSR_PENDSTSET = 1 << 26,
    ICSR_PENDSVCLR = 1 << 27,
    ICSR_PENDSVSET = 1 << 28,
    ICSR_NMIPENDSET = 1 << 31,
};

void init_thread_system()
{
    tcb_store_allocated = 0;
    thread_count = 0;
    current_thread_idx = THREAD_IDX_INVALID;
    sched_seq_counter = 0;
    reschedule_event.type = KALARM_RESCHEDULE;
    reschedule_event.when = 0;
}

/* Lower-bound search over the thread numbers in thread_list: returns the
 * index of the first entry whose thread number is >= the searched one, or
 * thread_count if all entries are smaller. An exact match returns the index
 * of the matching entry. The list must be sorted ascending by thread number.
 */
static unsigned thread_list_find(L4_thread_id global_id)
{
    const unsigned thread_no = L4_thread_no(global_id);
    unsigned low = 0;
    unsigned high = thread_count; // Search space is [low, high)
    while (low < high)
    {
        const unsigned mid = (low + high) / 2;
        const unsigned current_no =
            L4_thread_no(tcb_store[thread_list[mid]].global_id);
        if (current_no < thread_no)
            low = mid + 1;
        else
            high = mid;
    }
    return low;
}

/* Find a thread by full global ID, including version bits.
 * L4 X.2 p.14: "The microkernel checks version fields whenever a
 * thread is accessed through its global thread ID." A stale ID with
 * the right thread number but wrong version bits must not match. */
static unsigned thread_map_find(L4_thread_id global_id)
{
    unsigned idx = thread_list_find(global_id);
    if (idx >= thread_count ||
        tcb_store[thread_list[idx]].global_id != global_id)
        return THREAD_IDX_INVALID;
    return thread_list[idx];
}

/* Find a thread by thread number only, ignoring version bits.
 * L4 X.2 p.23 (ThreadControl): "Only the thread number is effectively
 * used to address the thread. If a thread with the specified thread
 * number exists, its version bits are overwritten by the version bits
 * of dest id." ThreadControl is the one operation that deliberately
 * ignores version bits when addressing; every other access path uses
 * find_thread_by_global_id() which checks them. */
static unsigned thread_map_find_by_no(L4_thread_id global_id)
{
    unsigned idx = thread_list_find(global_id);
    if (idx >= thread_count ||
        !L4_same_threads(tcb_store[thread_list[idx]].global_id, global_id))
        return THREAD_IDX_INVALID;
    return thread_list[idx];
}

struct tcb_t *find_thread_by_global_id(L4_thread_id global_id)
{
    const unsigned idx = thread_map_find(global_id);
    if (idx == THREAD_IDX_INVALID)
        return NULL;
    return &tcb_store[idx];
}

struct tcb_t *find_thread_by_thread_no(L4_thread_id global_id)
{
    const unsigned idx = thread_map_find_by_no(global_id);
    if (idx == THREAD_IDX_INVALID)
        return NULL;
    return &tcb_store[idx];
}

struct tcb_t *get_thread_by_index(unsigned index)
{
    return &tcb_store[thread_list[index]];
}
unsigned get_thread_count() { return thread_count; }
unsigned get_tcb_index(struct tcb_t *tcb) { return tcb - tcb_store; }

static struct tcb_t *allocate_tcb()
{
    for (unsigned i = 0; i < THREAD_MAX_COUNT; ++i)
    {
        if (tcb_store_allocated & (1 << i))
            continue;
        tcb_store_allocated |= (1 << i);
        return tcb_store + i;
    }
    return NULL;
}

static void free_tcb(struct tcb_t *tcb)
{
    const unsigned idx = tcb - tcb_store;
    tcb_store_allocated &= ~(unsigned)(1 << idx);
}

/* Publish the live thread count in the KIP reserved word (see
 * include/l4/kip.h, "thread_count") so userspace can read
 * threads-used/total without a syscall (root's ROOT_STATS metric). */
static void publish_thread_count() { the_kip.thread_count = thread_count; }

static void thread_list_insert(unsigned tcb_idx, L4_thread_id global_id)
{
    unsigned idx = thread_list_find(global_id);
    // Assert the thread is not already present
    kassert(thread_count <= idx ||
            tcb_store[thread_list[idx]].global_id != global_id);
    ++thread_count;
    for (unsigned i = idx; i < thread_count; ++i)
    {
        const unsigned tmp = thread_list[i];
        thread_list[i] = tcb_idx;
        tcb_idx = tmp;
    }
    publish_thread_count();
}

static void thread_list_delete(L4_thread_id global_id)
{
    const unsigned idx = thread_list_find(global_id);
    if (idx >= thread_count ||
        !L4_same_threads(tcb_store[thread_list[idx]].global_id, global_id))
    {
        panic("Deleting non-existent thread %#08x from thread list\n",
              global_id);
    }
    for (unsigned i = idx; i + 1 < thread_count; ++i)
        thread_list[i] = thread_list[i + 1];
    --thread_count;
    publish_thread_count();
}

struct tcb_t *create_thread(L4_thread_id global_id)
{
    kassert(L4_version(global_id) != 0);
    if (thread_count == THREAD_MAX_COUNT)
        return NULL;
    struct tcb_t *tcb = allocate_tcb();
    if (!tcb)
        return NULL;
    /* Initialize ALL per-thread state, not just the fields the create
     * path happens to set afterwards: TCB slots are recycled by
     * allocate_tcb()/free_tcb(), and a reused slot must never carry
     * stale pointers or state from its previous tenant. ctx.sp in
     * particular is written through by copy_payload()
     * (kern/syscall/ipc.c) and by the syscall handlers -- a stale value
     * would corrupt arbitrary memory. kevent must start unlinked
     * (register_kalarm_event kasserts prev/next == NULL), ipc_from must
     * not match a stale partner specifier, and the sibling links must
     * not point at foreign lists. */
    memset(tcb, 0, sizeof *tcb);
    tcb->global_id = global_id;
    tcb->pager = L4_NILTHREAD;
    tcb->scheduler = L4_NILTHREAD;
    tcb->priority = 42; // TODO
    tcb->state = TS_INACTIVE;
    thread_list_insert(tcb - tcb_store, global_id);
    return tcb;
}

static struct tcb_t *schedule_target;

void request_reschedule(struct tcb_t *target)
{
    schedule_target = target;
    *(volatile unsigned *)(PPB_BASE + ICSR_OFFSET) = ICSR_PENDSVSET;
}

static unsigned find_thread_idx_to_schedule()
{
    if (thread_schedule_state.size == 0)
        panic("No task can be scheduled!\n");

    const unsigned idx = thread_schedule_state.data[0];
    thread_schedule_pop();
    return idx;
}

static unsigned
find_thread_idx_to_schedule_from_target(struct tcb_t *const target)
{
    unsigned idx = 0;
    const unsigned target_thread_map_idx = target - tcb_store;
    for (idx = 0; idx < thread_schedule_state.size; ++idx)
    {
        if (thread_schedule_state.data[idx] == target_thread_map_idx)
        {
            thread_schedule_delete(idx);
            if (target->state != TS_RUNNABLE)
            {
                panic("Thread %u is not active, but shall be scheduled\n",
                      target->global_id);
            }
            return target_thread_map_idx;
        }
    }
    return find_thread_idx_to_schedule();
}

void schedule_next_thread()
{
    /* Every scheduler-heap and kalarm mutation in this function runs
     * with interrupts disabled. PendSV (priority 3) can be preempted
     * by SysTick and the external IRQs (priority 2), and PRIMASK is
     * what makes these read-modify-writes atomic against them -- a
     * suspended context's half-finished heap op is NOT made atomic by
     * the preemptor's own PRIMASK, so the window must be closed here,
     * not in the ISR. The external-IRQ ISR itself performs no heap
     * mutations at all (see the concurrency note in
     * kern/include/kern/irq.h). This also keeps schedule_target from
     * being changed under our feet. The nestable save/restore pair is
     * used so this critical section composes safely with any other
     * (plain cpsid/cpsie pairs do not nest). */
    const unsigned primask = save_and_disable_interrupts();
    if (current_thread_idx != THREAD_IDX_INVALID &&
        tcb_store[current_thread_idx].state == TS_RUNNABLE)
        sched_enqueue(current_thread_idx);

    /* A pended softirq (an SVC call, or an IRQ latched by the
     * external-IRQ ISR, which cannot wake the kernel thread itself)
     * must make the kernel thread runnable. This runs here in PendSV
     * context with interrupts disabled, so the heap insert is atomic
     * against SysTick preemption. No-op when the kernel thread is
     * already runnable (set_thread_state only enqueues on a state
     * transition into TS_RUNNABLE). */
    if (softirq_any_pending())
        set_thread_state(get_kernel_tcb(), TS_RUNNABLE);

    /* Consume the reschedule request: a stale schedule_target left
     * behind after use kept forcing later PendSV runs to the same
     * thread (and dangled after the target was deleted). Runs with
     * interrupts disabled, so request_reschedule() from SVC context
     * cannot race the clear. */
    struct tcb_t *const target = schedule_target;
    schedule_target = NULL;
    const unsigned idx = target != NULL
                             ? find_thread_idx_to_schedule_from_target(target)
                             : find_thread_idx_to_schedule();

    // TODO: Actual quota management
    update_kalarm_event(&reschedule_event, get_current_time() + 10);
    restore_interrupts(primask);
    current_thread_idx = idx;
}

static unsigned find_idx_in_heap(unsigned idx)
{
    for (unsigned i = 0; i < thread_schedule_state.size; ++i)
    {
        if (thread_schedule_state.data[i] == idx)
            return i;
    }
    return thread_schedule_fail;
}

void set_thread_state(struct tcb_t *thread, enum thread_state_t state)
{
    const unsigned idx = thread - tcb_store;
    if (state == TS_RUNNABLE && thread->state != TS_RUNNABLE)
    {
        sched_enqueue(idx);
        /* Leaving a blocked state: drop a still-registered kalarm
         * event (IPC timeout). An IPC that completes before its
         * timeout would otherwise leave the event behind, and
         * registering the same event again later would corrupt the
         * kalarm list. (kevent is used for IPC timeouts only.) */
        if (thread->state == TS_SEND_BLOCKED ||
            thread->state == TS_RECV_BLOCKED)
            remove_kalarm_event(&thread->kevent);
    }
    else if (state != TS_RUNNABLE && thread->state == TS_RUNNABLE)
    {
        const unsigned heap_idx = find_idx_in_heap(idx);
        if (heap_idx != thread_schedule_fail)
            thread_schedule_delete(heap_idx);
    }
    thread->state = state;
}

void set_thread_priority(struct tcb_t *thread, unsigned prio)
{
    thread->priority = prio;
    // Update scheduler heap
    const unsigned idx = thread - tcb_store;
    unsigned heap_idx = find_idx_in_heap(idx);
    if (heap_idx == thread_schedule_fail)
        return;
    thread_schedule_swim(thread_schedule_sink(heap_idx));
}

void delete_thread(struct tcb_t *tcb)
{
    // Remove a pending kalarm event (IPC timeout), if any
    remove_kalarm_event(&tcb->kevent);
    /* Drop the thread's IRQ registrations (kern/irq.c). Latched IRQs
     * stay latched and are delivered to a future attacher. */
    irq_on_thread_delete(tcb->global_id);
    // Remove thread from scheduler heap, if present
    if (tcb->state == TS_RUNNABLE)
    {
        unsigned heap_idx = find_idx_in_heap(tcb - tcb_store);
        if (heap_idx != thread_schedule_fail)
            thread_schedule_delete(heap_idx);
    }
    // Delete from thread_list
    thread_list_delete(tcb->global_id);
    /* Unlink from the AS sibling list before dropping the address-space
     * reference: as_remove_thread fixes up as->first_thread when the
     * deleted thread is the head and clears the TCB's own links, so the
     * freed TCB cannot stay reachable from the list. */
    if (tcb->as != NULL)
        as_remove_thread(tcb->as, tcb);
    /* Drop the thread's address-space reference; free the address space
     * (and its MPU mapping list) when the last thread leaves it. The
     * root task's address space is never freed: deleting the root thread
     * panics before this point. */
    if (tcb->as != NULL)
    {
        struct as_t *const as = tcb->as;
        tcb->as = NULL;
        kassert(as->ref_count > 0);
        if (--as->ref_count == 0)
            free_as(as);
    }
    /* If the current thread is deleted (e.g. it faulted and is killed by
     * the HardFault handler), detach it from the scheduler so that the
     * freed TCB is neither re-inserted into the scheduler heap nor written
     * to on the next context switch. */
    if (current_thread_idx == (unsigned)(tcb - tcb_store))
        current_thread_idx = THREAD_IDX_INVALID;
    /* Drop a reschedule request that targets this thread: the TCB slot
     * is about to be recycled, so a dangling schedule_target would
     * point into a reused slot. */
    if (schedule_target == tcb)
        schedule_target = NULL;
    tcb->global_id = L4_NILTHREAD;
    tcb->fault_ipc = false;
    free_tcb(tcb);
}

void write_utcb(struct tcb_t *tcb)
{
    tcb->utcb->global_id = tcb->global_id;
    tcb->utcb->processor_no = 0;
    tcb->utcb->t_pager = tcb->pager;
    tcb->utcb->error = 0;
    /* BradypOS convention: a fresh thread accepts mappings/grants into
     * the complete address space, so that root can push a new program's
     * segment mappings before the pager start protocol (L4 X.2 §5.7
     * acceptor). String/control items stay disabled (s=0, c=0) until
     * the thread installs its own acceptor. */
    tcb->utcb->br[0] = L4_map_grant_items(L4_complete_address_space).raw;
}

struct tcb_t *get_current_thread()
{
    if (current_thread_idx == THREAD_IDX_INVALID)
        return NULL;
    return &tcb_store[current_thread_idx];
}

/* Strong kernel definition of L4_my_utcb(). libl4's weak default
 * (lib/l4/utcb.c) returns &__utcb, a symbol only userspace binaries
 * provide. The kernel links libl4.a for helpers like L4_thread_no();
 * extracting lib/l4/thread.c.obj drags in its L4_my_global_id, which
 * references L4_my_utcb, which makes the linker extract utcb.c.obj and
 * its undefined __utcb reference. Non-LTO links survive because
 * --gc-sections drops that dead chain (per-function sections); the LTO
 * backend emits monolithic .text in its ltrans objects, so GC cannot
 * drop it and Debug+LTO fails to link. Defining L4_my_utcb here keeps
 * utcb.c.obj out of the kernel link entirely. In kernel context "my
 * UTCB" is the current thread's UTCB. Note: include/l4/utcb.h declares
 * the function __attribute__((const)), which this definition does not
 * honor (it reads scheduler state); no kernel code calls it today. */
L4_utcb_t *L4_my_utcb()
{
    struct tcb_t *const current = get_current_thread();
    return current ? current->utcb : NULL;
}

static __attribute__((used)) struct thread_context_t *get_current_ctx()
{
    struct tcb_t *current_thread = get_current_thread();
    if (!current_thread)
        return NULL;
    return &current_thread->ctx;
}

static struct thread_context_t *__attribute__((used))
switch_context(struct thread_context_t *current_context)
{
    dbg_log(DBG_INTERRUPT, "Executing pend_sv\n");
    struct thread_context_t *tcb_ctx = get_current_ctx();
    if (tcb_ctx != NULL)
        *tcb_ctx = *current_context;
    schedule_next_thread();
    /* Program the MPU for the incoming thread and select its privilege
     * level before the exception return: the hardware performs the
     * return-path unstacking with the new CONTROL.nPRIV, so the
     * incoming thread's regions must be in place already. Privileged
     * threads (kernel threads and the root task's address space) keep
     * full access via the MPU background region (PRIVDEFENA); regions
     * left over from a previous user address space never hinder them
     * because all user regions grant privileged read/write. */
    struct tcb_t *const next = get_current_thread();
    /* Privilege decision: threads of privileged address spaces and
     * genuine kernel threads (as == NULL with a low thread number) run
     * privileged; everything else runs unprivileged with its AS's
     * regions. Two as == NULL exceptions are legitimate: kernel
     * threads, and the root thread before its first space_control
     * call (the kernel starts root without an AS; root is the trusted
     * init and assigns itself one immediately). Any OTHER user-numbered
     * thread with as == NULL must never be runnable (TS_ACTIVE implies
     * an assigned AS) -- if one ever is, that is a kernel bug; fail
     * closed with a panic instead of silently handing it full hardware
     * access. */
    const bool next_privileged =
        next->as != NULL
            ? as_is_privileged(next->as)
            : (L4_thread_no(next->global_id) < L4_USER_THREAD_START ||
               next == get_root_tcb());
    if (mpu_present() && !next_privileged && next->as == NULL)
        panic("User thread without address space became runnable\n");
    if (mpu_present() && !next_privileged)
    {
        mpu_program_regions(next->as->mappings, next->as->mapping_count);
        mpu_set_thread_privilege(false);
    }
    else
    {
        /* No MPU (or a privileged thread): run privileged. Without an
         * MPU this preserves the pre-MPU behavior exactly; with an MPU
         * the background region (PRIVDEFENA) gives full access. */
        mpu_set_thread_privilege(true);
    }
    dbg_log(DBG_SCHEDULE, "Switched to thread 0x%08x\n",
            get_current_thread()->global_id);
    return get_current_ctx();
}

__attribute__((naked)) void isr_pendsv()
{
    asm volatile(
        // Store context on stack
        "movs  r1, sp\n\t" // Save original sp
        "push  {r4-r7}\n\t"
#ifndef NDEBUG
        ".cfi_def_cfa_offset 16\n\t"
        ".cfi_offset 4, -16\n\t"
        ".cfi_offset 5, -12\n\t"
        ".cfi_offset 6, -8\n\t"
        ".cfi_offset 7, -4\n\t"
#endif
        "movs  r4, r8\n\t"
        "movs  r5, r9\n\t"
        "movs  r6, r10\n\t"
        "movs  r7, r11\n\t"
        "push  {r4-r7}\n\t"
#ifndef NDEBUG
        ".cfi_def_cfa_offset 32\n\t"
        ".cfi_offset 8, -32\n\t"
        ".cfi_offset 9, -28\n\t"
        ".cfi_offset 10, -24\n\t"
        ".cfi_offset 11, -20\n\t"
#endif
        "mrs   r0, psp\n\t"
        "push  {r0, lr}\n\t"
#ifndef NDEBUG
        ".cfi_def_cfa_offset 40\n\t"
        ".cfi_offset 0, -40\n\t"
        ".cfi_offset 14, -36\n\t"
#endif
        // Restore GOT location
        "ldr   r0, =" KERN_STACK_REGION_BASE_STR "\n\t"
        "ldr   r0, [r0]\n\t"
        "movs  r9, r0\n\t"
        "movs  r4, r1\n\t" // Save original stack pointer so it won't get
                           // clobbered
        "movs  r0, sp\n\t"
        "bl    switch_context\n\t"
        "movs  sp, r4\n\t"
        "ldmia r0!, {r1, r2}\n\t"
        "msr   psp, r1\n\t"
        "movs  lr, r2\n\t"
        "ldmia r0!, {r4-r7}\n\t"
        "movs  r8, r4\n\t"
        "movs  r9, r5\n\t"
        "movs  r10, r6\n\t"
        "movs  r11, r7\n\t"
        "ldmia r0!, {r4-r7}\n\t"
        "bx lr\n\t"
        ".pool\n\t");
    // TODO: Pass in functions as input operands. GCC is really doing anything
    // in its power not to accept it.
}

void start_scheduling()
{
    request_reschedule(NULL);
    while (1)
        asm volatile("wfi");
}

#ifndef NDEBUG

static const char *thread_state_names[] = {
    "inactive",     "active",       "runnable",       "svc_blocked",
    "recv_blocked", "send_blocked", "ipc_completing",
};

void debug_print_threads()
{
    for (unsigned i = 0; i < thread_count; ++i)
    {
        struct tcb_t *tcb = &tcb_store[thread_list[i]];
        dbg_printf("%#08x %s\n", tcb->global_id,
                   thread_state_names[tcb->state]);
    }
}

#endif
