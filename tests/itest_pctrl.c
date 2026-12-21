/*
 * itest_pctrl.c — case 6 of the IPC payload distribution:
 * CtrlXferItems (type field 0b110) with the acceptor c bit clear and set.
 *
 * SPEC citations (docs/l4-x2-r7.pdf):
 * - §5.4 p.58: "A control transfer item specifies a control state such as
 *   instruction pointer, stack pointer, or general-purpose registers for
 *   the receiver of the message. The new values are automatically set by
 *   the kernel upon receiving the item. The contents of a control transfer
 *   item are architecture-specific."
 * - p.66: "c — CtrlXferItems are accepted iff c = 1."
 *
 * Sub-case c=0 (ctrl_xfer_not_accepted): the item is not accepted (p.66).
 * The spec does NOT state the resulting error code — SPEC-SILENT — so
 * asserted here is only the minimal robustness requirement: the IPC
 * terminates with E=1 and a defined error code (e=1..7, p.67-68); never a
 * hang, never a crash. The owner decides the exact expected code.
 *
 * Sub-case c=1 (ctrl_xfer_accepted): §5.4 says the kernel sets the masked
 * control registers in the receiver, but the register ids are
 * architecture-specific and this spec revision defines NO ARM ids (the
 * changelog removed the ARM appendix) — SPEC-SILENT. Asserted here is
 * only: the IPC terminates (no hang/crash); if it fails, the error code is
 * defined (e=1..7). What a conforming kernel does with an accepted
 * CtrlXferItem on RP2040 is left to the owner/implementation.
 *
 * KNOWN SPEC GAP: the register-transfer side effect itself is untestable
 * until ARM register ids are defined.
 *
 * The current kernel hangs forever on ctrl items (the ctrl case of
 * copy_payload's switch is a bare break with no increment —
 * kern/syscall/ipc.c), a spec deviation this test exists to detect. The
 * hang wedges the whole machine, so this suite is isolated in its own
 * binary. On the current kernel the first sub-case (c=0) already hangs,
 * so the second never runs; both run on a conforming kernel.
 */

#include "payload_common.h"

#define LABEL_CTRL 0x209u
#define CTRL_SENDS 2

static unsigned char rcv_buf[16]; /* unused (no string messages) */

static L4_thread_id child;

static struct payload_msg_spec specs[CTRL_SENDS] = {
    {0, 0, 0, 0}, /* c=0: untyped-words acceptor (raw 0: s=0, c=0) */
    {2, 0, 0, 0}, /* c=1: L4_ctrl_xfer_items_acceptor raw = c bit (bit 1) */
};

static void ctrl_child_fn(void *arg)
{
    payload_child_serve(specs, CTRL_SENDS, (L4_thread_id)arg, rcv_buf,
                        sizeof(rcv_buf), 0);
}

/* Crafts a minimal CtrlXferItem: descriptor word 0 with type field 0b110
 * (=> 6<<1), id=0, mask=0 (no registers selected), C=0; word 1 = the psr
 * word (0). With mask=0 no register words follow. The exact word count of
 * a CtrlXferItem is architecture-specific (spec §5.4 p.58) and this spec
 * revision defines no ARM layout — see the header comment. */
static void craft_ctrl_item(void)
{
    L4_load_mr(1, (6u << 1) | (0u << 4) | (0u << 12));
    L4_load_mr(2, 0u);
}

static void case_ctrl_xfer_not_accepted(void)
{
    /* Receiver acceptor has c=0 (specs[0]). Spec p.66: "CtrlXferItems are
     * accepted iff c = 1" — the item is not accepted. The resulting error
     * code is SPEC-SILENT; assert E=1 + a defined code (spec p.67-68) and
     * no hang (the roundtrip returning at all proves termination). */
    craft_ctrl_item();
    const struct payload_result res =
        payload_roundtrip(child, 0u, 2u, LABEL_CTRL);
    ITEST_CHECK_MSG(payload_tag_e(res.send_tag_raw) == 1u,
                    "ctrl c=0: send did not fail — item not accepted per spec "
                    "p.66, IPC must terminate with E=1");
    ITEST_CHECK_MSG(payload_err_defined(res.send_error_raw),
                    "ctrl c=0: undefined sender error code (spec p.67-68 "
                    "e=1..7) — SPEC-SILENT, owner decides exact code");
    ITEST_CHECK_MSG(payload_tag_e(res.child_tag_raw) == 1u,
                    "ctrl c=0: receiver did not get E=1");
    ITEST_CHECK_MSG(payload_err_defined(res.child_error_raw),
                    "ctrl c=0: undefined receiver error code (SPEC-SILENT)");
}

static void case_ctrl_xfer_accepted(void)
{
    /* Receiver acceptor has c=1 (specs[1]). Spec §5.4 p.58: the kernel
     * sets the masked control registers in the receiver; the register ids
     * are architecture-specific and this spec revision defines no ARM ids
     * — SPEC-SILENT. Assert only: the IPC terminates (no hang/crash); if it
     * fails, the error code is defined (spec p.67-68). */
    craft_ctrl_item();
    const struct payload_result res =
        payload_roundtrip(child, 0u, 2u, LABEL_CTRL);
    ITEST_CHECK_MSG(
        payload_tag_e(res.send_tag_raw) == 0u ||
            payload_err_defined(res.send_error_raw),
        "ctrl c=1: undefined sender error code (spec p.67-68) — SPEC-SILENT");
    ITEST_CHECK_MSG(payload_tag_e(res.child_tag_raw) == 0u ||
                        payload_err_defined(res.child_error_raw),
                    "ctrl c=1: undefined receiver error code (SPEC-SILENT)");

    /* The child served both messages and returned; collect its completion
     * message and delete it so the framework's leak check stays clean. */
    const int code = itest_thread_join(1);
    ITEST_CHECK_MSG(code == 0, "ctrl: child exit code != 0");
    ITEST_CHECK_MSG(itest_thread_delete(1),
                    "ctrl: thread-control delete failed");
}

void itest_suite_main(void)
{
    child = itest_thread_spawn(1, ctrl_child_fn, (void *)L4_my_global_id());
    if (child == L4_NILTHREAD)
    {
        static const struct itest_case fail[] = {
            {"spawn", payload_spawn_failed_case},
        };
        itest_run("itest_pctrl", fail, 1);
    }
    static const struct itest_case cases[] = {
        {"ctrl_xfer_not_accepted", case_ctrl_xfer_not_accepted},
        {"ctrl_xfer_accepted", case_ctrl_xfer_accepted},
    };
    itest_run("itest_pctrl", cases, sizeof(cases) / sizeof(cases[0]));
}
