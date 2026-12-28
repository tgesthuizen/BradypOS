/*
 * itest_payctl.c — spec-positive controls and boundary cases of the IPC
 * payload distribution. Shoots crafted raw MR words + message tags through
 * kernel-mediated IPC (L4_ipc) and asserts the L4 X.2 spec behavior
 * (docs/l4-x2-r7.pdf; citations next to each case). Case numbers refer to
 * tests/README.md.
 *
 *   1  map_item_valid            SPEC-MANDATED  (§5.2 p.55, p.51, p.66)
 *   2  string_item_valid         SPEC-MANDATED  (§5.5 p.59, p.66)
 *   3  string_item_not_accepted  SPEC-MANDATED  (p.66 s bit, p.68 e=4)
 *   8a mr_file_boundary_16       SPEC-SILENT error code (p.51/p.65 MR file)
 *   8b mr_file_boundary_17       SPEC-SILENT error code (positive control)
 *   9  odd_t                     SPEC-SILENT kernel reaction (p.51)
 *   10a c_bit_correct            SPEC-MANDATED  (p.51 C bits, control)
 *   10b c_bit_all_clear         SPEC-MANDATED  (p.51 C bits)
 *   10c c_bit_last_set          SPEC-MANDATED  (p.51 C bits)
 *
 * One child thread receives all 9 messages (see payload_common.h for the
 * blocking request-response protocol). All 9 cases PASS on the current
 * kernel: the MR-file boundary (8a) and odd-t (9) messages are rejected
 * with E=1 + message overflow since the copy_payload bounds fix
 * (kern/syscall/ipc.c), and the C-bit regeneration cases comply. None of
 * these cases hangs the current kernel.
 *
 * NOTE on the suite name: binary names must be at most 15 characters —
 * the romfs driver (lib/romfs/romfs.c) reads only the first 16 bytes of
 * each filename, so longer names cannot be opened and root silently skips
 * their /etc/inittab spawn (see tests/README.md).
 */

#include "payload_common.h"

#define LABEL_MAP 0x201u
#define LABEL_STR 0x202u
#define LABEL_STRNOACC 0x203u
#define LABEL_BOUNDS 0x204u
#define LABEL_ODDT 0x205u
#define LABEL_CBIT 0x206u

#define PAYCTL_SENDS 9

static const unsigned char expected_string[] =
    "BradypOS-payload"; /* 17 bytes incl. NUL; only the first 16 are compared */
static unsigned char src_buf[64] = "BradypOS-payload";
static unsigned char rcv_buf[64];

static L4_thread_id child;

/* Receiver configuration per message, consumed by the child thread.
 * Message order must match the order in which the cases below send.
 * Non-const: itest_suite_main fills in the words that need runtime
 * addresses (fpage acceptor, rcv_buf pointer) before spawning the child. */
static struct payload_msg_spec specs[PAYCTL_SENDS] = {
    /* 0: case 1 map_item_valid — accept map/grant items in the fpage window */
    {0, 0, 0, 0}, /* br0 filled in below (needs the fpage) */
    /* 1: case 2 string_item_valid — s=1, 64-byte rcv string buffer */
    {1, (64u << 10), 0, 16}, /* br2 filled in below (needs rcv_buf) */
    /* 2: case 3 string_item_not_accepted — s=0, buffer present but ignored */
    {0, (64u << 10), 0, 16},
    /* 3: case 8a (u=14,t=2) — map/grant acceptor */
    {0, 0, 0, 0},
    /* 4: case 8b (u=15,t=2) — map/grant acceptor */
    {0, 0, 0, 0},
    /* 5: case 9 odd_t — map/grant acceptor */
    {0, 0, 0, 0},
    /* 6..8: case 10 variants A/B/C — map/grant acceptor */
    {0, 0, 0, 0},
    {0, 0, 0, 0},
    {0, 0, 0, 0},
};

static void payctl_child_fn(void *arg)
{
    payload_child_serve(specs, PAYCTL_SENDS, (L4_thread_id)arg, rcv_buf,
                        sizeof(rcv_buf), expected_string);
}

/* Shared fpage + map item used by several cases. */
static L4_fpage_t test_fpage(void)
{
    return L4_fpage_add_rights(L4_fpage_log2((unsigned)src_buf, 9),
                               L4_readable);
}

