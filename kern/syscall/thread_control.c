#include <kern/debug.h>
#include <kern/memory.h>
#include <kern/platform.h>
#include <kern/syscall.h>
#include <kern/systhread.h>
#include <kern/thread.h>
#include <l4/errors.h>
#include <l4/space.h>
#include <l4/thread.h>
#include <stddef.h>

/* True when `page` fully contains [object_base, object_base+object_size).
 * All arithmetic is 64-bit: 32-bit sums wrap (e.g. object_base == -1,
 * the "don't change" sentinel userspace passes), which used to make the
 * containment check pass for almost any fpage. Fpages whose size
 * exceeds the address space (s + 9 > 31, where L4_size's shift is
 * undefined) never contain anything. */
bool fpage_contains_object(L4_fpage_t page, void *object_base,
                           size_t object_size)
{
    /* Overflow-safe containment check: the object must lie entirely
     * inside the fpage. A nil fpage contains nothing, and fpages whose
     * size exceeds the address space (size_log2 > 31, where L4_size's
     * shift would be undefined -- note L4_complete_address_space
     * encodes s = 0x3F) never contain anything; fail closed. Written
     * without ever forming page_base + page_size or obj_base +
     * object_size, so a wraparound cannot make an out-of-range object
     * pass. */
    if (L4_is_nil_fpage(page))
        return false;
    const unsigned size_log2 = L4_size_log2(page);
    if (size_log2 > 31)
        return false;
    const unsigned page_base = L4_address(page);
    const unsigned page_size = 1u << size_log2;
    const unsigned obj_base = (unsigned)object_base;
    if (obj_base < page_base)
        return false;
    if (object_size > page_size)
        return false;
    return obj_base - page_base <= page_size - object_size;
}

/* Privilege check for thread_control operations, per the L4 X.2 p.7
 * definition (as_is_privileged): kernel threads (as == NULL) and
 * threads of the initial boot-time address space (the root task's)
 * are privileged; every other caller is unprivileged. Unprivileged
 * callers must not be able to move threads into or out of privileged
 * address spaces or delete privileged threads: with the MPU, a
 * privileged address space means full hardware access (PRIVDEFENA
 * background region), so joining root's AS would be a trivial
 * privilege escalation. (L4 X.2 §2.4 p.23 marks ThreadControl
 * [Privileged Systemcall]; the full privileged-only enforcement lands
 * with the syscall gates -- issue #52. This predicate implements the
 * spec's privilege model, replacing the former per-AS flag.) */
static bool caller_is_privileged(void) { return as_is_privileged(caller->as); }

/* Privilege class of a thread: threads of privileged address spaces
 * and genuine kernel threads (as == NULL with a low thread number)
 * are privileged. A user-numbered thread with as == NULL is merely
 * UNASSIGNED (created via the dest==space_specifier path before
 * space_control assigns its AS); it is not privileged -- it cannot
 * run until an AS is assigned (the TS_ACTIVE invariant). */
static bool thread_is_privileged(const struct tcb_t *tcb)
{
    if (tcb->as != NULL)
        return as_is_privileged(tcb->as);
    return L4_thread_no(tcb->global_id) < L4_USER_THREAD_START;
}

