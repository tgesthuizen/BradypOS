#include <kern/memory.h>
#include <kern/platform.h>
#include <kern/syscall.h>
#include <kern/systhread.h>
#include <kern/thread.h>
#include <l4/errors.h>
#include <l4/kip.h>
#include <l4/space.h>
#include <l4/thread.h>
#include <stddef.h>

extern L4_kip_t the_kip;
extern L4_fpage_t kip_fpage;

void syscall_space_control()
{
    unsigned *sp = (unsigned *)caller->ctx.sp;
    L4_thread_id space_specifier = sp[THREAD_CTX_STACK_R0];
    unsigned control = sp[THREAD_CTX_STACK_R1];
    L4_fpage_t kip_area;
    kip_area.raw = sp[THREAD_CTX_STACK_R2];
    L4_fpage_t utcb_area;
    utcb_area.raw = sp[THREAD_CTX_STACK_R3];
    L4_thread_id redirector = caller->ctx.r[THREAD_CTX_R4];

    (void)control;
    // TODO: Implement
    (void)redirector;

    struct tcb_t *target_thread = find_thread_by_global_id(space_specifier);
    if (target_thread == NULL)
    {
        sp[THREAD_CTX_STACK_R0] = 0;
        caller->utcb->error = L4_error_invalid_space;
        return;
    }
    /* A kernel thread (thread number below L4_USER_THREAD_START) has no
     * address space and can never be a space specifier: create_as() on
     * it and the sibling-list surgery below would corrupt kernel state.
     * Reject it for ALL caller classes -- the privileged path (root) has
     * no other guard, and the unprivileged self-service path must not
     * see it either. Root itself is user-numbered (thread no ==
     * L4_USER_THREAD_START) and assigns itself an AS at boot through
     * this syscall, so it is not affected. */
    if (L4_thread_no(target_thread->global_id) < L4_USER_THREAD_START)
    {
        sp[THREAD_CTX_STACK_R0] = 0;
        caller->utcb->error = L4_error_invalid_space;
        return;
    }
    if (kip_area.raw != kip_fpage.raw)
    {
        sp[THREAD_CTX_STACK_R0] = 0;
        caller->utcb->error = L4_error_kip_area;
        return;
    }

    /* L4 X.2 p.47 marks SpaceControl [Privileged Systemcall]: only
     * privileged threads -- members of an initial thread's address
     * space (spec p.7) -- may configure address spaces. The former
     * unprivileged self-service exception (issue #61, a documented
     * deviation) is removed: unprivileged pagers get their children's
     * fresh address spaces configured by root through the
     * ROOT_THREAD_CREATE protocol (usr/root/spawn.c) instead. */
    if (!as_is_privileged(caller->as))
    {
        sp[THREAD_CTX_STACK_R0] = 0;
        caller->utcb->error = L4_error_no_privilege;
        return;
    }

    if (target_thread->as == NULL)
    {
        struct as_t *new_as = create_as(target_thread);
        if (new_as == NULL)
        {
            /* Address-space pool exhausted: a recoverable error (the
             * space_control self-service case lets unprivileged pagers
             * create address spaces), not a panic. */
            sp[THREAD_CTX_STACK_R0] = 0;
            caller->utcb->error = L4_error_no_memory;
            return;
        }
        /* create_as heads the new AS's sibling list with the target
         * thread and clears its sibling links. */
        new_as->utcb_page = L4_nilpage;
        /* L4 X.2 p.7: threads belonging to the initial boot-time
         * address space are privileged. The root task is an initial
         * thread, so its AS is recorded as the initial AS
         * (as_is_privileged() in kern/memory.c, replacing the former
         * per-AS flag); its threads run with CONTROL.nPRIV=0 and keep
         * full hardware access via the MPU background region (the root
         * task is the trusted init and must write freshly allocated
         * pages before mapping them into children). All other address
         * spaces run unprivileged. */
        if (target_thread == get_root_tcb())
            as_set_initial(new_as);
        target_thread->as = new_as;
    }

    if (target_thread->as->utcb_page.raw != 0)
    {
        // The error here really is that the address space was already
        // initialized
        sp[THREAD_CTX_STACK_R0] = 0;
        caller->utcb->error = L4_error_utcb_area;
        return;
    }

    /* Record the KIP and UTCB areas as mappings of the address space
     * so that unprivileged threads get MPU regions for them (the KIP
     * read-only, the UTCB area read/write). Mappings already covered
     * by a segment mapping (e.g. the UTCB page inside the rw segment)
     * are folded into the covering entry by as_map. The UTCB area is
     * mapped read/write regardless of the rights bits the caller
     * encoded in the fpage: UTCBs must be writable, and callers must
     * not be able to widen the mapping beyond that. utcb_page is
     * assigned only after both mappings applied, so a failed call
     * leaves the address space uninitialized and retryable. The
     * entries record the configuring caller as their provenance
     * (mapper), so a later unmap by that caller cascades to them per
     * L4 X.2 §4.2. */
    if (as_map(target_thread->as, L4_address(kip_area), L4_size_log2(kip_area),
               L4_rights(kip_area), caller->as, L4_address(kip_area)) != 0 ||
        as_map(target_thread->as, L4_address(utcb_area),
               L4_size_log2(utcb_area), L4_readable | L4_writable, caller->as,
               L4_address(utcb_area)) != 0)
    {
        sp[THREAD_CTX_STACK_R0] = 0;
        caller->utcb->error = L4_error_no_memory;
        return;
    }
    target_thread->as->utcb_page = utcb_area;

    if (!L4_is_nil_fpage(kip_area) && !L4_is_nil_fpage(utcb_area) &&
        fpage_contains_object(utcb_area, target_thread->utcb, L4_UTCB_SIZE) &&
        !L4_is_nil_thread(target_thread->pager))
    {
        write_utcb(target_thread);
        /* Thread-mode heap mutation (kernel-thread context): wrap like
         * the sites in kern/syscall/ipc.c set_thread_state_threadmode() -- see
         * the concurrency note there and in kern/include/kern/irq.h. */
        const unsigned primask = save_and_disable_interrupts();
        set_thread_state(target_thread, TS_ACTIVE);
        restore_interrupts(primask);
    }

    sp[THREAD_CTX_STACK_R0] = 1;
    sp[THREAD_CTX_STACK_R1] = 0;
}
