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
 * KNOWN SPEC GAP: the current kernel panics on compound strings
 * ("Compound strings are not yet implemented", kern/syscall/ipc.c
 * copy_payload). The panic calls reset_processor(), whose AIRCR write is
 * not implemented by the rp2040js emulator, so the kernel thread wedges in
 * its idle loop and starves the whole machine — the host runner detects
 * this as a missing ITEST-DONE report (exit 2), the same manifestation as
 * a hang. This suite is isolated in its own binary for that reason.
 */

#include "payload_common.h"

#define LABEL_COMPOUND 0x20Bu

static const unsigned char expected_string[] =
    "BradypOS-payload"; /* 17 bytes incl. NUL; only the first 16 are compared */
static unsigned char src_buf[64] = "BradypOS-payload";
static unsigned char rcv_buf[64];

static L4_thread_id child;

static struct payload_msg_spec specs[1] = {
    {1, (64u << 10), 0, 16}, /* s=1, 64-byte rcv buffer; br2 filled below */
};

static void compound_child_fn(void *arg)
{
    payload_child_serve(specs, 1, (L4_thread_id)arg, rcv_buf, sizeof(rcv_buf),
                        expected_string);
}

static void case_compound_string(void)
{
    /* Compound string item, two substrings (spec §5.5 p.59-60):
     *   word 0: substring_length=8 (bits 31:10), cont=1 (bit 9), type=0,
     *           C=0 — first substring, more follow
     *   word 1: pointer to substring 1 ("BradypOS")
     *   word 2: substring_length=8, cont=0 — last substring
     *   word 3: pointer to substring 2 ("-payload")
     * t=4 declares the four words. The receiver accepted strings (s=1)
     * with a 64-byte buffer, so the gathered 16-byte logical string must be
     * delivered into rcv_buf. */
    L4_load_mr(1, (8u << 10) | (1u << 9));
    L4_load_mr(2, (unsigned)src_buf);
    L4_load_mr(3, (8u << 10));
    L4_load_mr(4, (unsigned)(src_buf + 8));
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

    const int code = itest_thread_join(1);
    ITEST_CHECK_MSG(code == 0, "compound: child exit code != 0");
    ITEST_CHECK_MSG(itest_thread_delete(1),
                    "compound: thread-control delete failed");
}

void itest_suite_main(void)
{
    specs[0].br2 = (unsigned)rcv_buf;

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
    };
    itest_run("itest_pcomp", cases, sizeof(cases) / sizeof(cases[0]));
}
