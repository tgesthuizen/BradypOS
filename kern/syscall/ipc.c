#include <kern/debug.h>
#include <kern/interrupts.h>
#include <kern/irq.h>
#include <kern/kalarm.h>
#include <kern/memory.h>
#include <kern/platform.h>
#include <kern/syscall.h>
#include <kern/thread.h>
#include <l4/errors.h>
#include <l4/ipc.h>
#include <l4/thread.h>
#include <l4/utcb.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/* Does the acceptor receive window cover the fpage [base, 2^size_log2)
 * (L4 X.2 §5.7)? Windows with s >= 22 are >= 2^31 bytes and treated as
 * covering the whole address space (the only use is
 * L4_complete_address_space). */
static bool window_covers_fpage(L4_fpage_t window, unsigned base,
                                unsigned size_log2)
{
    if (L4_is_nil_fpage(window))
        return false;
    if (window.s >= 22)
        return true;
    const unsigned wbase = L4_address(window);
    const unsigned long long wend =
        (unsigned long long)wbase + (1u << (window.s + 9));
    const unsigned long long fend =
        (unsigned long long)base + (1u << size_log2);
    return wbase <= base && fend <= wend;
}

/* Validate and apply the address-space side effects of one map/grant
 * item delivered from `from` to `to` (L4 X.2 §5.2/§5.3). `recv_as` and
 * `snd_as` are the address spaces whose mapping lists the item is
 * applied to: copy_payload passes the REAL address spaces in its
 * delivery phase and scratch copies in its validation phase (see
 * below). The as_map/as_rights_on/as_revoke wrappers treat NULL and
 * privileged address spaces exactly like the guards of the former
 * apply_map_item did (full rights for NULL/privileged senders, no
 * revocation there, untracked mappings for NULL/privileged receivers),
 * so passing from->as/to->as directly preserves the old semantics.
 *
 * Returns an IPC error code when the item hits a hard error (malformed
 * fpage or MPU region budget exhausted); spec'd no-ops (same-AS map,
 * privileged/NULL receiver, item outside the acceptor window, zero
 * effective rights -- L4 X.2 §5.7) return L4_ipc_error_none without
 * side effects.
 *
 * copy_payload runs this function twice over the same item sequence:
 * phase 1 against scratch copies of the address spaces (validation dry
 * run -- a hard error aborts the send before anything real was
 * touched) and phase 2 against the real address spaces (delivery).
 * Both phases execute this same function over the same initial state,
 * so phase 2 cannot hit a hard error that phase 1 did not predict. */
static enum L4_ipc_error_code
map_item_effect(struct tcb_t *from, struct tcb_t *to, L4_acceptor_t to_acceptor,
                const unsigned words[2], bool is_grant, struct as_t *recv_as,
                struct as_t *snd_as)
{
    struct L4_map_item item;
    memcpy(&item, words, sizeof item);
    const L4_fpage_t snd_fpage = L4_map_item_snd_fpage(&item);
    const unsigned base = L4_address(snd_fpage);
    const unsigned size_log2 = L4_size_log2(snd_fpage);
    const unsigned snd_rights = L4_rights(snd_fpage) & 0x7u;
    const unsigned snd_base = L4_map_item_snd_base(&item);

    if (size_log2 < 9 || size_log2 > 31)
        return L4_ipc_error_message_overflow; /* malformed fpage */

    /* A map operation is a no-op within the same address space
     * (L4 X.2 §5.2). */
    if (from->as == to->as)
        return L4_ipc_error_none;
    /* Privileged receivers keep full hardware access via the MPU
     * background region; their mappings are not tracked. */
    if (as_is_privileged(to->as))
        return L4_ipc_error_none;

    /* Reject fpages that cannot form a valid MPU region (naturally
     * aligned, not wrapping the address space) before any side effect
     * -- as_map re-checks this, but the grant revocation below must
     * never run for a fpage that cannot be mapped. */
    if ((base & ((1u << size_log2) - 1)) != 0 ||
        base + (1u << size_log2) < base)
        return L4_ipc_error_message_overflow;

    /* The receiver's acceptor window must cover the snd fpage,
     * otherwise the mapping is not accepted (L4 X.2 §5.7). A pager's
     * reply to a pagefault is the exception: the kernel accepts into
     * the complete address space on behalf of the faulting thread
     * (L4 X.2 §7.3), so the faulter's own acceptor does not apply. */
    const L4_fpage_t recv_window =
        to->fault_ipc ? L4_complete_address_space : L4_recv_window(to_acceptor);
    if (!window_covers_fpage(recv_window, base, size_log2))
        return L4_ipc_error_none;

    /* Effective rights: snd rights AND the mapper's own rights on the
     * fpage (L4 X.2 §4.1, §5.2). as_rights_on() returns full rights for
     * NULL/privileged senders, which leaves `effective` unchanged --
     * the same outcome as the old explicit guard. */
    unsigned effective = snd_rights;
    effective &= as_rights_on(snd_as, base, size_log2);
    if (effective == 0)
        return L4_ipc_error_none;

    /* Map into the receiver first: if the mapping cannot be applied
     * (region budget exhausted), the IPC fails cleanly and the granter
     * keeps its mapping. Only a successfully delivered grant revokes
     * the granter's rights (L4 X.2 §5.3). as_revoke() is a no-op for
     * NULL/privileged granters, which keep their hardware access -- it
     * cannot be revoked by region programming. The new entry records
     * its provenance (mapper AS + send base) for spec-conformant
     * recursive unmap (L4 X.2 §4.2). The mapper is always the real
     * sender AS (from->as), never the phase-1 scratch copy, so the
     * dry run and delivery make identical mapping-list decisions;
     * recv_as is the scratch copy during phase-1 validation and the
     * receiver's real AS during phase-2 delivery. */
    if (as_map(recv_as, base, size_log2, effective, from->as, snd_base) != 0)
        /* Malformed fpage or MPU region budget exhausted: fail the IPC
         * cleanly instead of letting the receiver run unprotected. */
        return L4_ipc_error_message_overflow;
    if (is_grant)
        as_revoke(snd_as, base, size_log2, L4_fully_accessible);
    return L4_ipc_error_none;
}

