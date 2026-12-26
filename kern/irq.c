#include <kern/debug.h>
#include <kern/interrupts.h>
#include <kern/irq.h>
#include <kern/softirq.h>
#include <kern/syscall.h>
#include <kern/thread.h>
#include <l4/ipc.h>
#include <l4/irq.h>
#include <stddef.h>

/* See kern/include/kern/irq.h for the layout rationale and the exact
 * RAM cost (8 bytes x 32 IRQs = 256 bytes BSS). Zero-initialized at
 * boot: handler == L4_NILTHREAD (unregistered), latched == false. */
static struct irq_state_t irq_states[L4_IRQ_COUNT];

/* Defined below; forward-declared so the naked wrapper's asm reference
 * resolves within this translation unit. */
static __attribute__((used)) void external_irq_handler(unsigned irq);

/* Single entry point for all 32 external IRQs (referenced by the
 * vector table in kern/vector.c): the IRQ number is read from IPSR.
 *
 * LTO note: this naked wrapper and its C body live in the SAME
 * translation unit, with the body static __attribute__((used)) -- the
 * proven DECLARE_ISR pattern (kern/include/kern/interrupts.h). When
 * the wrapper lived in kern/vector.c, the asm-only cross-TU reference
 * to external_irq_handler was invisible to the LTO plugin and the
 * optimized (LTO) kernel link failed with "undefined reference to
 * 'external_irq_handler'" / "dangerous relocation". The wrapper must
 * stay global (the vector table references it from C); only the C
 * body is TU-local. The body is tiny (mask + latch + softirq pend +
 * PendSV pend) because ISRs run on the 512-byte main stack; delivery
 * happens on the kernel thread. */
__attribute__((naked)) void isr_external_irq()
{
    __asm__ volatile("mrs r0, ipsr\n\t"
                     "sub r0, #16\n\t"
                     ".global unhandled_user_irq_num_in_r0\n"
                     ".hidden unhandled_user_irq_num_in_r0\n"
                     "unhandled_user_irq_num_in_r0:\n\t"
                     /* Save the user GOT base (r9) and lr, restore the
                      * kernel GOT base, call the C handler with the IRQ
                      * number in r0. */
                     "movs r1, r9\n\t"
                     "push {r1, lr}\n\t"
                     "ldr r1, =" KERN_STACK_REGION_BASE_STR "\n\t"
                     "ldr r1, [r1]\n\t"
                     "mov r9, r1\n\t"
                     "bl external_irq_handler\n\t"
                     "pop {r1}\n\t"
                     "movs r9, r1\n\t"
                     "pop {pc}\n\t"
                     ".pool\n\t"
                     :
                     :
                     : "r0", "r1");
}

bool irq_registered_to(const struct tcb_t *thread, unsigned irq)
{
    return irq_states[irq].handler == thread->global_id;
}

bool irq_is_latched(unsigned irq) { return irq_states[irq].latched; }

int irq_find_latched(struct tcb_t *thread, L4_thread_id from_specifier)
{
    /* Only receives that accept any sender can match an IRQ message; a
     * receive waiting for one specific partner must not be hijacked by
     * an interrupt. IRQ pseudo-id receives are handled by the caller
     * via irq_is_latched(). */
    if (from_specifier != L4_ANYTHREAD && from_specifier != L4_ANYLOCALTHREAD)
        return -1;
    for (unsigned irq = 0; irq < L4_IRQ_COUNT; ++irq)
    {
        if (irq_states[irq].latched &&
            irq_states[irq].handler == thread->global_id)
            return (int)irq;
    }
    return -1;
}

void irq_deliver(struct tcb_t *thread, unsigned irq)
{
    irq_states[irq].latched = false;
    /* Craft the IRQ message directly into the receiver's UTCB: the
     * kernel is the sender, so copy_payload() is not involved (there is
     * no sender TCB). Tag: one untyped word (the IRQ number) with label
     * L4_IRQ_MSG_LABEL; the UTCB sender field and the receiver's saved
     * r0 (the L4_ipc `from` out parameter, cf. copy_payload) carry the
     * IRQ's pseudo thread id. The NVIC line stays masked -- the handler
     * re-arms it with L4_irq_unmask() after servicing the hardware. */
    thread->utcb->mr[0] =
        (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = L4_IRQ_MSG_LABEL}
            .raw;
    thread->utcb->mr[1] = irq;
    thread->utcb->sender = L4_irq_thread_id(irq);
    unsigned *const sp = (unsigned *)thread->ctx.sp;
    sp[THREAD_CTX_STACK_R0] = L4_irq_thread_id(irq);
    /* Kernel-thread (thread-mode) context when called from softirq_irq()
     * or ipc_recv(): nestable PRIMASK save/restore around the heap
     * mutation, see the concurrency note in kern/include/kern/irq.h. */
    const unsigned primask = save_and_disable_interrupts();
    set_thread_state(thread, TS_RUNNABLE);
    restore_interrupts(primask);
}

/* A recv-blocked thread accepts an IRQ message when it waits for any
 * sender, for any local sender (single address space: the kernel is
 * "local" to everyone), or specifically for this IRQ's pseudo thread
 * id. */
