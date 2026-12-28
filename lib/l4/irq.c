#include <l4/irq.h>

/* Emission declarations for the C99 `inline` definitions in
 * include/l4/irq.h (same pattern as lib/l4/thread.c and lib/l4/ipc.c):
 * a plain declaration without `inline` makes the compiler emit the
 * external definition that kernel and userspace objects link against. */
L4_thread_id L4_irq_thread_id(unsigned irq);
bool L4_is_irq_thread(L4_thread_id tid);
unsigned L4_irq_number_from_thread(L4_thread_id tid);
int L4_irq_control(enum L4_irq_op op, unsigned irq, L4_thread_id handler);

int L4_irq_attach(unsigned irq)
{
    /* L4_NILTHREAD names the caller itself; the kernel substitutes the
     * caller's global id (attaching self must not read the UTCB
     * global_id field, which root's start protocol can clobber). */
    return L4_irq_control(L4_IRQ_OP_ATTACH, irq, L4_NILTHREAD);
}

int L4_irq_detach(unsigned irq)
{
    return L4_irq_control(L4_IRQ_OP_DETACH, irq, L4_NILTHREAD);
}

int L4_irq_unmask(unsigned irq)
{
    return L4_irq_control(L4_IRQ_OP_UNMASK, irq, L4_NILTHREAD);
}