/* Scratch address spaces for the copy_payload phase-1 validation dry
 * run (issue #51: a multi-item IPC must be atomic on hard errors).
 *
 * Static instead of on the stack so the kernel thread's stack (1024
 * bytes, KERN_STACK_SIZE in kern/include/kern/systhread.h) keeps its
 * headroom for the syscall path itself; two struct as_t copies
 * (~240 bytes) would otherwise come out of that budget on every IPC.
 * This is safe because copy_payload
 * never executes concurrently with itself: it is reached only from
 * softirq handlers (softirq_svc -> syscall_ipc -> ipc_send/ipc_recv and
 * softirq_pagefault), which softirq_execute() invokes strictly
 * sequentially on the kernel thread -- a handler never runs while
 * another handler is on the stack. The ISRs that can preempt the kernel
 * thread (__isr_svcall, isr_hardfault, __isr_systick) run on the main
 * stack and never call copy_payload or mutate address-space mapping
 * lists (they only set softirq pending bits, kalarm events and thread
 * states), and all syscall handling is serialized on the kernel thread,
 * so the real address spaces cannot change between a payload's phase 1
 * and its phase 2 either. */
static struct as_t payload_dryrun_recv_as;
static struct as_t payload_dryrun_snd_as;

/* Parse the compound-string chain that starts at mr[from_mr_offset]
 * (L4 X.2 §5.5 p.59-60): a logical string gathered from multiple
 * substrings, each described by a descriptor/pointer word pair. The
 * first descriptor has the continuation bit (bit 9) set; the chain
 * ends at the first descriptor with the bit clear. Every descriptor
 * must itself be a string item (type field 0hhC, spec p.51 -- bit 3
 * clear) and every pair must lie inside the declared typed section
 * mr[u+1..u+t] (typed_end is the end-exclusive bound u+t+1). Returns
 * the gathered total length via *total_length and the chain's word
 * count via *chain_words; malformed chains (overrunning the declared
 * section, non-string descriptor, gathered length exceeding the
 * 22-bit length field of the delivered simple string item) yield
 * L4_ipc_error_message_overflow. Both copy_payload phases call this
 * helper, so validation and delivery always agree on the chain
 * layout. */
static enum L4_ipc_error_code compound_chain_info(const struct tcb_t *from,
                                                  unsigned from_mr_offset,
                                                  unsigned typed_end,
                                                  unsigned *total_length,
                                                  unsigned *chain_words)
{
    unsigned off = from_mr_offset;
    unsigned total = 0;
    for (;;)
    {
        if (off + 1 >= typed_end)
            return L4_ipc_error_message_overflow;
        const unsigned word0 = from->utcb->mr[off];
        if ((word0 & 0x8u) != 0)
            return L4_ipc_error_message_overflow;
        total += word0 >> 10; /* substring_length, bits 31:10 */
        if (total > 0x3FFFFFu)
            return L4_ipc_error_message_overflow;
        off += 2;
        if ((word0 & (1u << 9)) == 0) /* cont clear: last substring */
            break;
    }
    *total_length = total;
    *chain_words = off - from_mr_offset;
    return L4_ipc_error_none;
}

static enum L4_ipc_error_code copy_payload(struct tcb_t *from, struct tcb_t *to)
{
    L4_msg_tag_t msg_tag = {.raw = from->utcb->mr[0]};
    const unsigned payload_size = msg_tag.u + msg_tag.t;
    /* MR0 holds the tag, so the payload (u untyped + t typed words)
     * must fit into mr[1..L4_MR_COUNT-1]; mr[L4_MR_COUNT] would alias
     * br[0] in struct L4_utcb. Typed items are two words each, so t
     * must be even -- an odd t would make the item loop read past the
     * declared typed section (and past the MR file at the boundary).
     * (Bound fixed from the pre-existing `> L4_MR_COUNT`, which
     * allowed u+t == 16 and wrote mr[16] == br[0]; itest_payctl
     * .mr_file_boundary_16 demonstrates the old out-of-bounds write.) */
    if (payload_size > L4_MR_COUNT - 1 || (msg_tag.t & 1u) != 0)
    {
        return L4_ipc_error_message_overflow;
    }
    L4_acceptor_t to_acceptor = {.raw = to->utcb->br[0]};
    /* Locals shared by the two item walks below (declared once to keep
     * the kernel-stack frame small). */
    struct L4_simple_string_item item;
    struct L4_simple_string_item to_item;
    unsigned words[2];
    unsigned from_mr_offset;
    unsigned to_br_offset;
    unsigned to_mr_offset;
    enum L4_ipc_error_code err;

