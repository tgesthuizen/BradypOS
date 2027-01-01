#include <kern/debug.h>
#include <kern/interrupts.h>
#include <kern/irq.h>
#include <kern/kalarm.h>
#include <kern/platform.h>
#include <kern/softirq.h>
#include <kern/syscall.h>
#include <kern/systhread.h>
#include <kern/thread.h>
#include <l4/kip.h>
#include <l4/syscalls.h>
#include <l4/thread.h>
#include <stddef.h>

struct tcb_t *caller;

void unblock_caller();

/* FIFO of threads that issued an SVC and wait for the kernel thread to
 * run their syscall handler. The single global `caller` was clobbered
 * whenever a second SVC preempted softirq_svc() on the kernel thread
 * (thread mode, interrupts enabled): the in-flight handler then acted
 * on the wrong TCB and the first caller stayed blocked forever. One
 * entry per SVC-blocked thread can exist at a time, and there are at
 * most THREAD_MAX_COUNT (16) threads, so the FIFO cannot overflow. */
enum
{
    SVC_CALLER_FIFO_SIZE = 16,
};
static struct tcb_t *svc_caller_fifo[SVC_CALLER_FIFO_SIZE];
static unsigned svc_fifo_head; /* pop side: kernel thread */
static unsigned svc_fifo_tail; /* push side: SVC context */

static void svc_fifo_push(struct tcb_t *thread)
{
    /* SVC context only. The kernel thread runs at lower priority than
     * SVCall and cannot preempt us, and SysTick/external IRQs never
     * touch the FIFO, so no locking is needed on the push side. */
    const unsigned next = (svc_fifo_tail + 1) % SVC_CALLER_FIFO_SIZE;
    kassert(next != svc_fifo_head);
    svc_caller_fifo[svc_fifo_tail] = thread;
    svc_fifo_tail = next;
}

static bool svc_fifo_pop(struct tcb_t **out)
{
    /* Kernel-thread context: an SVC (priority 1) can preempt us, so
     * the index update is made atomic with PRIMASK. */
    const unsigned primask = save_and_disable_interrupts();
    const bool empty = svc_fifo_head == svc_fifo_tail;
    if (!empty)
    {
        *out = svc_caller_fifo[svc_fifo_head];
        svc_fifo_head = (svc_fifo_head + 1) % SVC_CALLER_FIFO_SIZE;
    }
    restore_interrupts(primask);
    return !empty;
}

static const char *const syscall_names[] = {
    "SYS_KERNEL_INTERFACE",
    "SYS_SPACE_CONTROL",
    "SYS_THREAD_CONTROL",
    "SYS_PROCESSOR_CONTROL",
    "SYS_MEMORY_CONTROL",
    "SYS_IPC",
    "SYS_LIPC",
    "SYS_UNMAP",
    "SYS_EXCHANGE_REGISTERS",
    "SYS_SYSTEM_CLOCK",
    "SYS_THREAD_SWITCH",
    "SYS_SCHEDULE",
};

/* The syscall number arrives as the first argument: the naked ISR wrapper
 * (DECLARE_ISR_R7_ARG) captures the interrupted context's r7 in
 * hand-written asm and passes it in r0. Reading r7 here through a register
 * asm variable instead is miscompiled by GCC at -O3+LTO (the prologue
 * clobbers r7 before the read is scheduled), which made the ISR switch on
 * garbage and defer SYS_THREAD_SWITCH/SYS_SYSTEM_CLOCK to the kernel
 * thread, where softirq_svc() panics. See interrupts.h. */
