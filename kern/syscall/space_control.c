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

    /* Space control configures address spaces (KIP/UTCB areas and,
     * below, the mappings recorded for them). With the MPU those
     * mappings are protection-relevant, so reconfiguring a LIVE address
     * space stays privileged-only (root configures every AS it creates).
     *
     * Self-service exception (documented deviation from L4 X.2, which
     * marks SpaceControl [Privileged Systemcall] -- strict enforcement
     * is planned under issue #52; the boundaries here exist because
     * the MPU makes address spaces protection domains): an unprivileged
     * PAGER may initialize the address space of a thread it created -- either a
     * still-unassigned thread (as == NULL, the thread_control
     * dest==space_specifier path) or one whose AS exists but has no
     * UTCB area yet (a retried, previously failed initialization). This
     * is what lets a pager resolve pagefaults with map-item replies: the
     * faulter must live in a DIFFERENT address space than the pager
     * (a same-AS map is a spec no-op), and creating that space needs
     * space_control. The caller gains nothing it did not already have:
     * the fresh AS is unprivileged, the KIP area is pinned to the
     * kernel's own KIP fpage (checked above), and the UTCB area must
     * lie inside memory the caller could map itself (rights-bounded
     * below). Joining, leaving or reconfiguring existing address spaces
     * remains privileged-only. */
    const bool privileged_caller = as_is_privileged(caller->as);
    if (!privileged_caller)
    {
        const bool unassigned_or_uninitialized =
            target_thread->as == NULL ||
            (target_thread->as->utcb_page.raw == 0 &&
             !as_is_privileged(target_thread->as));
        if (!unassigned_or_uninitialized || target_thread == get_root_tcb() ||
            L4_thread_no(target_thread->global_id) < L4_USER_THREAD_START ||
            !L4_same_threads(target_thread->pager, caller->global_id))
        {
            sp[THREAD_CTX_STACK_R0] = 0;
            caller->utcb->error = L4_error_no_privilege;
            return;
        }
        /* The UTCB area is mapped with fixed R|W rights regardless of
         * the rights bits the caller encoded (UTCBs must be writable),
         * so bound it to memory the caller could map itself: the fpage
         * must be well-formed (as_map re-checks) and fully covered by a
         * single mapping of the caller's own address space carrying at
         * least R|W. This keeps the fixed-rights mapping from becoming
         * a backdoor for mapping peripherals or flash R|W into a fresh
         * AS. */
        const unsigned utcb_base = L4_address(utcb_area);
        const unsigned utcb_size_log2 = L4_size_log2(utcb_area);
        if (utcb_size_log2 < 9 || utcb_size_log2 > 31 ||
            (utcb_base & ((1u << utcb_size_log2) - 1)) != 0 ||
            utcb_base + (1u << utcb_size_log2) < utcb_base ||
            (as_rights_on(caller->as, utcb_base, utcb_size_log2) &
             (L4_readable | L4_writable)) != (L4_readable | L4_writable))
        {
            sp[THREAD_CTX_STACK_R0] = 0;
            caller->utcb->error = L4_error_utcb_area;
            return;
        }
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
