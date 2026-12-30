#include <kern/memory.h>
#include <kern/syscall.h>
#include <kern/thread.h>
#include <l4/errors.h>
#include <l4/space.h>
#include <l4/utcb.h>

/* L4 X.2 §4.2 (p. 42) unmap syscall.
 *
 * The control word (R0) holds k (bits 0..5: highest MR holding an
 * fpage) and f (bit 6). MR 0..k hold the fpages to process; their rwx
 * bits select the rights to revoke (1 = revoke, 0 = leave unchanged).
 * f=1 additionally revokes in the caller's own address space; f=0
 * leaves the current AS unchanged and revokes recursively only in
 * address spaces holding mappings DERIVED from the caller's (mapper
 * provenance chain, as_unmap_recursive in kern/memory.c) — no more
 * blind global scan.
 *
 * Possession gate: an fpage the caller does not hold (no single
 * mapping of its AS covers the whole fpage with at least one of the
 * revoked rights) is a no-op. Privileged callers hold everything
 * (as_rights_on returns full rights). Besides being spec-plausible
 * ("no pagefaults will happen" — unmap never affects what the caller
 * does not possess), this closes the cross-AS denial of service of
 * issue #60: a broad fpage no single mapping covers cannot revoke
 * anything anywhere.
 *
 * The kernel-interface page can not be unmapped (L4 X.2 §2 p.4):
 * fpages overlapping the KIP are skipped.
 *
 * Deviations (documented in docs/mpu-design.md): the R/W/X status bits
 * are always reported as 0 (ARMv6-M has no accessed/dirty bits).
 * Invalid fpages (nilpage excepted, which is a no-op per spec) are
 * skipped. */
void syscall_unmap()
{
    unsigned *const sp = (unsigned *)caller->ctx.sp;
    const L4_unmap_control_t control = {.raw = sp[THREAD_CTX_STACK_R0]};
    const unsigned count = control.k + 1;
    if (count > L4_MR_COUNT)
    {
        caller->utcb->error = L4_error_invalid_parameter;
        sp[THREAD_CTX_STACK_R0] = 0;
        unblock_caller();
        return;
    }

    for (unsigned i = 0; i < count; ++i)
    {
        L4_fpage_t fpage;
        fpage.raw = caller->utcb->mr[i];
        /* Report the (untracked) status bits as 0: clear the rights
         * field of the returned fpage. */
        caller->utcb->mr[i] = fpage.raw & ~0xFu;

        if (L4_is_nil_fpage(fpage))
            continue; /* nilpage: no-op (L4 X.2 §4.2) */
        const unsigned size_log2 = L4_size_log2(fpage);
        const unsigned revoke = L4_rights(fpage) & 0x7u;
        if (revoke == 0)
            continue; /* status read only */
        /* Reject fpages that cannot form a valid mapping range. */
        if (size_log2 < 9 || size_log2 > 31)
            continue;
        const unsigned base = L4_address(fpage);
        if (base + (1u << size_log2) < base)
            continue; /* wraps the address space */

        /* L4 X.2 §2 (p.4): the KIP "can not be unmapped". */
        if (memory_range_overlaps_kip(base, size_log2))
            continue;

        /* Possession gate (see header comment). */
        if ((as_rights_on(caller->as, base, size_log2) & revoke) == 0)
            continue;

        as_unmap_recursive(caller->as, base, size_log2, revoke, control.f);
    }
    unblock_caller();
}