static bool irq_recv_compatible(const struct tcb_t *thread, unsigned irq)
{
    return thread->ipc_from == L4_ANYTHREAD ||
           thread->ipc_from == L4_ANYLOCALTHREAD ||
           thread->ipc_from == L4_irq_thread_id(irq);
}

void softirq_irq()
{
    for (unsigned irq = 0; irq < L4_IRQ_COUNT; ++irq)
    {
        if (!irq_states[irq].latched)
            continue;
        struct tcb_t *const handler =
            find_thread_by_global_id(irq_states[irq].handler);
        /* Unregistered IRQs, and IRQs whose handler is not currently
         * blocked in a compatible receive, stay latched (and masked):
         * nothing is delivered, nothing halts. The IRQ is delivered
         * when the handler next receives (ipc_recv hook) or, after a
         * fresh attach, to the new handler. */
        if (handler == NULL || handler->state != TS_RECV_BLOCKED ||
            !irq_recv_compatible(handler, irq))
            continue;
        irq_deliver(handler, irq);
    }
}

static __attribute__((used)) void external_irq_handler(unsigned irq)
{
    /* Mask the line at the NVIC first: external IRQs are
     * level-triggered, so an unmasked line would re-enter this ISR
     * immediately after the exception return and starve the kernel
     * thread that delivers the IRQ message. The line is re-armed
     * exclusively by the registered handler thread via
     * L4_irq_unmask() after it serviced the hardware. */
    nvic_set_enabled(irq, false);
    /* Latch the IRQ, then defer EVERYTHING else to PendSV/kernel-thread
     * context. This ISR performs no scheduler-heap mutation and no
     * wake-up: the kernel thread is woken in schedule_next_thread()
     * (kern/thread.c), which runs in PendSV context with interrupts
     * disabled. See the concurrency note in kern/include/kern/irq.h.
     * The ISR body stays tiny because ISRs run on the 512-byte main
     * stack. */
    irq_states[irq].latched = true;
    softirq_pend(SIRQ_IRQ);
    pend_pendsv();
}

static int irq_control(struct tcb_t *caller_tcb, unsigned op, unsigned irq,
                       L4_thread_id handler)
{
    if (irq >= L4_IRQ_COUNT)
        return L4_IRQ_ERR_INVAL;
    struct irq_state_t *const state = &irq_states[irq];
    switch (op)
    {
    case L4_IRQ_OP_ATTACH:
    {
        /* Interrupt-pager model: any existing thread may be registered
         * as the handler, not just the caller. L4_NILTHREAD names the
         * caller itself -- attaching self must not require reading the
         * UTCB global_id field, which root's pager start protocol can
         * clobber (usr/root/exec.c writes the UTCB address at [__sp],
         * which coincides with __utcb for some binaries). */
        if (handler == L4_NILTHREAD)
            handler = caller_tcb->global_id;
        if (find_thread_by_global_id(handler) == NULL)
            return L4_IRQ_ERR_NO_THREAD;
        if (state->handler != L4_NILTHREAD && state->handler != handler)
            return L4_IRQ_ERR_REGISTERED;
        /* Kernel-thread (thread-mode) context: nestable PRIMASK
         * save/restore, see the concurrency note in
         * kern/include/kern/irq.h. */
        const unsigned primask = save_and_disable_interrupts();
        state->handler = handler;
        /* Arm the line. An IRQ that is already pending at the NVIC
         * enters the ISR right after this syscall returns. */
        nvic_set_enabled(irq, true);
        restore_interrupts(primask);
        return L4_IRQ_OK;
    }
    case L4_IRQ_OP_DETACH:
    {
        if (state->handler == L4_NILTHREAD)
            return L4_IRQ_ERR_NOT_REGISTERED;
        if (state->handler != caller_tcb->global_id)
            return L4_IRQ_ERR_DENIED;
        /* Detach clears the registration only; the NVIC line state is
         * left alone (see include/l4/irq.h): a line that fires while
         * unregistered is masked and latched by the ISR. */
        const unsigned primask = save_and_disable_interrupts();
        state->handler = L4_NILTHREAD;
        restore_interrupts(primask);
        return L4_IRQ_OK;
    }
    case L4_IRQ_OP_UNMASK:
        if (state->handler == L4_NILTHREAD)
            return L4_IRQ_ERR_NOT_REGISTERED;
        if (state->handler != caller_tcb->global_id)
            return L4_IRQ_ERR_DENIED;
        nvic_set_enabled(irq, true);
        return L4_IRQ_OK;
    }
    return L4_IRQ_ERR_INVAL;
}

void syscall_processor_control()
{
    unsigned *const sp = (unsigned *)caller->ctx.sp;
    const unsigned op = sp[THREAD_CTX_STACK_R0];
    const unsigned irq = sp[THREAD_CTX_STACK_R1];
    const L4_thread_id handler = (L4_thread_id)sp[THREAD_CTX_STACK_R2];
    sp[THREAD_CTX_STACK_R0] = (unsigned)irq_control(caller, op, irq, handler);
    unblock_caller();
}

void irq_on_thread_delete(L4_thread_id thread_id)
{
    for (unsigned irq = 0; irq < L4_IRQ_COUNT; ++irq)
    {
        if (irq_states[irq].handler == thread_id)
            irq_states[irq].handler = L4_NILTHREAD;
    }
}
