/*
 * itest_pshint.c — case 4 of the IPC payload distribution:
 * string items with a non-zero cacheability hint (hh = 01/10/11).
 *
 * SPEC-MANDATED (docs/l4-x2-r7.pdf):
 * - p.51 "Messages": "Typed message items have their type encoded in the
 *   lowermost 4 bits of their first word: 0hhC StringItem / 100C MapItem /
 *   101C GrantItem / 110C CtrlXferItem / 111C Reserved". All four hh values
 *   are StringItems; hh is bits 2:1 of the type field.
 * - §5.5 p.59: "hh — Cacheability hint. Except for hh = 00, the semantics
 *   of this parameter depends on the processor type ... hh = 00 Use the
 *   processor's default cacheability strategy." The spec changelog removed
 *   the ARM architecture appendix, so this spec revision defines NO
 *   ARM-specific hint semantics: hh only parameterizes a cache strategy
 *   and may be ignored on this target, but it must NOT change the item's
 *   type or cause rejection.
 *
 * Expectation: each message is transferred EXACTLY like an hh=00 string
 * item (case 2 of itest_payload_controls): the bytes are delivered into
 * the receiver's buffer, no error. An error return is NOT spec-conforming
 * here. The current kernel hangs forever on these messages (its
 * copy_payload switch has no case for type-field values 1..3 and no
 * default case — kern/syscall/ipc.c), which is a spec deviation this test
 * exists to detect. The hang wedges the whole machine (copy_payload runs
 * on the kernel thread, which never yields), so this suite is isolated in
 * its own binary; the host runner reports it as a missing report.
 */

#include "payload_common.h"

#define LABEL_STRHINT 0x207u
#define STRHINT_SENDS 3

static const unsigned char expected_string[] =
    "BradypOS-payload"; /* 17 bytes incl. NUL; only the first 16 are compared */
static unsigned char src_buf[64] = "BradypOS-payload";
static unsigned char rcv_buf[64];

static L4_thread_id child;

/* All three messages use the same receiver configuration as the hh=00
 * control (case 2 of itest_payload_controls): s=1 with a 64-byte buffer. */
static struct payload_msg_spec specs[STRHINT_SENDS] = {
    {1, (64u << 10), 0, 16}, /* hh=01 */
    {1, (64u << 10), 0, 16}, /* hh=10 */
    {1, (64u << 10), 0, 16}, /* hh=11 */
};

static void strhint_child_fn(void *arg)
{
    payload_child_serve(specs, STRHINT_SENDS, (L4_thread_id)arg, rcv_buf,
                        sizeof(rcv_buf), expected_string);
}

static void case_string_item_cache_hint(void)
{
    for (unsigned hh = 1; hh <= 3; ++hh)
    {
        /* StringItem descriptor word 0: length=16 (bits 31:10), hh in the
         * type field (bits 2:1 => hh<<1), C=0 (bit 0), compound=0 (bit 9).
         * Spec p.51: 0hhC is a StringItem for ALL four hh values. */
        const unsigned word0 = (16u << 10) | (hh << 1);
        L4_load_mr(1, word0);
        L4_load_mr(2, (unsigned)src_buf);
        const struct payload_result res =
            payload_roundtrip(child, 0u, 2u, LABEL_STRHINT);
        ITEST_CHECK_MSG(payload_tag_e(res.send_tag_raw) == 0u,
                        "strhint: send returned E=1 — hh must not change the "
                        "item type or cause rejection (spec p.51, §5.5 p.59)");
        ITEST_CHECK_MSG(payload_tag_e(res.child_tag_raw) == 0u,
                        "strhint: receiver got E=1 (spec p.51, §5.5 p.59)");
        ITEST_CHECK_MSG(payload_tag_t(res.child_tag_raw) == 2u,
                        "strhint: receiver tag t != 2");
        ITEST_CHECK_MSG(res.bytes_match == 1u,
                        "strhint: string bytes not delivered like hh=00 (spec "
                        "p.51 0hhC StringItem, §5.5 p.59)");
        ITEST_CHECK_MSG(
            res.child_mr[1] == (unsigned)rcv_buf,
            "strhint: receiver item does not point at the rcv buffer");
    }

    const int code = itest_thread_join(1);
    ITEST_CHECK_MSG(code == 0, "strhint: child exit code != 0");
    ITEST_CHECK_MSG(itest_thread_delete(1),
                    "strhint: thread-control delete failed");
}

void itest_suite_main(void)
{
    for (unsigned i = 0; i < STRHINT_SENDS; ++i)
        specs[i].br2 = (unsigned)rcv_buf;

    child = itest_thread_spawn(1, strhint_child_fn, (void *)L4_my_global_id());
    if (child == L4_NILTHREAD)
    {
        static const struct itest_case fail[] = {
            {"spawn", payload_spawn_failed_case},
        };
        itest_run("itest_pshint", fail, 1);
    }
    static const struct itest_case cases[] = {
        {"string_item_cache_hint", case_string_item_cache_hint},
    };
    itest_run("itest_pshint", cases, sizeof(cases) / sizeof(cases[0]));
}
