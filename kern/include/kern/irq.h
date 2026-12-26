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
 * attach/detach) and by delete_thread. All scheduler-heap mutations in
 * this kernel happen either with interrupts disabled or in SVC context,
 * which external IRQs (priority 2) cannot preempt (SVCall runs at
 * priority 1); the ISR therefore never races a half-finished heap
 * operation, and the single-word latch store is atomic.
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