/* ------------------------------------------------------------------ */
/* Case 1: map_item_valid — SPEC-MANDATED                              */
/* ------------------------------------------------------------------ */
static void case_map_item_valid(void)
{
    /* Spec §5.2 p.55: "An fpage ... that should be mapped is sent to the
     * mappee as part of a message. A map operation is a no-op within the
     * same address space." — parent and child share one address space, so
     * the map itself is a no-op and the two-word item must be transferred.
     * Spec p.51: typed items exactly fit MR u+1..u+t and "the kernel will
     * ... ensure that the MRs on the receiver side will have the C bits set
     * properly" (a single item is the last one, so C=0). Spec p.66: the
     * RcvWindow (BR0) specifies the window in which mappings are accepted. */
    const struct L4_map_item item =
        L4_map_item(test_fpage(), (unsigned)src_buf);
    unsigned words[2];
    memcpy(words, &item, sizeof(words));
    L4_load_mrs(1, 2, words);
    const struct payload_result res =
        payload_roundtrip(child, 0u, 2u, LABEL_MAP);
    ITEST_CHECK_MSG(payload_tag_e(res.send_tag_raw) == 0u,
                    "map: send returned E=1");
    ITEST_CHECK_MSG(payload_tag_e(res.child_tag_raw) == 0u,
                    "map: receiver got E=1");
    ITEST_CHECK_MSG(payload_tag_u(res.child_tag_raw) == 0u &&
                        payload_tag_t(res.child_tag_raw) == 2u,
                    "map: receiver tag u/t wrong");
    ITEST_CHECK_MSG(payload_tag_label(res.child_tag_raw) == LABEL_MAP,
                    "map: receiver tag label corrupted");
    ITEST_CHECK_MSG((res.child_mr[0] & ~1u) == (words[0] & ~1u) &&
                        res.child_mr[1] == words[1],
                    "map: item words not delivered intact (spec §5.2 p.55)");
    ITEST_CHECK_MSG(payload_item_c(res.child_mr[0]) == 0u,
                    "map: receiver C bit != 0 for last item (spec p.51)");
    ITEST_CHECK_MSG(res.child_br0_after == specs[0].br0,
                    "map: receiver BR0 clobbered (out-of-bounds write?)");
}

/* ------------------------------------------------------------------ */
/* Case 2: string_item_valid — SPEC-MANDATED                           */
/* ------------------------------------------------------------------ */
static void case_string_item_valid(void)
{
    /* Spec §5.5 p.59: a simple StringItem transfers `length` bytes from the
     * sender's buffer into the receiver's buffer string. Spec p.66: "s —
     * StringItems are accepted iff s = 1" and "buffer string items [BR1...]
     * contain the valid buffer string items". The receiver configured s=1
     * with a 64-byte buffer (>= the 16-byte string), so the bytes must be
     * delivered. Spec p.51: the C bit of the single (last) item must be 0
     * on the receiver side. */
    const unsigned word0 = (16u << 10); /* length=16, hh=00, C=0, compound=0 */
    L4_load_mr(1, word0);
    L4_load_mr(2, (unsigned)src_buf);
    const struct payload_result res =
        payload_roundtrip(child, 0u, 2u, LABEL_STR);
    ITEST_CHECK_MSG(payload_tag_e(res.send_tag_raw) == 0u,
                    "string: send returned E=1");
    ITEST_CHECK_MSG(payload_tag_e(res.child_tag_raw) == 0u,
                    "string: receiver got E=1");
    ITEST_CHECK_MSG(payload_tag_t(res.child_tag_raw) == 2u,
                    "string: receiver tag t != 2");
    ITEST_CHECK_MSG(
        res.bytes_match == 1u,
        "string: bytes not delivered into receiver buffer (spec §5.5 p.59)");
    ITEST_CHECK_MSG((res.child_mr[0] >> 10) == 16u,
                    "string: receiver item length field wrong");
    ITEST_CHECK_MSG(payload_item_c(res.child_mr[0]) == 0u,
                    "string: receiver C bit != 0 for last item (spec p.51)");
    ITEST_CHECK_MSG(res.child_mr[1] == (unsigned)rcv_buf,
                    "string: receiver item does not point at the rcv buffer");
    ITEST_CHECK_MSG(res.child_br0_after == specs[1].br0,
                    "string: receiver BR0 clobbered (out-of-bounds write?)");
}

