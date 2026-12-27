#ifndef BRADYPOS_KERN_FAULT_H
#define BRADYPOS_KERN_FAULT_H

#include <l4/fpage.h>
#include <stdbool.h>

struct tcb_t;

/* Result of classifying a user-thread HardFault. */
struct fault_info
{
    unsigned address; /* faulting data/fetch address */
    unsigned ip;      /* faulting user-level instruction pointer */
    unsigned rwx;     /* fault reason, L4 rights bits (r/w/x) */
};

/* Classify the fault described by the exception frame `frame` (the
 * stacked r0-r3, r12, lr, pc, xPSR) of thread `tcb`.
 * `saved_r4_r11` holds the thread's r4-r11 registers (not stacked by
 * hardware; saved by the isr_hardfault wrapper), laid out as
 * {r8, r9, r10, r11, r4, r5, r6, r7}.
 *
 * Returns false when the fault cannot be classified (undecodable
 * faulting instruction); the caller then kills the thread. */
bool fault_classify(struct tcb_t *tcb, const unsigned *frame,
                    const unsigned *saved_r4_r11,
                    struct fault_info *out);

/* The HardFault C handler (__isr_hardfault) is static to kern/fault.c:
 * its only reference is the `bl __isr_hardfault` inside the naked
 * isr_hardfault wrapper's asm string, which the compiler cannot see.
 * It therefore carries __attribute__((used)) -- without it, LTO
 * builds internalize and drop the handler and the kernel fails to
 * link (same pattern as __isr_svcall/__isr_systick in
 * kern/syscall.c/kern/kalarm.c). */

#endif