    /* Phase 1: validate every typed item for hard errors, running the
     * map/grant decisions against scratch copies of the address spaces
     * so that the real mapping lists, the receiver's UTCB and its
     * string buffers stay untouched. A hard error anywhere in the
     * typed section aborts the send here, before any side effect
     * (receiver MRs, string buffer bytes, address-space mappings,
     * grant revocations) has occurred -- a failed send is atomic
     * (issue #51). The walk mirrors the phase-2 delivery loop item for
     * item (same order, same checks), so the first hard error found
     * here is exactly the one delivery would hit; spec'd no-ops are
     * not errors and validate clean (L4 X.2 §5.7). */
    if (to->as != NULL)
        payload_dryrun_recv_as = *to->as;
    if (from->as != NULL)
        payload_dryrun_snd_as = *from->as;
    struct as_t *const dry_recv_as =
        to->as != NULL ? &payload_dryrun_recv_as : NULL;
    struct as_t *const dry_snd_as =
        from->as != NULL ? &payload_dryrun_snd_as : NULL;
    to_br_offset = 1;
    from_mr_offset = msg_tag.u + 1;
    while (from_mr_offset < msg_tag.u + msg_tag.t + (unsigned)1)
    {
        const unsigned word0 = from->utcb->mr[from_mr_offset];
        /* Type field: bits 3:1 of the descriptor word (spec p.51:
         * 0hhC StringItem / 100C MapItem / 101C GrantItem / 110C
         * CtrlXferItem / 111C Reserved). */
        const unsigned type = (word0 >> 1) & 0x7u;
        /* MR words this item occupies; compound strings occupy a
         * variable number of descriptor/pointer pairs. */
        unsigned item_words = 2;
        if (type < 4u)
        {
            /* String item for EVERY cacheability hint hh (spec p.51:
             * the type field 0hhC is a StringItem for all four hh
             * values; §5.5 p.59: hh only parameterizes a cache
             * strategy and may be ignored on this target -- it must
             * not change the item's type or cause rejection). */
            memcpy(&item, &from->utcb->mr[from_mr_offset], sizeof item);
            if (to_acceptor.s == 0)
                return L4_ipc_error_message_overflow;
            unsigned total_length = item.length;
            if (item.compound != 0)
            {
                /* Compound string (spec §5.5 p.59-60): a chain of
                 * substring descriptor/pointer pairs that is gathered
                 * into ONE logical string. */
                err = compound_chain_info(from, from_mr_offset,
                                          msg_tag.u + msg_tag.t + 1,
                                          &total_length, &item_words);
                if (err != L4_ipc_error_none)
                    return err;
            }
            /* The receiver's buffer string item from the BR file. The
             * BR file is bounded (L4_BR_COUNT words, br[0] is the
             * acceptor): more string items than the receiver has
             * buffer descriptors for is a message overflow (spec p.68
             * e=4, "not enough buffer string items are present"). */
            if (to_br_offset + 2 > L4_BR_COUNT)
                return L4_ipc_error_message_overflow;
            memcpy(&to_item, &to->utcb->br[to_br_offset], sizeof to_item);
            if (to_item.compound != 0)
                /* Scatter buffers (compound receiver string items) are
                 * not implemented; fail cleanly instead of panicking
                 * (SPEC-SILENT, owner decision). */
                return L4_ipc_error_message_overflow;
            if (to_item.length < total_length)
                return L4_ipc_error_message_overflow;
            to_br_offset += 2;
        }
        else if (type == L4_data_type_map_item ||
                 type == L4_data_type_grant_item)
        {
            memcpy(words, &from->utcb->mr[from_mr_offset],
                   sizeof(unsigned) * 2);
            err = map_item_effect(from, to, to_acceptor, words,
                                  type == L4_data_type_grant_item, dry_recv_as,
                                  dry_snd_as);
            if (err != L4_ipc_error_none)
                return err;
        }
        else if (type == L4_data_type_ctrl_xfer_item)
        {
            /* CtrlXferItem (spec §5.4 p.58) is accepted iff the
             * acceptor c bit is set (spec p.66). */
            if (to_acceptor.c == 0)
                /* Not accepted: fail the IPC with a defined error
                 * code. The exact code is SPEC-SILENT; message
                 * overflow is this kernel's generic undeliverable-
                 * message code (cf. string items with s=0, spec p.68
                 * e=4). */
                return L4_ipc_error_message_overflow;
            /* Register selection mask (descriptor bits 31:12). This
             * spec revision defines NO ARM register ids (the ARM
             * appendix was removed), so a non-zero mask can neither
             * be honored nor even counted (the item's word count is
             * architecture-specific, spec §5.4 p.58) -- reject
             * cleanly instead of mis-parsing the typed section. */
            if ((word0 >> 12) != 0)
                return L4_ipc_error_message_overflow;
            /* mask=0: descriptor + psr word, no register words. */
        }
        else
        {
            /* Type field 0b111: Reserved (spec p.51 assigns no
             * semantics). Reject the message with a defined error
             * code; the exact code is SPEC-SILENT (owner decision). */
            return L4_ipc_error_message_overflow;
        }
        from_mr_offset += item_words;
    }