/* ------------------------------------------------------------------ */
/* Case 3: string_item_not_accepted — SPEC-MANDATED                    */
/* ------------------------------------------------------------------ */
static void case_string_item_not_accepted(void)
{
    /* Spec p.66: "s — StringItems are accepted iff s = 1" and "buffer string
     * items [BR1...] ... Ignored if s = 0 in BR 0". The receiver configured
     * s=0, so the string item is not accepted. Spec p.68: error e=4
     * (Message Overflow) "can occur ... (2) if not enough buffer string
     * items are present" — with s=0 no buffer string items are valid, so
     * E=1 with e=4 is the spec-mandated outcome. Spec p.67-68: errors are
     * signaled to both threads. */
    const unsigned word0 = (16u << 10);
    L4_load_mr(1, word0);
    L4_load_mr(2, (unsigned)src_buf);
    const struct payload_result res =
        payload_roundtrip(child, 0u, 2u, LABEL_STRNOACC);
    ITEST_CHECK_MSG(payload_tag_e(res.send_tag_raw) == 1u,
                    "string-not-accepted: send did not fail (spec p.66 s=0)");
    ITEST_CHECK_MSG(payload_err_e(res.send_error_raw) == 4u,
                    "string-not-accepted: sender error code != 4 (spec p.68)");
    ITEST_CHECK_MSG(payload_tag_e(res.child_tag_raw) == 1u,
                    "string-not-accepted: receiver did not get E=1");
    ITEST_CHECK_MSG(
        payload_err_e(res.child_error_raw) == 4u,
        "string-not-accepted: receiver error code != 4 (spec p.68)");
    ITEST_CHECK_MSG(res.bytes_match == 0u,
                    "string-not-accepted: bytes were delivered despite s=0");
}

/* ------------------------------------------------------------------ */
/* Case 8a: mr_file_boundary_16 — SPEC-SILENT error code               */
/* ------------------------------------------------------------------ */
static void case_mr_file_boundary_16(void)
{
    /* Spec p.51/p.65: a message is the tag in MR0 plus u untyped words plus
     * t typed words, all living in MRs; the generic spec MR file is
     * MR0..MR63, this implementation implements 16 MRs (L4_MR_COUNT=16
     * including the tag, include/l4/utcb.h). Words beyond the implemented
     * MR file cannot exist, so the kernel must reject such a message and
     * must never read or write out of bounds. The exact error code is
     * SPEC-SILENT (e=4 Message Overflow is the natural candidate, spec
     * p.68) — asserted here is only: E=1 + a defined error code (e=1..7,
     * spec p.67-68) + no out-of-bounds transfer.
     *
     * This send claims u=14, t=2 => 1+u+t = 17 words, but only 16 MRs
     * exist (tag + MR1..MR15). The 16th payload word (MR16) aliases BR0 in
     * this implementation's UTCB layout (mr[16] is immediately followed by
     * br[8], include/l4/utcb.h); writing it would clobber the receiver's
     * acceptor. The kernel rejects the send (copy_payload bounds check:
     * u+t must fit into MR1..MR15); the BR0 sentinel below verifies no
     * out-of-bounds write happened. Before the bounds fix the kernel
     * silently accepted and transferred MR16 — an out-of-bounds read on
     * the sender side and an out-of-bounds write into the receiver's BR0. */
    const struct L4_map_item item =
        L4_map_item(test_fpage(), (unsigned)src_buf);
    unsigned item_words[2];
    memcpy(item_words, &item, sizeof(item_words));
    unsigned words[14];
    for (unsigned i = 0; i < 14; ++i)
        words[i] = 0x1000u + i;
    L4_load_mrs(1, 14, words);
    L4_load_mr(15, item_words[0]);
    L4_load_mr(16, item_words[1]); /* aliases BR0 — see comment above */
    const struct payload_result res =
        payload_roundtrip(child, 14u, 2u, LABEL_BOUNDS);
    ITEST_CHECK_MSG(payload_tag_e(res.send_tag_raw) == 1u,
                    "boundary u+t=16: send not rejected (words beyond the MR "
                    "file cannot exist, spec p.51/p.65)");
    ITEST_CHECK_MSG(
        payload_tag_e(res.send_tag_raw) == 0u ||
            payload_err_defined(res.send_error_raw),
        "boundary u+t=16: undefined sender error code (spec p.67-68)");
    ITEST_CHECK_MSG(payload_tag_e(res.child_tag_raw) == 1u,
                    "boundary u+t=16: receiver did not get E=1");
    ITEST_CHECK_MSG(payload_tag_e(res.child_tag_raw) == 0u ||
                        payload_err_defined(res.child_error_raw),
                    "boundary u+t=16: undefined receiver error code");
    ITEST_CHECK_MSG(res.child_br0_after == specs[3].br0,
                    "boundary u+t=16: receiver BR0 clobbered — kernel wrote "
                    "out of bounds (MR16 aliases BR0)");
}