static void syscall_thread_control_delete(unsigned *sp, struct tcb_t *dest_tcb)
{
    /* Authorization first: an unprivileged caller gets a clean error,
     * not the root-exited panic below. */
    if (!caller_is_privileged() && thread_is_privileged(dest_tcb))
    {
        sp[THREAD_CTX_STACK_R0] = 0;
        caller->utcb->error = L4_error_no_privilege;
        unblock_caller();
        return;
    }
    if (dest_tcb == get_root_tcb())
    {
        panic("The root thread exited!\n");
    }
    /* Thread-mode heap mutation (kernel-thread context): delete_thread()
     * unlinks kalarm events, the scheduler heap, the thread list and the
     * sibling list -- a multi-op sequence that must be atomic as a unit
     * against PendSV/SysTick preemption. Wrapped like the sites in
     * kern/syscall/ipc.c set_thread_state_threadmode(); see the concurrency
     * note there and in kern/include/kern/irq.h. (The other
     * delete_thread() caller, the HardFault handler in kern/fault.c,
     * needs no wrap: HardFault is synchronous to the faulting context,
     * so it only ever suspends the faulting thread itself -- userspace
     * code, never a half-finished kernel heap op -- and a fault inside
     * kernel context panics instead of deleting.) */
    const unsigned primask = save_and_disable_interrupts();
    delete_thread(dest_tcb);
    restore_interrupts(primask);
    sp[THREAD_CTX_STACK_R0] = 1;
    // Only unblock caller if they haven't deleted themself right now
    if (dest_tcb != caller)
    {
        unblock_caller();
    }
}

static void syscall_thread_control_modify(unsigned *sp, struct tcb_t *dest_tcb,
                                          L4_thread_id dest,
                                          L4_thread_id space_specifier,
                                          L4_thread_id scheduler,
                                          L4_thread_id pager,
                                          void *utcb_location)
{
    struct tcb_t *space_specifier_tcb =
        find_thread_by_global_id(space_specifier);
    struct tcb_t *scheduler_tcb = NULL;
    if (!space_specifier_tcb || space_specifier_tcb->as == NULL)
    {
        /* Nonexistent space specifier, or a thread without an address
         * space (kernel threads): both are invalid space specifiers.
         * The as==NULL check also prevents the NULL dereference below
         * and stops a modify from moving a thread into the privileged
         * as==NULL "kernel thread" class. */
        sp[THREAD_CTX_STACK_R0] = 0;
        caller->utcb->error = L4_error_invalid_space;
        return;
    }
    if (!caller_is_privileged() && (as_is_privileged(space_specifier_tcb->as) ||
                                    thread_is_privileged(dest_tcb)))
    {
        /* Unprivileged callers may not move threads into or out of
         * privileged address spaces (privilege escalation / DoS on the
         * root task). */
        sp[THREAD_CTX_STACK_R0] = 0;
        caller->utcb->error = L4_error_no_privilege;
        return;
    }

    if (!L4_is_nil_thread(scheduler))
    {
        scheduler_tcb = find_thread_by_global_id(scheduler);
        if (scheduler_tcb == NULL)
        {
            sp[THREAD_CTX_STACK_R0] = 0;
            caller->utcb->error = L4_error_invalid_scheduler;
            return;
        }
    }

    /* utcb_location == (void *)-1 means "keep the current UTCB"; any
     * other value must be a writable, suitably aligned address inside
     * the (possibly new) address space's UTCB area. Without an MMU these
     * are the only checks that are sound: alignment (the kernel writes
     * word fields through the pointer, and the address is the thread's
     * local ID, which the spec encodes with the 6 lowermost bits 0 --
     * hence the 64-byte alignment published in the KIP UtcbInfo field),
     * non-NULL, and containment in the UTCB fpage. Anything beyond that
     * (actual writability, aliasing) cannot be validated on this
     * platform. */
    if ((unsigned)utcb_location != (unsigned)-1 &&
        (((unsigned)utcb_location & (L4_UTCB_ALIGN - 1)) != 0 ||
         !fpage_contains_object(space_specifier_tcb->as->utcb_page,
                                utcb_location, L4_UTCB_SIZE)))
    {
        sp[THREAD_CTX_STACK_R0] = 0;
        caller->utcb->error = L4_error_utcb_area;
        return;
    }

    /* NOTE: We do not check for the existence of the pager thread, because
     * according the L4 spec, specifiying an invalid pager thread should not
     * cause an error (at least there is none given). I guess this is fine
     * as the thread will never start anyway without a pager thread that can
     * send it the start message.
     */

    // All checks have passed, modify the tcb
    dest_tcb->global_id = dest;
    if (dest_tcb->as != space_specifier_tcb->as)
    {
        /* Address-space change: move the address-space reference AND
         * the sibling-list membership. The thread must be unlinked
         * from the old AS's list before the reference is dropped (the
         * old list -- and possibly its head pointer -- must not retain
         * a thread that has left, and free_as must not run while the
         * thread is still linked), then linked into the new AS's list
         * so AS-wide operations (local/anylocal IPC searches) find it. */
        if (dest_tcb->as != NULL)
        {
            as_remove_thread(dest_tcb->as, dest_tcb);
            if (--dest_tcb->as->ref_count == 0)
                free_as(dest_tcb->as);
        }
        dest_tcb->as = space_specifier_tcb->as;
        if (dest_tcb->as != NULL)
        {
            ++dest_tcb->as->ref_count;
            as_add_thread(dest_tcb->as, dest_tcb);
        }
    }
    if (scheduler_tcb)
        dest_tcb->scheduler = scheduler;
    if (!L4_same_threads(pager, L4_NILTHREAD))
        dest_tcb->pager = pager;
    if ((unsigned)utcb_location != (unsigned)-1)
        dest_tcb->utcb = utcb_location;
    write_utcb(dest_tcb);
    sp[THREAD_CTX_STACK_R0] = 1;
}

