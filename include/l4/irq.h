#ifndef BRADYPOS_L4_IRQ_H
#define BRADYPOS_L4_IRQ_H

#include <l4/syscalls.h>
#include <l4/thread.h>
#include <stdbool.h>

/*
 * Userspace interrupt handling: L4-style interrupt IPC.
 *
 * The kernel catches external interrupts (NVIC inputs 0..31) and delivers
 * them as IPC messages to the thread registered for the IRQ, with the
 * kernel acting as the sender. Registration, delivery and re-arming:
 *
 * - L4_irq_attach(irq) registers the calling thread as the handler of
 *   `irq` and enables the IRQ line at the NVIC. Attaching a different
 *   existing thread is allowed (interrupt-pager model, pass its global
 *   id via L4_irq_control); an IRQ already registered to another thread
 *   rejects the attach. Attaching self passes L4_NILTHREAD as handler
 *   and the kernel substitutes the caller -- this never reads the UTCB
 *   global_id field, which root's pager start protocol can clobber.
 * - When the IRQ fires, the kernel ISR masks the line at the NVIC and
 *   latches the IRQ; the kernel thread then delivers an IRQ message to
 *   the registered thread -- immediately if that thread is blocked in a
 *   compatible receive, otherwise when it next receives.
 * - The IRQ message has tag {u=1, t=0, label=L4_IRQ_MSG_LABEL}, MR1 =
 *   the IRQ number, and the sender (UTCB sender field and the L4_ipc
 *   `from` out parameter) = the IRQ's pseudo thread id
 *   (L4_irq_thread_id(irq)). A thread can wait specifically for one IRQ
 *   by receiving from that pseudo id, or for any IRQ among other
 *   messages by receiving from L4_ANYTHREAD.
 * - The IRQ line stays masked until the handler thread re-arms it with
 *   L4_irq_unmask(irq) -- after it serviced the hardware. This is the
 *   flow control that prevents level-triggered IRQ storms.
 * - L4_irq_detach(irq) removes the registration (only the registered
 *   thread itself may detach). Detach does not change the NVIC line
 *   state; a line that fires while unregistered is masked and latched by
 *   the kernel and delivered to a future attacher -- it never halts the
 *   machine.
 *
 * IRQs nobody registered for: the kernel masks the line and latches the
 * IRQ (see above); nothing is delivered and nothing halts.
 *
 * The syscall slot used is SYS_PROCESSOR_CONTROL (r0 = op, r1 = irq,
 * r2 = handler thread id, return in r0): interrupt-controller
 * configuration is processor control, and the slot is otherwise
 * unimplemented. SYS_EXCHANGE_REGISTERS was rejected: it manipulates a
 * thread's register state, which IRQ registration is not.
 */

enum
{
    /* External interrupt lines (NVIC inputs) on the RP2040. */
    L4_IRQ_COUNT = 32,
    /* Thread-number base of the IRQ pseudo thread ids: IRQ n is named
     * L4_global_id(L4_IRQ_THREAD_START + n, 1). The range 0x10..0x2f
     * sits below the system threads (L4_SYSTEM_THREAD_START = 0x30) and
     * the user threads (L4_USER_THREAD_START = 0x40), so pseudo ids
     * never collide with real threads and never resolve in the kernel's
     * thread table. */
    L4_IRQ_THREAD_START = 0x10,
};

/* Message label of kernel-delivered IRQ messages. Must not collide with
 * the term/service protocol labels (include/term.h, include/service.h). */
#define L4_IRQ_MSG_LABEL 0x1E1u

inline L4_thread_id L4_irq_thread_id(unsigned irq)
{
    return L4_global_id(L4_IRQ_THREAD_START + irq, 1);
}
inline bool L4_is_irq_thread(L4_thread_id tid)
{
    const unsigned no = L4_thread_no(tid);
    return no >= L4_IRQ_THREAD_START && no < L4_IRQ_THREAD_START + L4_IRQ_COUNT;
}
inline unsigned L4_irq_number_from_thread(L4_thread_id tid)
{
    return L4_thread_no(tid) - L4_IRQ_THREAD_START;
}

enum L4_irq_op
{
    L4_IRQ_OP_ATTACH,
    L4_IRQ_OP_DETACH,
    L4_IRQ_OP_UNMASK,
};

enum L4_irq_result
{
    L4_IRQ_OK = 0,
    L4_IRQ_ERR_INVAL = -1,          /* unknown op or irq >= L4_IRQ_COUNT */
    L4_IRQ_ERR_REGISTERED = -2,     /* IRQ already registered elsewhere */
    L4_IRQ_ERR_NOT_REGISTERED = -3, /* IRQ has no registered handler */
    L4_IRQ_ERR_NO_THREAD = -4,      /* handler thread does not exist */
    L4_IRQ_ERR_DENIED = -5,         /* caller is not the registered handler */
};

inline int L4_irq_control(enum L4_irq_op op, unsigned irq, L4_thread_id handler)
{
    register unsigned r0 asm("r0") = (unsigned)op;
    register unsigned r1 asm("r1") = irq;
    register L4_thread_id r2 asm("r2") = handler;
    register int ret asm("r0");
    asm volatile("movs r7, %[SYS_PROCESSOR_CONTROL]\n\t"
                 "svc #0\n\t"
                 : "=r"(ret)
                 : [SYS_PROCESSOR_CONTROL] "i"(SYS_PROCESSOR_CONTROL), "0"(r0),
                   "r"(r1), "r"(r2)
                 : "r7", "memory");
    return ret;
}

/* Registers the calling thread as handler of `irq` and enables the IRQ
 * line. Returns L4_IRQ_OK or a negative L4_irq_result. */
int L4_irq_attach(unsigned irq);
/* Removes the calling thread's registration for `irq`. */
int L4_irq_detach(unsigned irq);
/* Re-enables the IRQ line at the NVIC after the handler serviced the
 * hardware. Only the registered handler may unmask. */
int L4_irq_unmask(unsigned irq);

#endif
