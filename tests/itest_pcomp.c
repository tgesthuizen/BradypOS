/*
 * itest_pcomp.c — case 11 of the IPC payload distribution:
 * a compound string item (spec §5.5).
 *
 * SPEC-MANDATED (docs/l4-x2-r7.pdf):
 * - §5.5 p.59-60 defines compound strings: a logical string gathered from
 *   (or scattered into) multiple substrings, chained via the continuation
 *   flag; the substrings are transferred as ONE logical string.
 *
 * Expectation: the two substrings "BradypOS" (8 bytes) and "-payload"
 * (8 bytes) are gathered into one logical 16-byte string and delivered
 * into the receiver's buffer, exactly like a simple 16-byte string item —
 * no error.
 *
 * The kernel gathers compound strings in copy_payload (kern/syscall/
 * ipc.c): the substring chain is copied into the receiver's buffer as
 * one logical string and delivered as one simple string item. Before
 * that rework the kernel panicked on compound strings ("Compound strings
 * are not yet implemented"), whose reset_processor() AIRCR write is not
 * implemented by the rp2040js emulator and wedged the whole machine; the
 * suite was excluded from all distribution specs until the
 * implementation landed.
 */

#include "payload_common.h"

#define LABEL_COMPOUND 0x20Bu
#define PCOMP_SENDS 4

static const unsigned char expected_string[] =
    "BradypOS-payload"; /* 17 bytes incl. NUL; only the first 16 are compared */
static unsigned char src_buf[64] = "BradypOS-payload";
static unsigned char rcv_buf[64];

static L4_thread_id child;

/* Receiver configuration per message, in send order (see the cases
 * below). br2 is filled with rcv_buf at runtime in itest_suite_main. */
static struct payload_msg_spec specs[PCOMP_SENDS] = {
    {1, (64u << 10), 0, 16}, /* 0: compound_string — s=1, 64-byte buffer */
    {0, (64u << 10), 0, 16}, /* 1: compound_not_accepted — s=0 */
    {1, (8u << 10), 0, 16},  /* 2: compound_buffer_too_small — 8-byte buffer */
    {1, (64u << 10), 0, 16}, /* 3: compound_truncated_chain — s=1 */
};

static void compound_child_fn(void *arg)
{
    payload_child_serve(specs, PCOMP_SENDS, (L4_thread_id)arg, rcv_buf,
                        sizeof(rcv_buf), expected_string);
}

/* Crafts the two-substring compound chain of case 0 in mr[1..4]
 * (t=4): "BradypOS" (8 bytes) + "-payload" (8 bytes). */
static void craft_compound_chain(void)
{
    /* Compound string item, two substrings (spec §5.5 p.59-60):
     *   word 0: substring_length=8 (bits 31:10), cont=1 (bit 9), type=0,
     *           C=0 — first substring, more follow
     *   word 1: pointer to substring 1 ("BradypOS")
     *   word 2: substring_length=8, cont=0 — last substring
     *   word 3: pointer to substring 2 ("-payload")
     * t=4 declares the four words. The receiver accepted strings (s=1)
     * with a 64-byte buffer, so the gathered 16-byte logical string must
     * be delivered into rcv_buf. */
    L4_load_mr(1, (8u << 10) | (1u << 9));
    L4_load_mr(2, (unsigned)src_buf);
    L4_load_mr(3, (8u << 10));
    L4_load_mr(4, (unsigned)(src_buf + 8));
}

static void case_compound_string(void)
{
    craft_compound_chain();
    const struct payload_result res =
        payload_roundtrip(child, 0u, 4u, LABEL_COMPOUND);
    ITEST_CHECK_MSG(payload_tag_e(res.send_tag_raw) == 0u,
                    "compound: send returned E=1 — compound strings are "
                    "spec-valid (§5.5 p.59-60)");
    ITEST_CHECK_MSG(payload_tag_e(res.child_tag_raw) == 0u,
                    "compound: receiver got E=1 (§5.5 p.59-60)");
    ITEST_CHECK_MSG(res.bytes_match == 1u,
                    "compound: gathered logical string not delivered into "
                    "receiver buffer (§5.5 p.59-60)");
}

/* The receiver did not accept string items (acceptor s=0, spec p.66):
 * the send must fail with E=1 + e=4 (message overflow, spec p.68 "not
 * enough buffer string items are present") and nothing may be
 * delivered (a failed send is atomic). */
