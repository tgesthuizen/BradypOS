/*
 * itest_presvd.c — case 7 of the IPC payload distribution:
 * a typed item with the Reserved type field (0b111).
 *
 * SPEC citations (docs/l4-x2-r7.pdf):
 * - p.51 "Messages": "Typed message items have their type encoded in the
 *   lowermost 4 bits of their first word: 0hhC StringItem / 100C MapItem /
 *   101C GrantItem / 110C CtrlXferItem / 111C Reserved". The spec assigns
 *   NO semantics and no section reference to the Reserved type.
 *
 * SPEC-SILENT: the spec does not define how a kernel must react to a
 * Reserved typed item. Asserted here is only the minimal robustness
 * requirement: the IPC terminates with E=1 and a defined error code
 * (e=1..7, spec p.67-68); never a hang, never a crash, never an
 * out-of-bounds access. The owner decides the exact expected error code.
 *
 * The current kernel hangs forever on Reserved items (copy_payload's
 * switch has no case for type-field value 7 and no default case —
 * kern/syscall/ipc.c), a robustness deviation this test exists to detect.
 * The hang wedges the whole machine, so this suite is isolated in its own
 * binary.
 */

#include "payload_common.h"

#define LABEL_RESERVED 0x20Au

static unsigned char rcv_buf[16]; /* unused (no string messages) */

static L4_thread_id child;

static struct payload_msg_spec specs[1] = {
    {0, 0, 0, 0}, /* untyped-words acceptor; the type is Reserved anyway */
};

static void reserved_child_fn(void *arg)
{
    payload_child_serve(specs, 1, (L4_thread_id)arg, rcv_buf, sizeof(rcv_buf),
                        0);
}

static void case_reserved_type(void)
{
    /* Descriptor word 0 with type field 0b111 (=> 7<<1), C=0; word 1 = 0.
     * Spec p.51 assigns this pattern "Reserved" — no semantics. */
    L4_load_mr(1, 7u << 1);
    L4_load_mr(2, 0u);
    const struct payload_result res =
        payload_roundtrip(child, 0u, 2u, LABEL_RESERVED);
    ITEST_CHECK_MSG(payload_tag_e(res.send_tag_raw) == 1u,
                    "reserved: send did not fail — IPC must terminate with E=1 "
                    "(SPEC-SILENT: spec p.51 assigns no semantics to 111C)");
    ITEST_CHECK_MSG(payload_err_defined(res.send_error_raw),
                    "reserved: undefined sender error code (spec p.67-68 "
                    "e=1..7) — SPEC-SILENT, owner decides exact code");
    ITEST_CHECK_MSG(payload_tag_e(res.child_tag_raw) == 1u,
                    "reserved: receiver did not get E=1");
    ITEST_CHECK_MSG(payload_err_defined(res.child_error_raw),
                    "reserved: undefined receiver error code (SPEC-SILENT)");
    ITEST_CHECK_MSG(res.child_br0_after == specs[0].br0,
                    "reserved: receiver BR0 clobbered (out-of-bounds write?)");

    const int code = itest_thread_join(1);
    ITEST_CHECK_MSG(code == 0, "reserved: child exit code != 0");
    ITEST_CHECK_MSG(itest_thread_delete(1),
                    "reserved: thread-control delete failed");
}

void itest_suite_main(void)
{
    child = itest_thread_spawn(1, reserved_child_fn, (void *)L4_my_global_id());
    if (child == L4_NILTHREAD)
    {
        static const struct itest_case fail[] = {
            {"spawn", payload_spawn_failed_case},
        };
        itest_run("itest_presvd", fail, 1);
    }
    static const struct itest_case cases[] = {
        {"reserved_type", case_reserved_type},
    };
    itest_run("itest_presvd", cases, sizeof(cases) / sizeof(cases[0]));
}
