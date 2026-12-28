#include <kern/irq.h>
#include <kern/platform.h>
#include <kern/softirq.h>
#include <kern/syscall.h>
#include <kern/systhread.h>
#include <kern/thread.h>

struct softirq_entry_t
{
    int schedule;
    void (*handler)();
};

/* Pending-softirq bitmask. Writers are SVC context (softirq_schedule),
 * the external-IRQ ISR (softirq_pend) and the HardFault handler
 * (which pends SIRQ_PAGEFAULT), which cannot preempt each other
 * (SVC priority 1 vs IRQ priority 2; no svc instruction executes in
 * handler mode), and softirq_execute() clears bits under PRIMASK --
 * so the read-modify-writes on this word are atomic in practice. */
static volatile int softirq_pending;
/* Indexed by enum softirq_type_t (SIRQ_SVC_CALL, SIRQ_PAGEFAULT,
 * SIRQ_IRQ); keep in sync with the enum in kern/softirq.h. */
static void (*const softirq_func[SIRQ_LAST])() = {
    softirq_svc, softirq_pagefault, softirq_irq};

void softirq_pend(enum softirq_type_t type) { softirq_pending |= 1 << type; }

bool softirq_any_pending() { return softirq_pending != 0; }

void softirq_schedule(enum softirq_type_t type)
{
    softirq_pend(type);
    set_thread_state(get_kernel_tcb(), TS_RUNNABLE);
}

void softirq_execute()
{
    int softirq_pending_buf;
retry:
    softirq_pending_buf = softirq_pending;
    for (int i = 0; i < SIRQ_LAST; ++i)
    {
        if (softirq_pending_buf & (1 << i))
        {
            softirq_func[i]();
        }
    }

    // Assert whether all softirqs are handled and update accordingly.
    /* Kernel-thread (thread-mode) context: nestable PRIMASK
     * save/restore around the heap mutation, see the concurrency note
     * in kern/include/kern/irq.h. */
    const unsigned primask = save_and_disable_interrupts();
    softirq_pending_buf = softirq_pending &= ~softirq_pending_buf;
    if (softirq_pending_buf == 0)
    {
        set_thread_state(get_kernel_tcb(), TS_INACTIVE);
    }

    restore_interrupts(primask);

    if (softirq_pending_buf)
        goto retry;
}