/* ------------------------------------------------------------------ */
/* Case 8b: mr_file_boundary_17 — SPEC-SILENT error code (control)     */
/* ------------------------------------------------------------------ */
static void case_mr_file_boundary_17(void)
{
    /* Same spec reasoning as case 8a. This send claims u=15, t=2 =>
     * u+t = 17 > 16; the declared typed words (MR16..MR17) do not exist at
     * all. This is the positive control for the bounds check: the current
     * kernel already rejects it (17 > 16), so it PASSes today. */
    unsigned words[15];
    for (unsigned i = 0; i < 15; ++i)
        words[i] = 0x2000u + i;
    L4_load_mrs(1, 15, words);
    const struct payload_result res =
        payload_roundtrip(child, 15u, 2u, LABEL_BOUNDS);
    ITEST_CHECK_MSG(payload_tag_e(res.send_tag_raw) == 1u,
                    "boundary u+t=17: send not rejected");
    ITEST_CHECK_MSG(
        payload_err_defined(res.send_error_raw),
        "boundary u+t=17: undefined sender error code (spec p.67-68)");
    ITEST_CHECK_MSG(payload_tag_e(res.child_tag_raw) == 1u,
                    "boundary u+t=17: receiver did not get E=1");
    ITEST_CHECK_MSG(payload_err_defined(res.child_error_raw),
                    "boundary u+t=17: undefined receiver error code");
    ITEST_CHECK_MSG(res.child_br0_after == specs[4].br0,
                    "boundary u+t=17: receiver BR0 clobbered");
}

/* ------------------------------------------------------------------ */
/* Case 9: odd_t — SPEC-SILENT kernel reaction                         */
/* ------------------------------------------------------------------ */
static void case_odd_t(void)
{
    /* Spec p.51: "The typed items must exactly fit into MR u+1...u+t." A
     * map item is two words, so t=1 cannot hold one — the message is
     * malformed (a sender obligation). The spec does not define the
     * kernel's reaction (SPEC-SILENT), so asserted here is only the minimal
     * robustness requirement: the IPC must terminate (no hang) and the
     * kernel must either reject the message (E=1 + defined error code,
     * spec p.67-68) or bound the transfer to the declared typed section
     * (receiver t <= 1) — it must not read or transfer words beyond
     * MR u+t. The kernel now rejects odd t up front (copy_payload:
     * typed items are two words each), satisfying the "rejected" branch.
     * Before that fix the typed loop read MR2 anyway and reported t=2 to
     * the receiver. */
    const struct L4_map_item item =
        L4_map_item(test_fpage(), (unsigned)src_buf);
    unsigned item_words[2];
    memcpy(item_words, &item, sizeof(item_words));
    L4_load_mr(1, item_words[0]);
    /* Sentinel OUTSIDE the declared typed section (t=1 declares only
     * MR1). A conforming kernel never reads or transfers it. */
    L4_load_mr(2, 0xDEADBEEFu);
    const struct payload_result res =
        payload_roundtrip(child, 0u, 1u, LABEL_ODDT);
    const int rejected = payload_tag_e(res.send_tag_raw) == 1u &&
                         payload_err_defined(res.send_error_raw);
    const int bounded = payload_tag_t(res.child_tag_raw) <= 1u;
    ITEST_CHECK_MSG(
        rejected || bounded,
        "odd t=1: kernel neither rejected the malformed message nor bounded "
        "the transfer to the declared typed section (spec p.51)");
}

/* ------------------------------------------------------------------ */
/* Case 10: c_bit_regeneration — SPEC-MANDATED (3 variants)             */
/* ------------------------------------------------------------------ */

/* Spec p.51: "Upon message sending, the C bits are completely ignored.
 * The kernel will, however, ensure that the MRs on the receiver side will
 * have the C bits set properly." Receiver items must therefore carry C=1
 * for all but the last item and C=0 for the last, regardless of the
 * sender's C bits; the kernel must parse the typed section bounded by t,
 * ignoring the sender's C bits. Each variant sends two map items (t=4)
 * with different sender C bits; all must yield receiver C bits (1,0). */