    /* Phase 2: deliver. Phase 1 ran the same decisions over the same
     * initial state, so the applications below cannot hit a hard error;
     * the error checks are kept as defense in depth. */
    memcpy(to->utcb->mr + 1, from->utcb->mr + 1, sizeof(unsigned) * msg_tag.u);
    to_br_offset = 1;
    to_mr_offset = msg_tag.u + 1;
    from_mr_offset = msg_tag.u + 1;
    while (from_mr_offset < msg_tag.u + msg_tag.t + (unsigned)1)
    {
        const unsigned word0 = from->utcb->mr[from_mr_offset];
        const unsigned type = (word0 >> 1) & 0x7u;
        unsigned item_words = 2;
        if (type < 4u)
        {
            /* String item (any hh, see phase 1). A simple string is a
             * one-pair chain; a compound string gathers its substring
             * pairs into ONE logical string in the receiver's buffer
             * (spec §5.5 p.59-60) and is delivered as ONE simple
             * string item describing the gathered string. */
            memcpy(&item, &from->utcb->mr[from_mr_offset], sizeof item);
            if (to_acceptor.s == 0)
                return L4_ipc_error_message_overflow;
            unsigned total_length = item.length;
            if (item.compound != 0)
            {
                err = compound_chain_info(from, from_mr_offset,
                                          msg_tag.u + msg_tag.t + 1,
                                          &total_length, &item_words);
                if (err != L4_ipc_error_none)
                    return err;
            }
            if (to_br_offset + 2 > L4_BR_COUNT)
                return L4_ipc_error_message_overflow;
            memcpy(&to_item, &to->utcb->br[to_br_offset], sizeof to_item);
            if (to_item.compound != 0)
                return L4_ipc_error_message_overflow;
            if (to_item.length < total_length)
                return L4_ipc_error_message_overflow;
            /* Gather the substring chain into the receiver's buffer
             * (phase 1 validated the chain bounds, so this walk
             * terminates inside the declared typed section). */
            unsigned rcv_ptr = to_item.ptr;
            unsigned off = from_mr_offset;
            for (;;)
            {
                const unsigned sub_word0 = from->utcb->mr[off];
                const unsigned sub_length = sub_word0 >> 10;
                memcpy((void *)rcv_ptr, (void *)from->utcb->mr[off + 1],
                       sub_length);
                rcv_ptr += sub_length;
                off += 2;
                if ((sub_word0 & (1u << 9)) == 0)
                    break;
            }
            /* Deliver one simple string item for the gathered logical
             * string, with the receiver-side C bit regenerated per
             * spec p.51 (C=1 when more items follow, C=0 on the last
             * item) -- the sender's C bits are ignored. */
            const bool is_last_item =
                (from_mr_offset + item_words >= msg_tag.u + msg_tag.t + 1);
            struct L4_simple_string_item res_item = item;
            res_item.c = is_last_item ? 0u : 1u;
            res_item.compound = 0;
            res_item.length = total_length;
            res_item.ptr = to_item.ptr;
            memcpy(&to->utcb->mr[to_mr_offset], &res_item, sizeof res_item);
            to_br_offset += 2;
        }
        else if (type == L4_data_type_map_item ||
                 type == L4_data_type_grant_item)
        {
            /* Map and grant items are delivered as two MR words. On
             * delivery the kernel regenerates the receiver-side C bit
             * per L4 X.2 p.51 (C=1 means "more items follow", C=0 on
             * the last item) and applies the address-space side
             * effects of the mapping/grant (L4 X.2 §5.2/§5.3) to the
             * receiver's address space. */
            const bool is_last_item =
                (from_mr_offset + 2 >= msg_tag.u + msg_tag.t + 1);
            memcpy(words, &from->utcb->mr[from_mr_offset],
                   sizeof(unsigned) * 2);
            if (is_last_item)
                words[0] &= ~1u; /* clear C bit on last item */
            else
                words[0] |= 1u; /* set C bit when more items follow */
            memcpy(&to->utcb->mr[to_mr_offset], words, sizeof(unsigned) * 2);
            err = map_item_effect(from, to, to_acceptor, words,
                                  type == L4_data_type_grant_item, to->as,
                                  from->as);
            if (err != L4_ipc_error_none)
                return err;
        }
        else if (type == L4_data_type_ctrl_xfer_item)
        {
            if (to_acceptor.c == 0)
                return L4_ipc_error_message_overflow;
            if ((word0 >> 12) != 0)
                return L4_ipc_error_message_overflow;
            /* Accepted (c=1) with mask=0: this spec revision defines
             * no ARM register ids, so there is no register side
             * effect to apply (SPEC-SILENT, owner decision); the item
             * is delivered verbatim like any other typed item, with
             * its C bit regenerated per spec p.51. */
            const bool is_last_item =
                (from_mr_offset + 2 >= msg_tag.u + msg_tag.t + 1);
            memcpy(words, &from->utcb->mr[from_mr_offset],
                   sizeof(unsigned) * 2);
            if (is_last_item)
                words[0] &= ~1u;
            else
                words[0] |= 1u;
            memcpy(&to->utcb->mr[to_mr_offset], words, sizeof(unsigned) * 2);
        }
        else
        {
            /* Reserved type field 0b111 (see phase 1). */
            return L4_ipc_error_message_overflow;
        }
        from_mr_offset += item_words;
        /* Every item is delivered as exactly two MR words (a compound
         * string chain contracts to one simple string item), so the
         * receiver-side typed word count never exceeds the sender's. */
        to_mr_offset += 2;
    }
    to->utcb->sender = from->global_id;
    to->utcb->mr[0] = (L4_msg_tag_t){.u = msg_tag.u,
                                     .t = to_mr_offset - (msg_tag.u + 1),
                                     .flags = 0,
                                     .label = msg_tag.label}
                          .raw;
    /* Report the sender id in the receiver's stacked r0 -- but only
     * when the receiver actually has a valid saved frame holding IPC
     * argument registers. Two cases must be skipped:
     * - a pagefault-parked thread (fault_ipc): its saved registers
     *   hold the fault context, not IPC arguments, and the pager's
     *   reply must resume it with its fault-time registers intact
     *   (L4 X.2 §7.3 transparency);
     * - a thread in TS_INACTIVE or TS_ACTIVE: it has never run, so
     *   ctx.sp is uninitialized -- on a recycled TCB slot it still
     *   holds the previous tenant's stack pointer, and writing
     *   through it corrupts arbitrary memory. This path is reached
     *   with a TS_ACTIVE receiver on every spawn: root's map-item
     *   message (usr/root/exec.c) precedes the pager start message
     *   and fails the start-tag check below, falling through to
     *   copy_payload(). The payload delivery above still happens;
     *   only the frame write is skipped, because a never-started
     *   thread has no frame to update. */
    if (!to->fault_ipc && to->state != TS_INACTIVE && to->state != TS_ACTIVE)
    {
        unsigned *const to_sp = (unsigned *)to->ctx.sp;
        to_sp[THREAD_CTX_STACK_R0] =
            (to->as == from->as) ? from->local_id : from->global_id;
    }
    return L4_ipc_error_none;
}

enum ipc_partner_search_result
{
    ipc_partner_nonexistent,
    ipc_partner_notready,
    ipc_partner_found,
    ipc_partner_pager_msg,
};

static bool is_viable_ipc_partner(struct tcb_t *target,
                                  struct tcb_t *ipc_partner)
{
    if (ipc_partner->ipc_from == L4_ANYTHREAD)
        return true;
    if (ipc_partner->ipc_from == L4_ANYLOCALTHREAD &&
        ipc_partner->as == target->as)
        return true;
    return ipc_partner->ipc_from == target->global_id ||
           ipc_partner->ipc_from == target->local_id;
}

static enum ipc_partner_search_result
find_ipc_partner_any(struct tcb_t *target, bool sending, struct tcb_t **tcb_out)
{
    const unsigned thread_count = get_thread_count();
    const enum thread_state_t target_state =
        sending ? TS_RECV_BLOCKED : TS_SEND_BLOCKED;
    for (unsigned i = 0; i < thread_count; ++i)
    {
        struct tcb_t *const current_tcb = get_thread_by_index(i);
        if (current_tcb->state == target_state &&
            is_viable_ipc_partner(target, current_tcb))
        {
            *tcb_out = current_tcb;
            return ipc_partner_found;
        }
    }
    return ipc_partner_notready;
}

static enum ipc_partner_search_result
find_ipc_partner_anylocal(struct tcb_t *target, bool sending,
                          struct tcb_t **tcb_out)
{
    const enum thread_state_t target_state =
        sending ? TS_RECV_BLOCKED : TS_SEND_BLOCKED;
    for (struct tcb_t *current_tcb = target->as->first_thread; current_tcb;
         current_tcb = current_tcb->next_sibling)
    {
        if (current_tcb->state == target_state &&
            is_viable_ipc_partner(target, current_tcb))
        {
            *tcb_out = current_tcb;
            return ipc_partner_found;
        }
    }
    return ipc_partner_notready;
}

