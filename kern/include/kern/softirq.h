#ifndef BRADYPOS_KERN_SOFTIRQ_H
#define BRADYPOS_KERN_SOFTIRQ_H

#include <stdbool.h>

enum softirq_type_t
{
    SIRQ_SVC_CALL,
    /* A user thread faulted and was parked in a kernel-generated
     * pagefault IPC (L4 X.2 §7.3); deliver the message to its pager if
     * the pager is already blocked in receive. */
    SIRQ_PAGEFAULT,
    SIRQ_IRQ,

    SIRQ_LAST
};

/* ISR-safe variant: only sets the pending bit (a single volatile
 * read-modify-write whose writers cannot preempt each other -- see the
 * concurrency note in kern/include/kern/irq.h). Does NOT wake the
 * kernel thread and performs no scheduler-heap mutation; the wake-up
 * happens in PendSV context (kern/thread.c, schedule_next_thread).
 * This is what the external-IRQ ISR uses. */
void softirq_pend(enum softirq_type_t type);

/* SVC-context variant: sets the pending bit and wakes the kernel
 * thread directly. Safe because SVCall (priority 1) cannot be
 * preempted by SysTick or the external IRQs (priority 2) or PendSV
 * (priority 3). Used by __isr_svcall. */
void softirq_schedule(enum softirq_type_t type);

/* True when any softirq bit is pending. Read in PendSV context
 * (schedule_next_thread) to decide whether to wake the kernel thread. */
bool softirq_any_pending();

void softirq_execute();

#endif
