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
 *   10d c_bit_string_item       SPEC-MANDATED  (p.51 C bits, string items)
 *   13  string_items_br_exhausted  SPEC-MANDATED  (p.68 e=4, BR file bound)
 *   14  string_scatter_buffer_unsupported  SPEC-SILENT (scatter buffers)
 *   12a atomic_malformed_item   SPEC-MANDATED  (§5.2/§5.3 side effects
 *                                               only on delivery; issue #51)
 *   12b atomic_budget_item      SPEC-MANDATED  (same, budget variant)
 *
 * One child thread receives all 12 messages of cases 1..14 (see
 * payload_common.h for the blocking request-response protocol); cases
 * 12a/12b build their own child in a fresh address space (same
 * construction as itest_mpu's pager_resolve_* cases) because a same-AS
 * map is a spec no-op and cannot exercise address-space side effects.
 * All 14 cases PASS on the current kernel: the MR-file boundary (8a)
 * and odd-t (9) messages are rejected with E=1 + message overflow since
 * the copy_payload bounds fix (kern/syscall/ipc.c), the C-bit
 * regeneration cases comply (map/grant and string items alike), string
 * items with any cacheability hint are delivered, compound strings are
 * gathered, ctrl-xfer items are accepted iff c=1 (mask=0) and reserved
 * types are rejected, and multi-item sends are atomic on hard
 * errors since the copy_payload two-phase delivery fix (issue #51).
 * None of these cases hangs the current kernel.
 *
 * NOTE on the suite name: binary names must be at most 15 characters —
 * the romfs driver (lib/romfs/romfs.c) reads only the first 16 bytes of
 * each filename, so longer names cannot be opened and root silently skips
 * their /etc/inittab spawn (see tests/README.md).
 */

#include "payload_common.h"
#include <l4/kip.h>

#define LABEL_MAP 0x201u
#define LABEL_STR 0x202u
#define LABEL_STRNOACC 0x203u
#define LABEL_BOUNDS 0x204u
#define LABEL_ODDT 0x205u
#define LABEL_CBIT 0x206u
#define LABEL_ATOMIC_SETUP 0x20Cu
#define LABEL_ATOMIC_PROBE 0x20Du
#define LABEL_ATOMIC_VERIFY 0x20Eu

#define PAYCTL_SENDS 12

static const unsigned char expected_string[] =
    "BradypOS-payload"; /* 17 bytes incl. NUL; only the first 16 are compared */
static unsigned char src_buf[64] = "BradypOS-payload";
static unsigned char rcv_buf[64];
/* Additional receive buffers for case 13 (string_items_br_exhausted):
 * the message carries four string items and the receiver provides three
 * buffer descriptors, each pointing at a distinct buffer. */
static unsigned char rcv_buf2[64];
static unsigned char rcv_buf3[64];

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
    /* 9: case 10d c_bit_string_item — s=1 + 64-byte rcv buffer (br2
     * filled below); the map item in the same message is a same-AS
     * no-op, so no recv window is needed */
    {1, (64u << 10), 0, 16},
    /* 10: case 13 string_items_br_exhausted — s=1 with THREE buffer
     * descriptors (br1..br6, ptrs filled below); the message carries
     * FOUR string items. expected_len=4: the first item's 4 bytes
     * ("Brad") must NOT arrive (failed sends are atomic) */
    {1, (64u << 10), 0, 4, (64u << 10), 0, (64u << 10), 0},
    /* 11: case 14 string_scatter_buffer_unsupported — s=1, buffer
     * descriptor with the compound (scatter) bit 9 set; br2 filled
     * below */
    {1, ((64u << 10) | (1u << 9)), 0, 16},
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
}

/* ------------------------------------------------------------------ */
/* Case 10d: c_bit_string_item — C-bit regeneration on string items    */
/* ------------------------------------------------------------------ */
static void case_c_bit_string_item(void)
{
    /* Spec p.51: the kernel regenerates the receiver-side C bits for
     * ALL typed items, not just map/grant items. A string item followed
     * by a map item (t=4, sender C bits (1,1)) must arrive with C bits
     * (1,0): the string item is not last, the map item is. The map item
     * is a same-AS no-op (spec §5.2) but is still delivered. */
    const struct L4_map_item item =
        L4_map_item(test_fpage(), (unsigned)src_buf);
    unsigned words[2];
    memcpy(words, &item, sizeof(words));
    L4_load_mr(1, (16u << 10) | 1u); /* string item, sender C=1 */
    L4_load_mr(2, (unsigned)src_buf);
    L4_load_mr(3, words[0] | 1u); /* map item, sender C=1 */
    L4_load_mr(4, words[1]);
    const struct payload_result res =
        payload_roundtrip(child, 0u, 4u, LABEL_CBIT);
    ITEST_CHECK_MSG(payload_tag_e(res.send_tag_raw) == 0u,
                    "c-bit-string: send returned E=1");
    ITEST_CHECK_MSG(payload_tag_e(res.child_tag_raw) == 0u,
                    "c-bit-string: receiver got E=1");
    ITEST_CHECK_MSG(payload_tag_t(res.child_tag_raw) == 4u,
                    "c-bit-string: receiver tag t != 4");
    ITEST_CHECK_MSG(payload_item_c(res.child_mr[0]) == 1u,
                    "c-bit-string: string item C bit != 1 (not last, spec "
                    "p.51)");
    ITEST_CHECK_MSG(res.child_mr[1] == (unsigned)rcv_buf,
                    "c-bit-string: string item does not point at the rcv "
                    "buffer");
    ITEST_CHECK_MSG(res.bytes_match == 1u,
                    "c-bit-string: string bytes not delivered");
    ITEST_CHECK_MSG(payload_item_c(res.child_mr[2]) == 0u,
                    "c-bit-string: map item C bit != 0 (last item, spec "
                    "p.51)");
    ITEST_CHECK_MSG((res.child_mr[2] & ~1u) == (words[0] & ~1u) &&
                        res.child_mr[3] == words[1],
                    "c-bit-string: map item words not delivered intact");
}

/* ------------------------------------------------------------------ */
/* Case 13: string_items_br_exhausted — BR file bound                   */
/* ------------------------------------------------------------------ */
static void case_string_items_br_exhausted(void)
{
    /* Four string items (t=8) but the receiver provided only THREE
     * buffer string descriptors (BR1..BR6; BR0 is the acceptor and the
     * BR file has L4_BR_COUNT=8 words, include/l4/utcb.h). The fourth
     * item has no buffer descriptor left: message overflow (spec p.68
     * e=4 "not enough buffer string items are present"), and nothing
     * may be delivered (a failed send is atomic). Without the kernel's
     * BR bounds check the fourth item would read br[7] and br[8] —
     * br[8] lies past the BR file (out-of-bounds read). */
    for (unsigned i = 0; i < 4; ++i)
    {
        L4_load_mr(1 + 2 * i, 4u << 10); /* length 4, hh=00, C=0 */
        L4_load_mr(2 + 2 * i, (unsigned)(src_buf + 4 * i));
    }
    const struct payload_result res =
        payload_roundtrip(child, 0u, 8u, LABEL_STR);
    ITEST_CHECK_MSG(payload_tag_e(res.send_tag_raw) == 1u,
                    "br-exhausted: send did not fail (spec p.68 e=4)");
    ITEST_CHECK_MSG(payload_err_e(res.send_error_raw) == 4u,
                    "br-exhausted: sender error code != 4 (spec p.68)");
    ITEST_CHECK_MSG(payload_tag_e(res.child_tag_raw) == 1u,
                    "br-exhausted: receiver did not get E=1");
    ITEST_CHECK_MSG(payload_err_defined(res.child_error_raw),
                    "br-exhausted: undefined receiver error code");
    ITEST_CHECK_MSG(res.bytes_match == 0u,
                    "br-exhausted: first string item was delivered despite "
                    "the failed send (atomicity)");
}

/* ------------------------------------------------------------------ */
/* Case 14: string_scatter_buffer_unsupported                          */
/* ------------------------------------------------------------------ */
static void case_string_scatter_buffer_unsupported(void)
{
    /* The receiver's buffer string descriptor has the compound bit
     * (bit 9) set — a scatter buffer (compound receiver string item,
     * spec §5.5). Scatter buffers are not implemented (SPEC-SILENT);
     * asserted: the IPC terminates with E=1 + a defined error code
     * instead of panicking, and nothing is delivered. */
    L4_load_mr(1, 16u << 10); /* simple 16-byte string item */
    L4_load_mr(2, (unsigned)src_buf);
    const struct payload_result res =
        payload_roundtrip(child, 0u, 2u, LABEL_STR);
    ITEST_CHECK_MSG(payload_tag_e(res.send_tag_raw) == 1u,
                    "scatter-buffer: send did not fail — unsupported "
                    "receiver buffer must be rejected cleanly (SPEC-SILENT)");
    ITEST_CHECK_MSG(payload_err_defined(res.send_error_raw),
                    "scatter-buffer: undefined sender error code");
    ITEST_CHECK_MSG(payload_tag_e(res.child_tag_raw) == 1u,
                    "scatter-buffer: receiver did not get E=1");
    ITEST_CHECK_MSG(payload_err_defined(res.child_error_raw),
                    "scatter-buffer: undefined receiver error code");
    ITEST_CHECK_MSG(res.bytes_match == 0u,
                    "scatter-buffer: bytes were delivered");

    /* The child served all twelve messages and returned; collect its
     * completion message and delete it so the framework's leak check
     * stays clean. */
    const int code = itest_thread_join(1);
    ITEST_CHECK_MSG(code == 0, "payctl: child exit code != 0");
    ITEST_CHECK_MSG(itest_thread_delete(1),
                    "payctl: thread-control delete failed");
}

/* ------------------------------------------------------------------ */
/* Cases 12a/12b: multi-item IPC is atomic on hard errors (issue #51)  */
/* ------------------------------------------------------------------ */

/* A message whose first typed item is a valid map item and whose second
 * item hits a hard error (malformed fpage, or MPU region budget
 * exhausted) must fail WITHOUT side effects: the valid first item must
 * not be applied to the receiver's address space (L4 X.2 §5.2/§5.3 side
 * effects happen on delivery; a failed send delivers nothing).
 *
 * These cases need a receiver in a DIFFERENT address space than the
 * sender (a same-AS map is a spec no-op, §5.2), so -- like itest_mpu's
 * pager_resolve_* cases -- they build a child in a fresh AS via
 * thread_control create-unassigned + space_control (the kernel's
 * self-service case for unprivileged pagers) + map items through the
 * pager-message path. The fresh AS then holds exactly 5 mappings (KIP +
 * UTCB area from space_control, stack + code + result from the setup
 * message), leaving 3 of the 8 MPU region slots free.
 *
 * Verification has two layers:
 * - Region-budget probe (MPU-independent, authoritative): after the
 *   failed send, 3 further valid map items must be ACCEPTED (5 + 3 = 8
 *   fits the budget exactly). On a non-atomic kernel the failed send's
 *   valid items consumed region slots, so the probe overflows the
 *   budget and fails with E=1. This works with or without MPU
 *   enforcement because the kernel tracks mapping lists (and enforces
 *   the region budget) for every unprivileged address space.
 * - Access/fault behavior (MPU-enforcing targets only): the child is
 *   started and its first store targets the page the failed send's
 *   first item would have mapped. On an unchanged AS the store faults
 *   and the kernel sends a pagefault IPC to this suite (the pager) with
 *   MR1 = the target address and MR2 = the store's IP. Without MPU
 *   enforcement no fault occurs; the child then completes the store and
 *   sets a result marker, and the budget probe remains authoritative.
 *
 * Each page is 512-byte aligned so it forms exactly one naturally
 * aligned fpage/MPU region and lies inside this binary's segments, so
 * the suite holds rights on it and can map it into the child's AS. */
static unsigned char atom_utcb_page[512] __attribute__((aligned(512)));
static unsigned char atom_stack_page[512] __attribute__((aligned(512)));
static volatile unsigned atom_result_page[128] __attribute__((aligned(512)));
static unsigned char atom_target_page[512] __attribute__((aligned(512)));
static unsigned char atom_v1_page[512] __attribute__((aligned(512)));
static unsigned char atom_v2_page[512] __attribute__((aligned(512)));
static unsigned char atom_v3_page[512] __attribute__((aligned(512)));
/* Verification pages for case 12b: must be DISTINCT from the probe
 * pages -- re-mapping an identical fpage merges into the existing
 * entry (rights OR) instead of consuming a region slot, which would
 * mask a non-atomic kernel. */
static unsigned char atom_w1_page[512] __attribute__((aligned(512)));
static unsigned char atom_w2_page[512] __attribute__((aligned(512)));
static unsigned char atom_w3_page[512] __attribute__((aligned(512)));

/* KIP address, resolved once at suite start via SYS_KERNEL_INTERFACE
 * (space_control pins the KIP area to the kernel's own KIP fpage). */
static unsigned atom_kip_addr;

/* Finite relative IPC timeout of 200 systick ticks (same encoding as
 * itest_mpu/itest_kthread) so a missing pagefault fails the case
 * instead of hanging the suite. */
#define ATOMIC_IPC_TIMEOUT ((L4_time_t){.m = 1000, .e = 1, .point = 0})

/* Thread number for the fresh-AS child: own number + 3 framework
 * strides, outside the framework's slots (1..2). */
#define ATOMIC_THREAD_SLOT 3u

/* Naked entry stub for the fresh-AS child, aligned so it sits at the
 * start of its own 512-byte code page. Pure asm: no globals, no calls,
 * no literal pool, so the whole stub stays inside that page.
 *
 * Stack layout prepared by the parent at mr[2] (SP after the exception
 * return, see pager_start_thread in kern/syscall/ipc.c):
 *   [SP+0]  probe target address  -> r0
 *   [SP+4]  result page address    -> r1
 *
 * The store at atom_probe_store_ip is the probe access: it faults iff
 * the target page is unmapped in the child's AS (MPU-enforcing targets)
 * -- i.e. iff the failed send did NOT apply its valid first item. The
 * result marker is written only when the store completed. */
asm(".global atom_probe_store_ip\n\t");

__attribute__((naked, aligned(512))) static void atom_child_entry(void)
{
    asm volatile("pop {r0, r1}\n\t" /* r0 = target, r1 = result page */
                 "atom_probe_store_ip:\n\t"
                 "str r0, [r0]\n\t" /* probe store; faults iff unmapped */
                 "movs r2, #1\n\t"
                 "str r2, [r1]\n\t" /* result[0] = 1: store completed */
                 "b .\n\t");        /* park; the parent deletes us */
}

extern char atom_probe_store_ip[];

static void atom_delete_child(L4_thread_id child)
{
    L4_thread_control(child, L4_NILTHREAD, L4_NILTHREAD, L4_NILTHREAD,
                      (void *)-1);
}

/* Send `count` map items (two MR words each) to the fresh-AS child
 * through the pager-message path (the child is TS_ACTIVE with this
 * suite as its pager, so the kernel delivers the message and applies
 * the items to the child's AS). Returns the sender-side MR0 tag; on
 * E=1 the TCR error word is read via L4_error_code(). */
static L4_msg_tag_t atom_send_items(L4_thread_id child,
                                    const struct L4_map_item *items,
                                    unsigned count, unsigned label)
{
    L4_set_msg_tag(
        (L4_msg_tag_t){.u = 0, .t = 2 * count, .flags = 0, .label = label});
    for (unsigned i = 0; i < count; ++i)
        L4_load_map_item(1 + 2 * i, &items[i]);
    L4_thread_id from;
    return L4_ipc(child, L4_NILTHREAD, L4_timeouts(L4_zero_time, L4_zero_time),
                  &from);
}

/* Create a child thread in a FRESH address space with this suite as
 * pager and scheduler, and map its stack, code and result pages into
 * that AS. On failure returns L4_NILTHREAD, sets *stage to a static
 * diagnostic string and *err to the L4 error code. */
static L4_thread_id atom_spawn_child(const char **stage, unsigned *err)
{
    const L4_thread_id my_id = L4_my_global_id();
    const L4_thread_id child_id = L4_global_id(
        L4_thread_no(my_id) + ITEST_THREAD_NO_STRIDE * ATOMIC_THREAD_SLOT, 1);
    const unsigned child_utcb = (unsigned)atom_utcb_page;

    /* Create the thread UNASSIGNED (dest == space_specifier): no address
     * space yet, TS_INACTIVE. Us as scheduler and pager. */
    if (L4_thread_control(child_id, child_id, my_id, my_id,
                          (void *)child_utcb) != 1)
    {
        *stage = "atomic: thread_control create failed";
        *err = L4_error_code();
        return L4_NILTHREAD;
    }

    /* Assign a first address space: the kernel maps the pinned KIP
     * fpage (ro) and the UTCB area (fixed rw) into it and activates the
     * thread. The UTCB area lies inside memory this suite holds R|W on. */
    const L4_fpage_t kip_area =
        L4_fpage_add_rights(L4_fpage_log2(atom_kip_addr, 10), L4_readable);
    const L4_fpage_t utcb_area = L4_fpage_add_rights(
        L4_fpage_log2(child_utcb, 9), L4_readable | L4_writable);
    unsigned old_control = 0;
    if (L4_space_control(child_id, 0, kip_area, utcb_area, L4_NILTHREAD,
                         &old_control) == 0)
    {
        *stage = "atomic: space_control failed";
        *err = L4_error_code();
        atom_delete_child(child_id);
        return L4_NILTHREAD;
    }

    /* Map the stack page (rw), the code page (r+x) and the result page
     * (rw) into the child's AS through the pager-message path. The
     * kernel-initialized acceptor (complete address space) accepts
     * them. After this the child's AS holds exactly 5 mappings. */
    const unsigned code_base = (unsigned)&atom_child_entry & ~0x1FFu;
    const struct L4_map_item items[3] = {
        L4_map_item(
            L4_fpage_add_rights(L4_fpage_log2((unsigned)atom_stack_page, 9),
                                L4_readable | L4_writable),
            (unsigned)atom_stack_page),
        L4_map_item(L4_fpage_add_rights(L4_fpage_log2(code_base, 9),
                                        L4_readable | L4_executable),
                    code_base),
        L4_map_item(
            L4_fpage_add_rights(L4_fpage_log2((unsigned)atom_result_page, 9),
                                L4_readable | L4_writable),
            (unsigned)atom_result_page),
    };
    if (L4_ipc_failed(atom_send_items(child_id, items, 3, LABEL_ATOMIC_SETUP)))
    {
        *stage = "atomic: setup map-item message failed";
        *err = L4_error_code();
        atom_delete_child(child_id);
        return L4_NILTHREAD;
    }
    return child_id;
}

/* Start the child via the pager start protocol (u=2, t=0, label=0,
 * flags=0): mr[1] = entry, mr[2] = SP. The exception frame is placed
 * below mr[2]; after the exception return SP == mr[2], where the stub
 * pops its arguments. */
static int atom_start_child(L4_thread_id child)
{
    unsigned *const top =
        (unsigned *)(atom_stack_page + sizeof atom_stack_page);
    unsigned *const sp = top - 4;
    sp[0] = (unsigned)atom_target_page; /* r0: probe target address */
    sp[1] = (unsigned)atom_result_page; /* r1: result page address */
    sp[2] = 0;
    sp[3] = 0;
    L4_set_msg_tag((L4_msg_tag_t){.u = 2, .t = 0, .flags = 0, .label = 0});
    L4_load_mr(1, (unsigned)&atom_child_entry);
    L4_load_mr(2, (unsigned)sp);
    L4_thread_id from;
    return !L4_ipc_failed(L4_ipc(
        child, L4_NILTHREAD, L4_timeouts(L4_zero_time, L4_zero_time), &from));
}

/* Case 12a: valid first item + malformed second item. The second item's
 * snd fpage encodes size_log2 = 32 (> 31), a hard error (malformed
 * fpage). The send must fail with E=1 + e=4 (message overflow) and must
 * not apply the valid first item to the receiver's AS. */
static void case_atomic_malformed_item(void)
{
    atom_result_page[0] = 0;
    const char *stage = NULL;
    unsigned err = 0;
    const L4_thread_id child = atom_spawn_child(&stage, &err);
    if (child == L4_NILTHREAD)
    {
        itest_print_line(stage);
        itest_print_hex_line("atomic-malformed: error ", err);
        ITEST_CHECK_MSG(false, "atomic-malformed: child setup failed");
        return;
    }

    /* Probe message: item 1 is a valid map of the target page (rw;
     * would become the 6th of 8 region slots), item 2 is malformed
     * (size_log2 = 32 > 31). */
    const struct L4_map_item probe[2] = {
        L4_map_item(
            L4_fpage_add_rights(L4_fpage_log2((unsigned)atom_target_page, 9),
                                L4_readable | L4_writable),
            (unsigned)atom_target_page),
        L4_map_item(
            L4_fpage_add_rights(L4_fpage_log2((unsigned)atom_target_page, 32),
                                L4_readable),
            (unsigned)atom_target_page),
    };
    const L4_msg_tag_t probe_tag =
        atom_send_items(child, probe, 2, LABEL_ATOMIC_PROBE);
    ITEST_CHECK_MSG(L4_ipc_failed(probe_tag),
                    "atomic-malformed: send with malformed second item "
                    "not rejected");
    ITEST_CHECK_MSG(payload_err_e(L4_error_code()) == 4u,
                    "atomic-malformed: sender error code != 4 (message "
                    "overflow)");

    /* Verification 1 (region-budget probe, MPU-independent): the
     * receiver AS must still hold exactly 5 mappings, so 3 further
     * valid map items (filling the budget to exactly 8) must be
     * accepted. On a non-atomic kernel the probe's valid first item
     * consumed a slot and the third verification item overflows the
     * budget => E=1. */
    const struct L4_map_item verify[3] = {
        L4_map_item(
            L4_fpage_add_rights(L4_fpage_log2((unsigned)atom_v1_page, 9),
                                L4_readable | L4_writable),
            (unsigned)atom_v1_page),
        L4_map_item(
            L4_fpage_add_rights(L4_fpage_log2((unsigned)atom_v2_page, 9),
                                L4_readable | L4_writable),
            (unsigned)atom_v2_page),
        L4_map_item(
            L4_fpage_add_rights(L4_fpage_log2((unsigned)atom_v3_page, 9),
                                L4_readable | L4_writable),
            (unsigned)atom_v3_page),
    };
    const L4_msg_tag_t verify_tag =
        atom_send_items(child, verify, 3, LABEL_ATOMIC_VERIFY);
    ITEST_CHECK_MSG(!L4_ipc_failed(verify_tag),
                    "atomic-malformed: receiver AS changed by the failed "
                    "send (region slot consumed by the valid first item)");

    /* Verification 2 (access/fault behavior, MPU-enforcing targets):
     * the child's first store targets the page the failed send's first
     * item would have mapped. On an unchanged AS it faults and the
     * kernel sends a pagefault IPC to this suite (the pager). Without
     * MPU enforcement no fault occurs and the child sets the result
     * marker instead; verification 1 remains authoritative then. */
    if (!atom_start_child(child))
    {
        ITEST_CHECK_MSG(false, "atomic-malformed: start message failed");
        atom_delete_child(child);
        return;
    }
    L4_thread_id from;
    const L4_msg_tag_t tag =
        L4_ipc(L4_NILTHREAD, child,
               L4_timeouts(L4_zero_time, ATOMIC_IPC_TIMEOUT), &from);
    if (!L4_ipc_failed(tag) && L4_is_pagefault_tag(tag))
    {
        /* The store faulted: the target page is NOT mapped in the
         * child's AS -- the failed send applied nothing. */
        unsigned addr = 0;
        unsigned ip = 0;
        L4_store_mr(1, &addr);
        L4_store_mr(2, &ip);
        ITEST_CHECK_MSG(addr == (unsigned)atom_target_page,
                        "atomic-malformed: pagefault address != probe "
                        "target");
        ITEST_CHECK_MSG(ip == (unsigned)atom_probe_store_ip,
                        "atomic-malformed: pagefault IP != probe store");
        ITEST_CHECK_MSG(L4_PAGEFAULT_REASON(tag) == L4_writable,
                        "atomic-malformed: pagefault reason != write");
    }
    else if (L4_ipc_failed(tag) && atom_result_page[0] == 1u)
    {
        /* No pagefault IPC and the store completed: either the target
         * has no MPU enforcement (verification 1 is authoritative) or
         * the target was mapped after all (non-atomic kernel -- then
         * verification 1 already failed). */
        ITEST_CHECK_MSG(!L4_ipc_failed(verify_tag),
                        "atomic-malformed: probe store completed -- the "
                        "failed send mapped the target page");
    }
    else
    {
        ITEST_CHECK_MSG(false, "atomic-malformed: child neither faulted nor "
                               "completed the probe store");
    }
    atom_delete_child(child);
}

/* Case 12b: valid items + region-budget exhaustion. Four valid map
 * items are sent to a fresh AS holding 5 mappings: the first three fit
 * (5 + 3 = 8 = budget), the fourth exhausts the MPU region budget -- a
 * hard error. The send must fail atomically: none of the first three
 * items may be applied. Verified by sending three fresh valid items,
 * which must be accepted (AS still at 5 mappings; on a non-atomic
 * kernel the AS is full at 8 and the first verification item
 * overflows the budget). */
static void case_atomic_budget_item(void)
{
    const char *stage = NULL;
    unsigned err = 0;
    const L4_thread_id child = atom_spawn_child(&stage, &err);
    if (child == L4_NILTHREAD)
    {
        itest_print_line(stage);
        itest_print_hex_line("atomic-budget: error ", err);
        ITEST_CHECK_MSG(false, "atomic-budget: child setup failed");
        return;
    }

    const struct L4_map_item probe[4] = {
        L4_map_item(
            L4_fpage_add_rights(L4_fpage_log2((unsigned)atom_v1_page, 9),
                                L4_readable | L4_writable),
            (unsigned)atom_v1_page),
        L4_map_item(
            L4_fpage_add_rights(L4_fpage_log2((unsigned)atom_v2_page, 9),
                                L4_readable | L4_writable),
            (unsigned)atom_v2_page),
        L4_map_item(
            L4_fpage_add_rights(L4_fpage_log2((unsigned)atom_v3_page, 9),
                                L4_readable | L4_writable),
            (unsigned)atom_v3_page),
        L4_map_item(
            L4_fpage_add_rights(L4_fpage_log2((unsigned)atom_target_page, 9),
                                L4_readable | L4_writable),
            (unsigned)atom_target_page),
    };
    const L4_msg_tag_t probe_tag =
        atom_send_items(child, probe, 4, LABEL_ATOMIC_PROBE);
    ITEST_CHECK_MSG(L4_ipc_failed(probe_tag),
                    "atomic-budget: send overflowing the region budget "
                    "not rejected");
    ITEST_CHECK_MSG(payload_err_e(L4_error_code()) == 4u,
                    "atomic-budget: sender error code != 4 (message "
                    "overflow)");

    /* Verification (region-budget probe): the failed send must have
     * applied nothing, so three fresh valid items (which fit exactly
     * into the remaining 3 region slots) must be accepted now. On a
     * non-atomic kernel the first three probe items were already
     * applied by the failed send (AS full at 8) and the first
     * verification item overflows the budget => E=1. The verification
     * items use fresh pages: re-mapping an identical fpage would merge
     * into the existing entry (rights OR) instead of consuming a
     * region slot and could not detect the side effect. */
    const struct L4_map_item verify[3] = {
        L4_map_item(
            L4_fpage_add_rights(L4_fpage_log2((unsigned)atom_w1_page, 9),
                                L4_readable | L4_writable),
            (unsigned)atom_w1_page),
        L4_map_item(
            L4_fpage_add_rights(L4_fpage_log2((unsigned)atom_w2_page, 9),
                                L4_readable | L4_writable),
            (unsigned)atom_w2_page),
        L4_map_item(
            L4_fpage_add_rights(L4_fpage_log2((unsigned)atom_w3_page, 9),
                                L4_readable | L4_writable),
            (unsigned)atom_w3_page),
    };
    const L4_msg_tag_t verify_tag =
        atom_send_items(child, verify, 3, LABEL_ATOMIC_VERIFY);
    ITEST_CHECK_MSG(!L4_ipc_failed(verify_tag),
                    "atomic-budget: receiver AS changed by the failed "
                    "send (region slots consumed by the valid items)");
    atom_delete_child(child);
}

void itest_suite_main(void)
{
    atom_kip_addr = (unsigned)L4_kernel_interface(NULL, NULL, NULL);

    /* Fill in the spec-table words that need runtime addresses. Message
     * order must match the send order of the cases above. */
    const L4_acceptor_t map_acc = L4_map_grant_items(test_fpage());
    specs[0].br0 = map_acc.raw;         /* case 1 */
    specs[1].br2 = (unsigned)rcv_buf;   /* case 2 */
    specs[2].br2 = (unsigned)rcv_buf;   /* case 3 */
    specs[3].br0 = map_acc.raw;         /* case 8a */
    specs[4].br0 = map_acc.raw;         /* case 8b */
    specs[5].br0 = map_acc.raw;         /* case 9 */
    specs[6].br0 = map_acc.raw;         /* case 10a */
    specs[7].br0 = map_acc.raw;         /* case 10b */
    specs[8].br0 = map_acc.raw;         /* case 10c */
    specs[9].br2 = (unsigned)rcv_buf;   /* case 10d */
    specs[10].br2 = (unsigned)rcv_buf;  /* case 13, buffer 1 */
    specs[10].br4 = (unsigned)rcv_buf2; /* case 13, buffer 2 */
    specs[10].br6 = (unsigned)rcv_buf3; /* case 13, buffer 3 */
    specs[11].br2 = (unsigned)rcv_buf;  /* case 14 */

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
        {"c_bit_string_item", case_c_bit_string_item},
        {"string_items_br_exhausted", case_string_items_br_exhausted},
        {"string_scatter_buffer_unsupported",
         case_string_scatter_buffer_unsupported},
        {"atomic_malformed_item", case_atomic_malformed_item},
        {"atomic_budget_item", case_atomic_budget_item},
    };
    itest_run("itest_payctl", cases, sizeof(cases) / sizeof(cases[0]));
}