static enum ipc_partner_search_result
find_ipc_partner_local(struct tcb_t *target, L4_thread_id who, bool sending,
                       struct tcb_t **tcb_out)
{
    struct tcb_t *const first_local_thread = target->as->first_thread;
    const enum thread_state_t target_state =
        sending ? TS_RECV_BLOCKED : TS_SEND_BLOCKED;
    for (struct tcb_t *local_thread = first_local_thread; local_thread;
         local_thread = local_thread->next_sibling)
    {
        /* A local thread ID is the thread's UTCB address (spec p.14:
         * low 6 bits 0; thread_control.c sets local_id = utcb_location),
         * so the match must be exact address equality. The former
         * L4_same_threads() compare (thread number, id >> 14) collided
         * for every UTCB address within one 16 KiB block -- all threads
         * of an address space typically share it -- and could deliver a
         * message to the wrong sibling. */
        if (local_thread->local_id != who)
            continue;
        /* The thread exists: mirror the global-id path in
         * find_ipc_partner() -- notready (with the tcb) when it is not
         * in the required state or not a viable partner; only an ID
         * matching no thread in the address space is nonexistent. */
        if (local_thread->state == target_state &&
            is_viable_ipc_partner(target, local_thread))
        {
            *tcb_out = local_thread;
            return ipc_partner_found;
        }
        *tcb_out = local_thread;
        return ipc_partner_notready;
    }
    return ipc_partner_nonexistent;
}

static enum ipc_partner_search_result find_ipc_partner(struct tcb_t *target,
                                                       L4_thread_id who,
                                                       bool sending,
                                                       struct tcb_t **tcb_out)
{
    if (who == L4_ANYTHREAD)
    {
        return find_ipc_partner_any(target, sending, tcb_out);
    }
    if (who == L4_ANYLOCALTHREAD)
    {
        return find_ipc_partner_anylocal(target, sending, tcb_out);
    }
    if (L4_is_local_id(who))
    {
        return find_ipc_partner_local(target, who, sending, tcb_out);
    }
    struct tcb_t *tcb = find_thread_by_global_id(who);
    const enum thread_state_t target_state =
        sending ? TS_RECV_BLOCKED : TS_SEND_BLOCKED;
    if (tcb == NULL)
        return ipc_partner_nonexistent;
    if (tcb->state == target_state && is_viable_ipc_partner(target, tcb))
    {
        *tcb_out = tcb;
        return ipc_partner_found;
    }
    /* L4 X.2 p.23: "The activated thread expects a start message
     * (MsgTag and two untyped words) from its pager." Only the pager
     * itself may send the start message -- not just any thread sharing
     * the pager's address space. The sender's global ID must match the
     * target's pager field exactly (the pager TCR stores a full global
     * ID, version bits included). */
    if (sending && tcb->state == TS_ACTIVE && target->global_id == tcb->pager)
    {
        *tcb_out = tcb;
        return ipc_partner_pager_msg;
    }
    /* The thread exists but is not in the required state (or not a
     * viable partner): report notready WITH the tcb in *tcb_out.
     * Leaving *tcb_out NULL here made ipc_send()'s notready log
     * dereference NULL (to_tcb->global_id) whenever the requested
     * partner existed but was not ready. The any/anylocal searches
     * keep *tcb_out NULL on notready -- no specific thread exists
     * there -- so callers must still tolerate NULL. */
    *tcb_out = tcb;
    return ipc_partner_notready;
}

static bool set_thread_timeout(struct tcb_t *thread, L4_time_t timeout,
                               enum thread_state_t target_state)
{
    (void)thread;
    /* L4_never (raw 0) waits forever without registering an event. Any
     * other zero-mantissa encoding is a zero duration and must poll: the
     * phase either completes immediately or fails right away.
     * L4_is_time_equal() cannot distinguish the two encodings -- both
     * adjust to value 0 -- so compare the raw encoding instead. */
    if (timeout.raw == L4_never.raw)
    {
        return true;
    }
    if (timeout.point)
    {
        /* Absolute timeouts (timepoints) are not supported. Do NOT
         * panic here: the encoding comes straight from a userspace
         * register, so a panic would let any program reset the
         * machine. Fail the phase cleanly instead by returning false,
         * which every caller reports as an immediate timeout error in
         * the respective phase (p bit set per phase). That error word
         * is the consistent choice: the L4_ipc_error_t err field is
         * only 3 bits wide and all eight codes are already assigned
         * (include/l4/ipc.h), so no dedicated "invalid timeout" code
         * exists; "the phase cannot complete" maps to the same
         * timeout error an expired finite timeout raises. */
        return false;
    }
    if (timeout.m == 0)
    {
        return false;
    }

    const unsigned primask = save_and_disable_interrupts();
    /* A previous IPC phase may still have a timeout event registered that
     * has not fired yet; remove it before re-registering the event. */
    remove_kalarm_event(&thread->kevent);
    thread->kevent.data = thread->global_id;
    thread->kevent.type = KALARM_TIMEOUT;
    thread->kevent.when = get_current_time() + (timeout.m << timeout.e) / 10;
    register_kalarm_event(&thread->kevent);
    set_thread_state(thread, target_state);
    restore_interrupts(primask);

    return true;
}

/* Start a TS_ACTIVE thread on its pager's start message (tag u=2, t=0,
 * label=0, mr[1]=entry point, mr[2]=stack pointer). The exception frame
 * is placed at [mr[2] - 32, mr[2]) and the ABI's two protocol words live
 * at [mr[2], mr[2] + 8) (popped as {utcb, got} by the entry point).
 *
 * Returns 0 on success, -1 when any of those writes would overlap the
 * target's UTCB: starting the thread would then corrupt UTCB fields
 * (e.g. global_id, which L4_my_global_id() reads) instead of failing
 * cleanly. Without an MMU the kernel cannot prevent the pager from
 * writing anywhere, but it can refuse to place its own frame there. */
static int pager_start_thread(struct tcb_t *pager, struct tcb_t *target)
{
    const unsigned mr2 = pager->utcb->mr[2];
    const unsigned write_lo =
        mr2 - THREAD_CTX_STACK_WORD_COUNT * sizeof(unsigned);
    const unsigned write_hi = mr2 + 2 * sizeof(unsigned);
    if (target->utcb != NULL)
    {
        const unsigned utcb_lo = (unsigned)target->utcb;
        const unsigned utcb_hi = utcb_lo + L4_UTCB_SIZE;
        if (write_lo < utcb_hi && write_hi > utcb_lo)
        {
            dbg_log(DBG_IPC,
                    "Refusing pager start of thread %#08x: start frame "
                    "[%#08x, %#08x) overlaps its UTCB [%#08x, %#08x)\n",
                    target->global_id, write_lo, write_hi, utcb_lo, utcb_hi);
            return -1;
        }
    }
    // Thread start message
    target->ctx.sp = mr2 - THREAD_CTX_STACK_WORD_COUNT * sizeof(unsigned);
    target->ctx.ret = EXCEPTION_RETURN_TO_THREAD_ON_PROCESS_STACK;
    unsigned *const sp = (unsigned *)target->ctx.sp;
    sp[THREAD_CTX_STACK_PC] = pager->utcb->mr[1];
    sp[THREAD_CTX_STACK_PSR] = (1 << 24); // Thumb bit set
    const unsigned primask = save_and_disable_interrupts();
    set_thread_state(target, TS_RUNNABLE);
    restore_interrupts(primask);
    return 0;
}