static void syscall_thread_control_create(unsigned *sp, L4_thread_id dest,
                                          L4_thread_id space_control,
                                          L4_thread_id scheduler,
                                          L4_thread_id pager,
                                          void *utcb_location)
{
    struct tcb_t *space_control_tcb = find_thread_by_global_id(space_control);
    if (space_control_tcb == NULL && !L4_same_threads(dest, space_control))
    {
        sp[THREAD_CTX_STACK_R0] = 0;
        caller->utcb->error = L4_error_invalid_space;
        return;
    }
    if (space_control_tcb && space_control_tcb->as == NULL)
    {
        sp[THREAD_CTX_STACK_R0] = 0;
        caller->utcb->error = L4_error_invalid_space;
        return;
    }
    if (!caller_is_privileged() && space_control_tcb != NULL &&
        as_is_privileged(space_control_tcb->as))
    {
        /* Unprivileged callers may not create threads directly in a
         * privileged address space (privilege escalation). */
        sp[THREAD_CTX_STACK_R0] = 0;
        caller->utcb->error = L4_error_no_privilege;
        return;
    }
    struct tcb_t *scheduler_tcb = NULL;
    if (!L4_is_nil_thread(scheduler))
    {
        scheduler_tcb = find_thread_by_global_id(scheduler);
        if (!scheduler_tcb)
        {
            sp[THREAD_CTX_STACK_R0] = 0;
            caller->utcb->error = L4_error_invalid_scheduler;
            return;
        }
    }
    /* UTCB location validation. Without an MMU the sound checks are:
     * non-NULL, 64-byte alignment (L4_UTCB_ALIGN -- the address is the
     * thread's local ID, which spec p.14 encodes with the 6 lowermost
     * bits 0; same bound as the modify path below), and -- when the
     * space specifier names an existing thread whose address space
     * already has a UTCB area -- containment in that fpage. When
     * dest == space_specifier (a new address space is being created) no
     * UTCB area exists yet; containment is then validated by
     * syscall_space_control() before it calls write_utcb(), so no
     * kernel write through an unvalidated pointer can happen in
     * between (the thread stays TS_INACTIVE until then and TS_INACTIVE
     * threads are never IPC partners). */
    if (utcb_location == NULL ||
        ((unsigned)utcb_location & (L4_UTCB_ALIGN - 1)) != 0)
    {
        sp[THREAD_CTX_STACK_R0] = 0;
        caller->utcb->error = L4_error_utcb_area;
        return;
    }
    if (space_control_tcb &&
        !fpage_contains_object(space_control_tcb->as->utcb_page, utcb_location,
                               L4_UTCB_SIZE))
    {
        sp[THREAD_CTX_STACK_R0] = 0;
        caller->utcb->error = L4_error_utcb_area;
        return;
    }

    /* Thread-mode heap mutation (kernel-thread context): create_thread()
     * inserts into the thread list, which the SysTick ISR reads
     * (find_thread_by_global_id() in the kalarm event handlers), so the
     * insert must be atomic against preemption. The whole
     * create+initialize sequence is wrapped as one unit so that no
     * context ever observes a half-initialized thread. Wrapped like the
     * sites in kern/syscall/ipc.c set_thread_state_threadmode(); see the
     * concurrency note there and in kern/include/kern/irq.h. */
    const unsigned primask = save_and_disable_interrupts();
    struct tcb_t *tcb = create_thread(dest);
    if (tcb == NULL)
    {
        restore_interrupts(primask);
        sp[THREAD_CTX_STACK_R0] = 0;
        caller->utcb->error = L4_error_no_memory;
        return;
    }
    tcb->global_id = dest;
    tcb->local_id = (L4_thread_id)utcb_location;
    tcb->utcb = utcb_location;
    tcb->state = (L4_is_nil_thread(pager) || space_control_tcb == NULL)
                     ? TS_INACTIVE
                     : TS_ACTIVE;
    if (space_control_tcb)
    {
        tcb->as = space_control_tcb->as;
        ++tcb->as->ref_count;
        /* Link into the AS sibling list right after the space
         * specifier, preserving the historical list order (the IPC
         * partner walks in kern/syscall/ipc.c take the first viable
         * match, so order is observable -- see as_add_thread in
         * kern/memory.c). create_thread initialized the links. */
        tcb->next_sibling = space_control_tcb->next_sibling;
        tcb->prev_sibling = space_control_tcb;
        if (tcb->next_sibling)
            tcb->next_sibling->prev_sibling = tcb;
        space_control_tcb->next_sibling = tcb;
    }
    tcb->pager = pager;
    tcb->scheduler = scheduler;
    restore_interrupts(primask);

    sp[THREAD_CTX_STACK_R0] = 1;
}