static __attribute__((used)) void __isr_svcall(unsigned syscall_number)
{
    dbg_log(DBG_INTERRUPT, "Executing SVCall\n");
    unsigned *const psp = get_psp();
    struct tcb_t *const current_thread = get_current_thread();
    kassert(current_thread != NULL);
    dbg_log(DBG_SYSCALL, "Thread %#08x has issued syscall #%x\n",
            (unsigned)get_current_thread(), syscall_number);
    switch (syscall_number)
    {
    case SYS_THREAD_SWITCH:
    {
        /* L4 X.2 ThreadSwitch: the caller releases the processor and
         * remains runnable; the destination is dispatched next (the
         * schedule_target mechanism picks it out of the runnable heap
         * regardless of priority), or -- for L4_NILTHREAD (L4_yield) --
         * the scheduler picks the next thread by priority and FIFO
         * order. The caller is re-enqueued at the FIFO tail among
         * equal-priority threads (sched_enqueue stamps a fresh sequence
         * number), so a yield hands the processor to peers first. There
         * is deliberately no timed suspension: a pause state is not part
         * of L4 X.2, and a yield with no other runnable thread simply
         * re-dispatches the caller. */
        request_reschedule(
            find_thread_by_global_id((L4_thread_id)psp[THREAD_CTX_STACK_R0]));
    }
    break;
    case SYS_SYSTEM_CLOCK:
    {
        uint64_t time = get_current_time();
        psp[THREAD_CTX_STACK_R0] = time & ~(unsigned)0;
        psp[THREAD_CTX_STACK_R1] = time >> 32;
    }
    break;
    default:
        /* The set_thread_state/softirq_schedule below run in SVC
         * context and are safe by priority, not by PRIMASK: SVCall runs
         * at priority 1 (SHPR2) and cannot be preempted by SysTick or
         * the external IRQs (priority 2, configured in interrupts_init)
         * or PendSV (priority 3), and no svc instruction executes in
         * handler mode, so no other context can run mid-op.
         * (NMI/HardFault can preempt anything but are fatal anyway.)
         * All thread-mode heap mutations (the syscall handlers that
         * softirq_svc() dispatches to on the kernel thread) are
         * PRIMASK-wrapped at their mutation sites -- see the
         * concurrency note in kern/include/kern/irq.h. */
        /* Queue the caller instead of overwriting the global: another
         * SVC may fire while the kernel thread processes an earlier
         * one, and the global would then point at the wrong TCB. */
        svc_fifo_push(current_thread);
        set_thread_state(current_thread, TS_SVC_BLOCKED);
        softirq_schedule(SIRQ_SVC_CALL);
        request_reschedule(get_kernel_tcb());
        break;
    }
}

DECLARE_ISR_R7_ARG(isr_svcall, __isr_svcall)

static void unblock_svc_caller()
{
    /* Runs on the kernel thread (thread mode) via softirq_svc():
     * nestable PRIMASK save/restore, see the concurrency note in
     * kern/include/kern/irq.h. */
    const unsigned primask = save_and_disable_interrupts();
    set_thread_state(caller, TS_RUNNABLE);
    restore_interrupts(primask);
}

void softirq_svc()
{
    /* Drain the FIFO one entry at a time, publishing each caller in the
     * global only for the duration of its handler: handlers read and
     * unblock `caller`, and a preempting SVC pushes a new entry that the
     * loop picks up next instead of clobbering the current one. */
    struct tcb_t *svc_caller;
    while (svc_fifo_pop(&svc_caller))
    {
        caller = svc_caller;
        const unsigned syscall_id = caller->ctx.r[THREAD_CTX_R7];
        switch (syscall_id)
        {
        case SYS_KERNEL_INTERFACE:
            extern L4_kip_t the_kip;
            ((unsigned *)caller->ctx.sp)[THREAD_CTX_STACK_R0] =
                (unsigned)&the_kip;
            ((unsigned *)caller->ctx.sp)[THREAD_CTX_STACK_R1] =
                the_kip.api_version.raw;
            ((unsigned *)caller->ctx.sp)[THREAD_CTX_STACK_R2] =
                the_kip.api_flags.raw;
            ((unsigned *)caller->ctx.sp)[THREAD_CTX_STACK_R3] =
                ((struct kern_desc *)L4_read_kip_ptr(&the_kip,
                                                     the_kip.kern_desc_ptr))
                    ->kernel_id.raw;
            unblock_svc_caller();
            break;
        case SYS_SPACE_CONTROL:
            syscall_space_control();
            unblock_svc_caller();
            break;
        case SYS_THREAD_CONTROL:
            syscall_thread_control();
            break;
        case SYS_IPC:
            syscall_ipc();
            break;
        case SYS_UNMAP:
            syscall_unmap();
            break;
        case SYS_THREAD_SWITCH:
        case SYS_SYSTEM_CLOCK:
            panic("Kernel thread is meant to handle syscall %u (%s), but ISR "
                  "should "
                  "have handled it\n",
                  syscall_id, syscall_names[syscall_id]);
            break;
        case SYS_SCHEDULE:
            syscall_schedule();
            unblock_svc_caller();
            break;
        case SYS_PROCESSOR_CONTROL:
            /* IRQ attach/detach/unmask (include/l4/irq.h). */
            syscall_processor_control();
            break;
        case SYS_MEMORY_CONTROL:
        case SYS_LIPC:
        case SYS_EXCHANGE_REGISTERS:
            panic("%s is not yet implemented\n", syscall_names[syscall_id]);
            break;
        }
    }
}