static inline void set_ipc_error(struct tcb_t *target)
{
    L4_msg_tag_t tag;
    memcpy(&tag, &target->utcb->mr[0], sizeof tag);
    tag.flags |= 1 << L4_msg_tag_flag_error_indicator;
    memcpy(&target->utcb->mr[0], &tag, sizeof tag);
}

enum ipc_phase_result
{
    ipc_phase_done,
    ipc_phase_error,
    ipc_phase_wait,
};

static enum ipc_phase_result ipc_send(struct tcb_t *target, L4_thread_id to,
                                      L4_time_t timeout)
{
    if (L4_is_nil_thread(to))
    {
        dbg_log(DBG_IPC, "Skipping IPC send phase for thread %#08x\n",
                target->global_id);
        return ipc_phase_done;
    }
    struct tcb_t *to_tcb = NULL;
    switch (find_ipc_partner(target, to, true, &to_tcb))
    {
    case ipc_partner_found:
    {
        dbg_log(DBG_IPC, "Initiating IPC between thread %#08x and %#08x\n",
                target->global_id, to_tcb->global_id);
        const enum L4_ipc_error_code ret = copy_payload(target, to_tcb);
        enum ipc_phase_result res = ipc_phase_done;
        if (ret != L4_ipc_error_none)
        {
            target->utcb->error =
                (L4_ipc_error_t){.p = 0, .err = ret, .offset = 0}.raw;
            to_tcb->utcb->error =
                (L4_ipc_error_t){.p = 1, .err = ret, .offset = 0}.raw;
            set_ipc_error(target);
            set_ipc_error(to_tcb);
            res = ipc_phase_error;
        }
        const unsigned primask = save_and_disable_interrupts();
        set_thread_state(to_tcb, TS_RUNNABLE);
        /* A woken pagefault thread (L4 X.2 §7.3) resumes at its stacked
         * PC and re-executes the faulting instruction; the mapping from
         * the pager's reply has been applied by copy_payload. */
        to_tcb->fault_ipc = false;
        restore_interrupts(primask);
        return res;
    }
    break;
    case ipc_partner_pager_msg:
        dbg_log(DBG_IPC,
                "Pager thread %#08x sends start message to thread %#08x\n",
                target->global_id, to_tcb->global_id);
        { // Message from pager to active thread
            const L4_msg_tag_t tag = {.raw = target->utcb->mr[0]};
            if (tag.flags == 0 && tag.label == 0 && tag.t == 0 && tag.u == 2)
            {
                if (pager_start_thread(target, to_tcb) != 0)
                {
                    /* The start frame would overlap the target's UTCB;
                     * refuse the start and report an IPC error to the
                     * pager instead of corrupting the UTCB. */
                    target->utcb->error =
                        (L4_ipc_error_t){.p = 0,
                                         .err = L4_ipc_error_message_overflow,
                                         .offset = 0}
                            .raw;
                    set_ipc_error(target);
                    return ipc_phase_error;
                }
                return ipc_phase_done;
            }
            dbg_log(DBG_IPC, "Initiating IPC between thread %#08x and %#08x\n",
                    target->global_id, to_tcb->global_id);
            const enum L4_ipc_error_code ret = copy_payload(target, to_tcb);
            enum ipc_phase_result res = ipc_phase_done;
            if (ret != L4_ipc_error_none)
            {
                target->utcb->error =
                    (L4_ipc_error_t){.p = 0, .err = ret, .offset = 0}.raw;
                set_ipc_error(target);
                res = ipc_phase_error;
            }
            return res;
        }
        break;
    case ipc_partner_nonexistent:
        dbg_log(DBG_IPC,
                "Requested IPC partner for %#08x, %#08x, does not exist\n",
                target->global_id, to);
        {
            target->utcb->error =
                (L4_ipc_error_t){.p = 0,
                                 .err = L4_ipc_error_nonexistent_partner,
                                 .offset = 0}
                    .raw;
            return ipc_phase_error;
        }
        break;
    case ipc_partner_notready:
        /* to_tcb is NULL when no specific partner thread exists (the
         * any/anylocal searches); the global-id and local-id searches
         * set it whenever the requested thread exists (see
         * find_ipc_partner). Log the requested specifier as fallback so
         * this never dereferences NULL. */
        dbg_log(DBG_IPC,
                "Requested IPC send partner for %#08x, %#08x, is not ready, "
                "blocking\n",
                target->global_id,
                to_tcb != NULL ? to_tcb->global_id : (unsigned)to);
        if (set_thread_timeout(target, timeout, TS_SEND_BLOCKED))
        {
            target->ipc_from = to;
            return ipc_phase_wait;
        }
        else
        {
            /* Zero send timeout and no ready partner: the poll fails
             * immediately, reported as a timeout in the send phase (the
             * same error an expired finite send timeout would raise). */
            target->utcb->error = (L4_ipc_error_t){.p = 0,
                                                   .err = L4_ipc_error_timeout,
                                                   .offset = 0}
                                      .raw;
            return ipc_phase_error;
        }
        break;
    }
    panic("Invalid case encountered in %s\n", __FUNCTION__);
}