void syscall_thread_control()
{
    unsigned *const sp = (unsigned *)caller->ctx.sp;
    const L4_thread_id dest = sp[THREAD_CTX_STACK_R0];
    const L4_thread_id space_specifier = sp[THREAD_CTX_STACK_R1];
    const L4_thread_id scheduler = sp[THREAD_CTX_STACK_R2];
    const L4_thread_id pager = sp[THREAD_CTX_STACK_R3];
    void *utcb_location = (void *)caller->ctx.r[THREAD_CTX_R4];

    if (!L4_is_nil_thread(dest) && L4_thread_no(dest) < L4_USER_THREAD_START)
    {
        ((unsigned *)caller->ctx.sp)[THREAD_CTX_STACK_R0] = 0;
        caller->utcb->error = L4_error_no_privilege;
        return;
    }

    struct tcb_t *const dest_tcb = find_thread_by_global_id(dest);
    if (dest_tcb)
    {
        if (L4_same_threads(space_specifier, L4_NILTHREAD))
        {
            // dest exists, space_specifier == nilthread => Delete dest
            syscall_thread_control_delete(sp, dest_tcb);
        }
        else
        {
            // dest exists, space_specifier != nilthread => Modify dest
            syscall_thread_control_modify(sp, dest_tcb, dest, space_specifier,
                                          scheduler, pager, utcb_location);
            unblock_caller();
        }
    }
    else
    {
        if (L4_same_threads(space_specifier, L4_NILTHREAD))
        {
            sp[THREAD_CTX_STACK_R0] = 0;
            caller->utcb->error = L4_error_invalid_space;
            unblock_caller();
        }
        else
        {
            syscall_thread_control_create(sp, dest, space_specifier, scheduler,
                                          pager, utcb_location);
            unblock_caller();
        }
    }
}
