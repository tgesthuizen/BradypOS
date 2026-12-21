/*
 * itest_pgrant.c — case 5 of the IPC payload distribution:
 * a GrantItem (type field 0b101) with a RcvWindow covering the snd fpage.
 *
 * SPEC-MANDATED (docs/l4-x2-r7.pdf):
 * - §5.3 p.57: "An fpage ... that should be granted is sent to the mappee
 *   as part of a message." "Pages already mapped in the grantee's address
 *   space that would conflict with new mappings are implicitly unmapped
 *   before new pages are mapped."
 * - p.66: "RcvWindow — Fpage ... that specifies the address-space window in
 *   which mappings and grants are accepted. Nilpage denies any mapping or
 *   granting; CompleteAddressSpace accepts any mapping or granting."
 * - p.51: typed items are transferred in MR u+1..u+t and the kernel ensures
 *   the receiver-side C bits are set properly.
 *
 * What is expressible in BradypOS (single address space, no MMU): the
 * item-acceptance/delivery level. The receiver's RcvWindow covers the snd
 * fpage, so the grant is accepted (p.66) and the two-word item must be
 * transferred like a map item, with the receiver-side C bit regenerated
 * (single item => C=0, p.51), without an error.
 *
 * KNOWN SPEC GAP (documented in tests/README.md): the address-space-level
 * grant side effect (§5.3: mapping the fpage in the grantee, implicitly
 * unmapping conflicting pages, removing it from the granter) is NOT
 * testable in BradypOS — parent and child share the one address space and
 * there is no MMU/page-table machinery to observe. A future multi-address-
 * space implementation should extend this case.
 *
 * The current kernel hangs forever on grant items (the grant case of
 * copy_payload's switch is a bare break with no increment of the MR
 * offset — kern/syscall/ipc.c), a spec deviation this test exists to
 * detect. The hang wedges the whole machine, so this suite is isolated in
 * its own binary.
 */

#include "payload_common.h"

#define LABEL_GRANT 0x208u

static unsigned char src_buf[64] = "BradypOS-payload";
static unsigned char rcv_buf[16]; /* unused (no string messages), but the
                                     serve loop memsets it — keep it valid */

static L4_thread_id child;

static struct payload_msg_spec specs[1] = {
    {0, 0, 0, 0}, /* br0 filled in below (map/grant acceptor) */
};

static void grant_child_fn(void *arg)
{
    payload_child_serve(specs, 1, (L4_thread_id)arg, rcv_buf, sizeof(rcv_buf),
                        0);
}

static void case_grant_item(void)
{
    /* Craft a spec-valid GrantItem via the L4_grant_item() constructor
     * (type field 0b101, C=0) and a RcvWindow that covers the snd fpage
     * (spec p.66: mappings and grants are accepted inside the window). */
    const L4_fpage_t fpage =
        L4_fpage_add_rights(L4_fpage_log2((unsigned)src_buf, 9), L4_readable);
    const struct L4_grant_item item = L4_grant_item(fpage, (unsigned)src_buf);
    unsigned words[2];
    memcpy(words, &item, sizeof(words));
    L4_load_mrs(1, 2, words);
    const struct payload_result res =
        payload_roundtrip(child, 0u, 2u, LABEL_GRANT);
    ITEST_CHECK_MSG(payload_tag_e(res.send_tag_raw) == 0u,
                    "grant: send returned E=1 — RcvWindow covers the fpage, "
                    "the grant must be accepted (spec p.66, §5.3 p.57)");
    ITEST_CHECK_MSG(payload_tag_e(res.child_tag_raw) == 0u,
                    "grant: receiver got E=1 (spec p.66, §5.3 p.57)");
    ITEST_CHECK_MSG(
        payload_tag_t(res.child_tag_raw) == 2u,
        "grant: receiver tag t != 2 (item must be transferred, spec p.51)");
    ITEST_CHECK_MSG(
        (res.child_mr[0] & ~1u) == (words[0] & ~1u) &&
            res.child_mr[1] == words[1],
        "grant: item words not delivered intact (spec §5.3 p.57, p.51)");
    ITEST_CHECK_MSG(payload_item_c(res.child_mr[0]) == 0u,
                    "grant: receiver C bit != 0 for last item (spec p.51)");
    ITEST_CHECK_MSG(res.child_br0_after == specs[0].br0,
                    "grant: receiver BR0 clobbered (out-of-bounds write?)");

    const int code = itest_thread_join(1);
    ITEST_CHECK_MSG(code == 0, "grant: child exit code != 0");
    ITEST_CHECK_MSG(itest_thread_delete(1),
                    "grant: thread-control delete failed");
}

void itest_suite_main(void)
{
    const L4_fpage_t fpage =
        L4_fpage_add_rights(L4_fpage_log2((unsigned)src_buf, 9), L4_readable);
    specs[0].br0 = L4_map_grant_items(fpage).raw;

    child = itest_thread_spawn(1, grant_child_fn, (void *)L4_my_global_id());
    if (child == L4_NILTHREAD)
    {
        static const struct itest_case fail[] = {
            {"spawn", payload_spawn_failed_case},
        };
        itest_run("itest_pgrant", fail, 1);
    }
    static const struct itest_case cases[] = {
        {"grant_item", case_grant_item},
    };
    itest_run("itest_pgrant", cases, sizeof(cases) / sizeof(cases[0]));
}
