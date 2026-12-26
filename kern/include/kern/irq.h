#ifndef BRADYPOS_KERN_IRQ_H
#define BRADYPOS_KERN_IRQ_H

#include <l4/irq.h>
#include <l4/thread.h>
#include <stdbool.h>

struct tcb_t;

/*
 * Per-IRQ registration state for userspace interrupt handling.
 *
 * RAM cost: sizeof(struct irq_state_t) == 8 bytes (4-byte thread id +
 * 1-byte flag + 3 bytes padding) x L4_IRQ_COUNT (32) = 256 bytes of
 * kernel BSS, i.e. 0.1% of the RP2040's 264 KB SRAM. A fixed
 * 32-entry array was chosen over a sparse list because the ISR and
 * softirq lookups must be O(1) and branch-predictable, and 256 bytes
 * is negligible against the 16-entry TCB store (~1 KB) already
 * resident. The array is zero-initialized at boot, which already
 * encodes "unregistered, not latched" (L4_NILTHREAD == 0), so no
 * runtime init is needed.
 *
 * Concurrency: irq_states[] is written by the external-IRQ ISR (latch
 * bit only), by the kernel thread (softirq delivery, syscall
 * attach/detach) and by delete_thread.
 *
 * Interrupt priorities (configured in interrupts_init(), kern/
 * interrupts.c, before interrupts are enabled): all 32 external IRQs
 * are programmed to priority 2 via NVIC_IPR -- the same as SysTick --
 * SVCall runs at priority 1 (SHPR2) and PendSV at priority 3 (SHPR3).
 * Lower number = higher urgency; an exception can only be preempted by
 * a strictly higher-priority one.
 *
 * Scheduler-heap mutation discipline (why the ISR does none):
 * - The external-IRQ ISR (external_irq_handler) only masks the NVIC
 *   line, stores the latch bit, sets the softirq-pending bit and pends
 *   PendSV (ICSR.PENDSVSET). It performs NO scheduler-heap mutation
 *   and does not wake the kernel thread itself.
 * - The kernel thread is woken in schedule_next_thread() (kern/
 *   thread.c), which runs in PendSV context with interrupts disabled
 *   (PRIMASK) around every heap/kalarm mutation, so those
 *   read-modify-writes are atomic against SysTick (priority 2)
 *   preemption of PendSV (priority 3). PRIMASK in the preemptor would
 *   NOT make a suspended context's half-finished op atomic -- which is
 *   why the window is closed on the PendSV side.
 * - SVC-context heap mutations (__isr_svcall's set_thread_state and
 *   softirq_schedule) are intentionally unprotected but safe by
 *   priority: SVCall (priority 1) cannot be preempted by SysTick or
 *   external IRQs (priority 2) or PendSV (priority 3), and no svc
 *   instruction executes in handler mode. (NMI/HardFault can preempt
 *   anything but are fatal anyway.)
 * - SysTick-ISR heap mutations (unpause_thread, do_ipc_timeout) are
 *   PRIMASK-wrapped.
 * - The softirq-pending bit RMW is atomic in practice: its writers
 *   are SVC context and the external-IRQ ISR, which cannot preempt
 *   each other, and softirq_execute() clears bits under PRIMASK.
 *
 * Known remaining gap (tracked as a separate audit finding, not fixed
 * here): unprotected heap mutations on the kernel thread in thread
 * mode (e.g. do_ipc's done-case set_thread_state in kern/syscall/
 * ipc.c) can be suspended mid-op by SysTick/PendSV preemption; the
 * preemptor's own PRIMASK does not make the suspended op atomic.
 */
struct irq_state_t
{
    /* Global id of the thread registered to serve this IRQ,
     * L4_NILTHREAD when unregistered. */
    L4_thread_id handler;
    /* Set by the ISR when the IRQ fires; cleared when the IRQ message
     * is delivered to the handler thread. An IRQ that fires while
     * unregistered (or while the handler is not receiving) stays
     * latched and masked until a handler attaches and receives. */
    bool latched;
};

/* C body of the external-IRQ ISR, called from isr_external_irq
 * (kern/vector.c) with the IRQ number in r0. Runs on the main stack:
 * masks the NVIC line, latches the IRQ and defers delivery to the
 * kernel thread via the SIRQ_IRQ softirq. */
void external_irq_handler(unsigned irq);

/* SIRQ_IRQ softirq handler (kernel thread context): delivers latched
 * IRQs whose registered handler is currently blocked in a compatible
 * receive. */
void softirq_irq();

/* SYS_PROCESSOR_CONTROL handler: L4_IRQ_OP_ATTACH/DETACH/UNMASK. */
void syscall_processor_control();

/* IPC integration (used by kern/syscall/ipc.c): */

/* True when `thread` is the registered handler of `irq`. */
bool irq_registered_to(const struct tcb_t *thread, unsigned irq);
/* True when `irq` has fired but not yet been delivered. */
bool irq_is_latched(unsigned irq);
/* Returns the number of a latched IRQ registered to `thread` that
 * matches an L4_ANYTHREAD/L4_ANYLOCALTHREAD receive specifier, or -1.
 * Receives that wait for a specific partner never match IRQs. */
int irq_find_latched(struct tcb_t *thread, L4_thread_id from_specifier);
/* Delivers the IRQ message for `irq` into `thread`'s UTCB and wakes it
 * (kernel-as-sender; clears the latch). `thread` must be the
 * registered handler and currently in a receive (blocked or in its
 * receive phase). */
void irq_deliver(struct tcb_t *thread, unsigned irq);

/* Thread lifecycle: drops all IRQ registrations of a deleted thread
 * (called from delete_thread). Latched IRQs stay latched and are
 * delivered to a future attacher. */
void irq_on_thread_delete(L4_thread_id thread_id);

#endif