static enum ipc_phase_result
ipc_recv(struct tcb_t *target, L4_thread_id from_specifier, L4_time_t timeout)
{
    if (L4_is_nil_thread(from_specifier))
    {
        dbg_log(DBG_IPC, "Skipping receive phase for thread %#08x\n",
                target->global_id);
        return ipc_phase_done;
    }
    /* Interrupt receive: an IRQ pseudo thread id names the kernel as
     * the sender (include/l4/irq.h). A thread registered for the IRQ
     * either receives a latched IRQ message immediately or blocks until
     * the IRQ fires (the SIRQ_IRQ softirq delivers it); a thread that is
     * not registered gets the same nonexistent-partner error as for any
     * other nonexistent sender. */
    if (L4_is_irq_thread(from_specifier))
    {
        const unsigned irq = L4_irq_number_from_thread(from_specifier);
        if (!irq_registered_to(target, irq))
        {
            target->utcb->error =
                (L4_ipc_error_t){.p = 1,
                                 .err = L4_ipc_error_nonexistent_partner,
                                 .offset = 0}
                    .raw;
            return ipc_phase_error;
        }
        if (irq_is_latched(irq))
        {
            irq_deliver(target, irq);
            return ipc_phase_done;
        }
        if (set_thread_timeout(target, timeout, TS_RECV_BLOCKED))
        {
            target->ipc_from = from_specifier;
            return ipc_phase_wait;
        }
        target->utcb->error =
            (L4_ipc_error_t){.p = 1, .err = L4_ipc_error_timeout, .offset = 0}
                .raw;
        return ipc_phase_error;
    }
    struct tcb_t *from_tcb = NULL;
    switch (find_ipc_partner(target, from_specifier, false, &from_tcb))
    {
    case ipc_partner_found:
    {
        dbg_log(DBG_IPC, "Initiating IPC between %#08x and %#08x\n",
                target->global_id, from_tcb->global_id);
        const enum L4_ipc_error_code ret = copy_payload(from_tcb, target);
        if (ret != L4_ipc_error_none)
        {
            target->utcb->error =
                (L4_ipc_error_t){
                    .p = 1, .err = L4_ipc_error_message_overflow, .offset = 0}
                    .raw;
            from_tcb->utcb->error =
                (L4_ipc_error_t){
                    .p = 0, .err = L4_ipc_error_message_overflow, .offset = 0}
                    .raw;
            set_ipc_error(target);
            set_ipc_error(from_tcb);
            const unsigned primask = save_and_disable_interrupts();
            set_thread_state(from_tcb, TS_RUNNABLE);
            from_tcb->fault_ipc = false;
            restore_interrupts(primask);
            return ipc_phase_error;
        }
        /* The sender's send phase is complete; its own receive phase
         * still has to run. Mark it TS_IPC_COMPLETING -- invisible to
         * partner walks and to the scheduler -- and let syscall_ipc()
         * run the receive phase iteratively once this syscall's own
         * phases are done. Recursing into do_ipc() here would grow the
         * 512-byte kernel stack without bound on cyclic send/recv
         * graphs: the sender stays TS_SEND_BLOCKED during the recursive
         * call, so a deeper walk re-finds it (or another still-blocked
         * thread) and the recursion never unwinds. */
        const unsigned primask = save_and_disable_interrupts();
        /* The send phase completed before its timeout fired; drop the
         * timeout event so it cannot wake the thread spuriously. */
        remove_kalarm_event(&from_tcb->kevent);
        if (from_tcb->fault_ipc)
        {
            /* Kernel-generated pagefault IPC (L4 X.2 §7.3): the
             * faulting thread's "send" was the pagefault message. It
             * now waits for the pager's map/grant reply instead of
             * running a receive phase -- its saved registers hold the
             * fault context, not IPC arguments. The reply is matched
             * against the pager's id only. */
            from_tcb->ipc_from = target->global_id;
            set_thread_state(from_tcb, TS_RECV_BLOCKED);
        }
        else
        {
            set_thread_state(from_tcb, TS_IPC_COMPLETING);
        }
        restore_interrupts(primask);
        return ipc_phase_done;
    }
    break;
    case ipc_partner_nonexistent:
    {
        dbg_log(DBG_IPC,
                "IPC receiving partner for thread %#08x, %#08x, does not exist",
                target->global_id, from_specifier);
        target->utcb->error =
            (L4_ipc_error_t){
                .p = 1, .err = L4_ipc_error_nonexistent_partner, .offset = 0}
                .raw;
        return ipc_phase_error;
    }
    break;
    case ipc_partner_notready:
    {
        /* No IPC partner is ready: a latched IRQ registered to this
         * thread (kernel-as-sender delivery, include/l4/irq.h) completes
         * the receive phase before the thread blocks. Receives waiting
         * for one specific partner never match IRQs. */
        const int latched_irq = irq_find_latched(target, from_specifier);
        if (latched_irq >= 0)
        {
            irq_deliver(target, (unsigned)latched_irq);
            return ipc_phase_done;
        }
        dbg_log(
            DBG_IPC,
            "IPC receiving partner for thread %#08x is not ready, blocking\n",
            target->global_id);
        if (set_thread_timeout(target, timeout, TS_RECV_BLOCKED))
        {
            target->ipc_from = from_specifier;
            return ipc_phase_wait;
        }
        else
        {
            /* Zero receive timeout and no ready sender: the poll fails
             * immediately, reported as a timeout in the receive phase. */
            target->utcb->error = (L4_ipc_error_t){.p = 1,
                                                   .err = L4_ipc_error_timeout,
                                                   .offset = 0}
                                      .raw;
            return ipc_phase_error;
        }
    }
    break;
    case ipc_partner_pager_msg:
        panic("Encountered pager message in %s from thread %#08x to %#08x",
              __FUNCTION__, from_specifier, target->global_id);
        break;
    }

    panic("Invalid case encountered in %s\n", __FUNCTION__);
}

/* CONCURRENCY -- thread-mode heap mutations: the syscall handlers run
 * on the kernel thread in thread mode, where PendSV (priority 3,
 * pended every 10 ticks by the reschedule kalarm event) and SysTick /
 * the external IRQs (priority 2) can preempt at ANY instruction.
 * set_thread_state() read-modify-writes the scheduler heap and the
 * kalarm list; a preemption landing mid-RMW lets the preemptor's own
 * heap ops interleave with this half-finished one, corrupting both.
 * The preemptor's PRIMASK does NOT make the suspended context's op
 * atomic, so the window must be closed here, on the thread-mode side.
 * This helper wraps a thread-mode set_thread_state() call in the
 * nestable PRIMASK save/restore pair (plain cpsid i / cpsie i pairs
 * do not nest: an inner cpsie i would re-enable interrupts inside an
 * outer critical section). Every thread-mode heap mutation follows
 * this pattern; ISR-context mutations are wrapped the same way and
 * SVC-context ones are safe by priority (SVCall runs at priority 1
 * and cannot be preempted by any heap-mutating context). See the
 * concurrency note in kern/include/kern/irq.h. */
static void set_thread_state_threadmode(struct tcb_t *thread,
                                        enum thread_state_t state)
{
    const unsigned primask = save_and_disable_interrupts();
    set_thread_state(thread, state);
    restore_interrupts(primask);
}