static void case_compound_not_accepted(void)
{
    craft_compound_chain();
    const struct payload_result res =
        payload_roundtrip(child, 0u, 4u, LABEL_COMPOUND);
    ITEST_CHECK_MSG(payload_tag_e(res.send_tag_raw) == 1u,
                    "compound-not-accepted: send did not fail (spec p.66 "
                    "s=0)");
    ITEST_CHECK_MSG(payload_err_e(res.send_error_raw) == 4u,
                    "compound-not-accepted: sender error code != 4 (spec "
                    "p.68)");
    ITEST_CHECK_MSG(payload_tag_e(res.child_tag_raw) == 1u,
                    "compound-not-accepted: receiver did not get E=1");
    ITEST_CHECK_MSG(payload_err_defined(res.child_error_raw),
                    "compound-not-accepted: undefined receiver error code");
    ITEST_CHECK_MSG(res.bytes_match == 0u,
                    "compound-not-accepted: bytes were delivered despite "
                    "s=0");
}

/* The receiver's buffer (8 bytes) is smaller than the gathered logical
 * string (16 bytes): message overflow (spec p.68 e=4), nothing
 * delivered. */
static void case_compound_buffer_too_small(void)
{
    craft_compound_chain();
    const struct payload_result res =
        payload_roundtrip(child, 0u, 4u, LABEL_COMPOUND);
    ITEST_CHECK_MSG(payload_tag_e(res.send_tag_raw) == 1u,
                    "compound-buffer-too-small: send did not fail");
    ITEST_CHECK_MSG(payload_err_e(res.send_error_raw) == 4u,
                    "compound-buffer-too-small: sender error code != 4 "
                    "(spec p.68)");
    ITEST_CHECK_MSG(payload_tag_e(res.child_tag_raw) == 1u,
                    "compound-buffer-too-small: receiver did not get E=1");
    ITEST_CHECK_MSG(payload_err_defined(res.child_error_raw),
                    "compound-buffer-too-small: undefined receiver error "
                    "code");
    ITEST_CHECK_MSG(res.bytes_match == 0u,
                    "compound-buffer-too-small: bytes were delivered into "
                    "an 8-byte buffer");
}

/* Malformed chain: the first substring descriptor has cont=1 (more
 * follow) but t=2 declares only the first descriptor/pointer pair — the
 * chain overruns the declared typed section (spec p.51: typed items
 * must exactly fit MR u+1..u+t). SPEC-SILENT reaction; asserted: the
 * IPC terminates with E=1 + a defined error code, no hang, no OOB
 * access, nothing delivered. */
static void case_compound_truncated_chain(void)
{
    L4_load_mr(1, (8u << 10) | (1u << 9)); /* cont=1, but no second pair */
    L4_load_mr(2, (unsigned)src_buf);
    const struct payload_result res =
        payload_roundtrip(child, 0u, 2u, LABEL_COMPOUND);
    ITEST_CHECK_MSG(payload_tag_e(res.send_tag_raw) == 1u,
                    "compound-truncated: send did not fail — chain "
                    "overrunning the declared typed section must be "
                    "rejected (spec p.51)");
    ITEST_CHECK_MSG(payload_err_defined(res.send_error_raw),
                    "compound-truncated: undefined sender error code "
                    "(SPEC-SILENT)");
    ITEST_CHECK_MSG(payload_tag_e(res.child_tag_raw) == 1u,
                    "compound-truncated: receiver did not get E=1");
    ITEST_CHECK_MSG(payload_err_defined(res.child_error_raw),
                    "compound-truncated: undefined receiver error code");
    ITEST_CHECK_MSG(res.bytes_match == 0u,
                    "compound-truncated: bytes were delivered from a "
                    "malformed chain");

    /* The child served all four messages and returned; collect its
     * completion message and delete it so the framework's leak check
     * stays clean. */
    const int code = itest_thread_join(1);
    ITEST_CHECK_MSG(code == 0, "compound: child exit code != 0");
    ITEST_CHECK_MSG(itest_thread_delete(1),
                    "compound: thread-control delete failed");
}

void itest_suite_main(void)
{
    for (unsigned i = 0; i < PCOMP_SENDS; ++i)
        specs[i].br2 = (unsigned)rcv_buf;

    child = itest_thread_spawn(1, compound_child_fn, (void *)L4_my_global_id());
    if (child == L4_NILTHREAD)
    {
        static const struct itest_case fail[] = {
            {"spawn", payload_spawn_failed_case},
        };
        itest_run("itest_pcomp", fail, 1);
    }
    static const struct itest_case cases[] = {
        {"compound_string", case_compound_string},
        {"compound_not_accepted", case_compound_not_accepted},
        {"compound_buffer_too_small", case_compound_buffer_too_small},
        {"compound_truncated_chain", case_compound_truncated_chain},
    };
    itest_run("itest_pcomp", cases, sizeof(cases) / sizeof(cases[0]));
}