static void run_c_bit_variant(unsigned c_first, unsigned c_last)
{
    const struct L4_map_item item =
        L4_map_item(test_fpage(), (unsigned)src_buf);
    unsigned words[2];
    memcpy(words, &item, sizeof(words));
    unsigned w[4];
    w[0] = (words[0] & ~1u) | c_first;
    w[1] = words[1];
    w[2] = (words[0] & ~1u) | c_last;
    w[3] = words[1];
    L4_load_mrs(1, 4, w);
    const struct payload_result res =
        payload_roundtrip(child, 0u, 4u, LABEL_CBIT);
    ITEST_CHECK_MSG(payload_tag_e(res.send_tag_raw) == 0u,
                    "c-bit: send returned E=1");
    ITEST_CHECK_MSG(payload_tag_e(res.child_tag_raw) == 0u,
                    "c-bit: receiver got E=1");
    ITEST_CHECK_MSG(
        payload_tag_t(res.child_tag_raw) == 4u,
        "c-bit: receiver tag t != 4 (parsing must be bounded by t, spec p.51)");
    ITEST_CHECK_MSG(payload_item_c(res.child_mr[0]) == 1u,
                    "c-bit: receiver first item C bit != 1 (kernel must "
                    "regenerate C bits, spec p.51)");
    ITEST_CHECK_MSG(payload_item_c(res.child_mr[2]) == 0u,
                    "c-bit: receiver last item C bit != 0 (spec p.51)");
    ITEST_CHECK_MSG(
        (res.child_mr[0] & ~1u) == (w[0] & ~1u) && res.child_mr[1] == w[1] &&
            (res.child_mr[2] & ~1u) == (w[2] & ~1u) && res.child_mr[3] == w[3],
        "c-bit: item words not delivered intact");
}

static void case_c_bit_correct(void)
{
    /* Variant A: sender C bits already correct (1,0) — control. The
     * current kernel copies descriptor words verbatim, so this variant
     * PASSes today; variants B and C expose the missing regeneration. */
    run_c_bit_variant(1u, 0u);
}

static void case_c_bit_all_clear(void)
{
    /* Variant B: all sender C bits clear (0,0). Spec p.51 requires the
     * receiver to see (1,0) — the current kernel delivers (0,0) verbatim. */
    run_c_bit_variant(0u, 0u);
}

static void case_c_bit_last_set(void)
{
    /* Variant C: sender C bit set on the last item (1,1). Spec p.51
     * requires the receiver to see (1,0) — the current kernel delivers
     * (1,1) verbatim. */
    run_c_bit_variant(1u, 1u);

    /* The child served all 9 messages and returned; collect its completion
     * message and delete it so the framework's leak check stays clean. */
    const int code = itest_thread_join(1);
    ITEST_CHECK_MSG(code == 0, "c-bit: child exit code != 0");
    ITEST_CHECK_MSG(itest_thread_delete(1),
                    "c-bit: thread-control delete failed");
}

void itest_suite_main(void)
{
    /* Fill in the spec-table words that need runtime addresses. Message
     * order must match the send order of the cases above. */
    const L4_acceptor_t map_acc = L4_map_grant_items(test_fpage());
    specs[0].br0 = map_acc.raw;       /* case 1 */
    specs[1].br2 = (unsigned)rcv_buf; /* case 2 */
    specs[2].br2 = (unsigned)rcv_buf; /* case 3 */
    specs[3].br0 = map_acc.raw;       /* case 8a */
    specs[4].br0 = map_acc.raw;       /* case 8b */
    specs[5].br0 = map_acc.raw;       /* case 9 */
    specs[6].br0 = map_acc.raw;       /* case 10a */
    specs[7].br0 = map_acc.raw;       /* case 10b */
    specs[8].br0 = map_acc.raw;       /* case 10c */

    child = itest_thread_spawn(1, payctl_child_fn, (void *)L4_my_global_id());
    if (child == L4_NILTHREAD)
    {
        static const struct itest_case fail[] = {
            {"spawn", payload_spawn_failed_case},
        };
        itest_run("itest_payctl", fail, 1);
    }
    static const struct itest_case cases[] = {
        {"map_item_valid", case_map_item_valid},
        {"string_item_valid", case_string_item_valid},
        {"string_item_not_accepted", case_string_item_not_accepted},
        {"mr_file_boundary_16", case_mr_file_boundary_16},
        {"mr_file_boundary_17", case_mr_file_boundary_17},
        {"odd_t", case_odd_t},
        {"c_bit_correct", case_c_bit_correct},
        {"c_bit_all_clear", case_c_bit_all_clear},
        {"c_bit_last_set", case_c_bit_last_set},
    };
    itest_run("itest_payctl", cases, sizeof(cases) / sizeof(cases[0]));
}