/* Runs the receive phase of a thread whose send phase has already
 * completed -- either the original caller after a successful send, or
 * a send-blocked thread whose send phase a partner's receive completed
 * (marked TS_IPC_COMPLETING). Reads the IPC arguments from the
 * thread's saved exception frame, exactly like do_ipc() does. */
static void do_ipc_receive_phase(struct tcb_t *target)
{
    unsigned *const sp = (unsigned *)target->ctx.sp;
    const L4_thread_id from_specifier = (L4_thread_id)sp[THREAD_CTX_STACK_R1];
    const unsigned timeout = sp[THREAD_CTX_STACK_R2];

    switch (ipc_recv(target, from_specifier, L4_recv_timeout(timeout)))
    {
    case ipc_phase_done:
        set_thread_state_threadmode(target, TS_RUNNABLE);
        break;
    case ipc_phase_error:
        set_ipc_error(target);
        set_thread_state_threadmode(target, TS_RUNNABLE);
        return;
    case ipc_phase_wait:
        set_thread_state_threadmode(target, TS_RECV_BLOCKED);
        return;
    }
}

static void do_ipc(struct tcb_t *target)
{
    unsigned *const sp = (unsigned *)target->ctx.sp;
    const L4_thread_id to = (L4_thread_id)sp[THREAD_CTX_STACK_R0];
    const unsigned timeout = sp[THREAD_CTX_STACK_R2];

    const enum ipc_phase_result send_result =
        ipc_send(target, to, L4_send_timeout(timeout));
    switch (send_result)
    {
    case ipc_phase_done:
        break;
    case ipc_phase_error:
        set_ipc_error(target);
        set_thread_state_threadmode(target, TS_RUNNABLE);
        return;
    case ipc_phase_wait:
        set_thread_state_threadmode(target, TS_SEND_BLOCKED);
        return;
    }

    do_ipc_receive_phase(target);
}

void syscall_ipc()
{
    do_ipc(caller);

    /* Run the receive phases of the threads whose send phase completed
     * during this syscall (marked TS_IPC_COMPLETING by ipc_recv()),
     * iteratively: each completed receive phase may complete another
     * thread's send phase and mark it too, chaining further receive
     * phases. Recursing into do_ipc() per completed send instead would
     * grow the 512-byte kernel stack without bound on cyclic send/recv
     * graphs. The loop terminates because a marked thread is no longer
     * TS_SEND_BLOCKED and therefore invisible to partner walks -- each
     * thread is marked at most once per drain. Marked threads are
     * neither in the scheduler heap nor viable partners, so they can
     * neither run nor be matched while their receive phase is pending. */
    for (;;)
    {
        struct tcb_t *pending = NULL;
        const unsigned thread_count = get_thread_count();
        for (unsigned i = 0; i < thread_count; ++i)
        {
            struct tcb_t *const t = get_thread_by_index(i);
            if (t->state == TS_IPC_COMPLETING)
            {
                pending = t;
                break;
            }
        }
        if (pending == NULL)
            break;
        do_ipc_receive_phase(pending);
    }
}

void do_ipc_timeout(unsigned data)
{
    const L4_thread_id target = data;
    struct tcb_t *const target_tcb = find_thread_by_global_id(target);
    if (target_tcb == NULL)
    {
        dbg_log(
            DBG_IPC,
            "Ignoring timeout event for thread %#08x: Thread does not exist\n",
            target);
        return;
    }
    if (target_tcb->state != TS_RECV_BLOCKED &&
        target_tcb->state != TS_SEND_BLOCKED)
    {
        dbg_log(DBG_IPC,
                "Ingoring timeout event for thread %#08x: Thread is "
                "not in a blocked state\n",
                target);
        return;
    }

    const unsigned primask = save_and_disable_interrupts();
    L4_msg_tag_t tag = {.raw = target_tcb->utcb->mr[0]};
    tag.flags |= 1 << L4_ipc_flag_error_indicator;
    target_tcb->utcb->mr[0] = tag.raw;
    target_tcb->utcb->error =
        (L4_ipc_error_t){.err = L4_ipc_error_timeout,
                         .p = (target_tcb->state == TS_RECV_BLOCKED)}
            .raw;
    set_thread_state(target_tcb, TS_RUNNABLE);
    restore_interrupts(primask);
}

/* Pagefault softirq (L4 X.2 §7.3): a faulting thread was parked by the
 * HardFault handler as a blocked sender to its pager, with the
 * pagefault message already written into its UTCB. If the pager is
 * ALREADY blocked in receive, nothing would ever match the parked
 * sender (the pager's receive syscall was processed before the fault),
 * so complete the delivery here: copy the message into the pager's
 * UTCB, wake the pager, and park the faulting thread as a receiver
 * waiting for the pager's map/grant reply. If the pager is not blocked
 * right now, leave the thread parked -- the pager's next receive
 * syscall finds it through the regular partner walk. */
void softirq_pagefault()
{
    const unsigned thread_count = get_thread_count();
    for (unsigned i = 0; i < thread_count; ++i)
    {
        struct tcb_t *const faulting = get_thread_by_index(i);
        if (!faulting->fault_ipc || faulting->state != TS_SEND_BLOCKED)
            continue;
        struct tcb_t *const pager =
            find_thread_by_global_id(faulting->ipc_from);
        if (pager == NULL || pager->state != TS_RECV_BLOCKED)
            continue;
        /* May the pager receive from this thread? (Its ipc_from must
         * reference the faulting thread or ANYTHREAD.) */
        if (!is_viable_ipc_partner(faulting, pager))
            continue;
        if (copy_payload(faulting, pager) != L4_ipc_error_none)
            continue; /* leave parked; the pager's recv will retry */
        /* Kernel-thread (thread-mode) context: nestable PRIMASK
         * save/restore around the heap mutations, see the concurrency
         * note in kern/include/kern/irq.h. */
        const unsigned primask = save_and_disable_interrupts();
        remove_kalarm_event(&faulting->kevent);
        faulting->ipc_from = pager->global_id;
        set_thread_state(faulting, TS_RECV_BLOCKED);
        set_thread_state(pager, TS_RUNNABLE);
        restore_interrupts(primask);
        dbg_log(DBG_IPC,
                "Delivered pagefault IPC from thread %#08x to pager "
                "%#08x\n",
                faulting->global_id, pager->global_id);
    }
}
