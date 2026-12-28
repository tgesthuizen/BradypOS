#ifndef BRADYPOS_PAYLOAD_COMMON_H
#define BRADYPOS_PAYLOAD_COMMON_H

/*
 * Shared helpers for the IPC payload test binaries (tests/itest_p*.c).
 *
 * Each payload binary spawns ONE child thread (framework slot 1); parent and
 * child are threads of the same binary, so they share all globals (BradypOS
 * is a single-address-space OS). The parent crafts raw MR words + message
 * tag and shoots them through kernel-mediated IPC (L4_ipc); the child
 * receives and reports back what the kernel actually delivered.
 *
 * SYNCHRONIZATION — READ THIS BEFORE CHANGING THE PROTOCOL.
 *
 * The BradypOS kernel schedules FULLY COOPERATIVELY: the systick ISR
 * (kern/kalarm.c, __isr_systick) only advances the clock and processes
 * kalarm events, it never reschedules; request_reschedule() is only called
 * from syscall entry and kalarm events. A thread that busy-spins without
 * issuing syscalls therefore starves the ENTIRE machine (verified
 * empirically: a spinning child produced zero UART output and exhausted
 * the runner's instruction budget). Consequently this protocol uses NO
 * busy-waiting and NO shared-memory handshake flags: every wait is a
 * blocking L4_ipc with L4_never timeouts (which register no kalarm event,
 * see set_thread_timeout() in kern/syscall/ipc.c).
 *
 * Message flow is a strict request-response alternation per message i:
 *
 *   parent: craft mr[1..u+t] + tag
 *           L4_ipc(child, NILTHREAD)      send-only; rendezvouses with the
 *                                          child's recv; copy_payload() runs
 *           save send tag + error word
 *           L4_ipc(NILTHREAD, child)      recv-only; collects the reply
 *           read reply words mr[1..8]
 *   child:  set own br[0..2] from the spec table (acceptor + rcv string
 *           descriptor), clear rcv_buf
 *           L4_ipc(NILTHREAD, parent)     recv-only; blocks until the parent
 *                                          sends message i
 *           observe tag/error/mr[1..4]/br[0]/rcv_buf
 *           craft reply: tag u=8 t=0 label=PAYLOAD_REPLY_LABEL,
 *           mr[1..8] = observations
 *           L4_ipc(parent, NILTHREAD)     send-only reply
 *
 * Why this cannot desync or deadlock:
 * - Every parent send is matched by exactly one child recv and vice versa;
 *   each side blocks until the rendezvous, so the pairs strictly alternate.
 * - The kernel reads the receiver's acceptor (br[0..]) only inside
 *   copy_payload(), which runs at the rendezvous — i.e. strictly after the
 *   child blocked in its recv, which is strictly after it loaded br[] from
 *   the spec table. Either arrival order is therefore safe.
 * - On a copy_payload() error the kernel wakes BOTH threads with E=1 (see
 *   ipc_send()/ipc_recv() in kern/syscall/ipc.c); the child still records
 *   its observations and sends its reply, and the parent still collects it,
 *   so error messages do not desynchronize the alternation.
 * - The reply itself is untyped (u=8, t=0), so it only exercises the
 *   well-tested untyped copy path and can never fail on its own.
 * - The parent uses send-only and recv-only IPCs (never a combined
 *   send+recv), so a failed send phase cannot skip a needed recv phase.
 *
 * Hang scope (verified from the kernel sources): copy_payload() runs on the
 * KERNEL thread (softirq_svc -> syscall_ipc). An infinite loop or a panic
 * there wedges the WHOLE machine, not just one thread -- the kernel thread
 * never yields and nothing preempts it. The host runner detects this as a
 * missing ITEST-DONE report (exit 2). (Before the typed-item rework in
 * kern/syscall/ipc.c the kernel silently skipped unknown item types and
 * panicked on compound strings; it now rejects malformed or unsupported
 * items with a clean IPC error instead.)
 *
 * All expectations asserted by the payload binaries are derived from the
 * L4 X.2 specification (docs/l4-x2-r7.pdf), NOT from current kernel
 * behavior; each case cites the spec page/section next to its assertions
 * and is marked SPEC-MANDATED or SPEC-SILENT (see tests/README.md).
 */

#include "itest.h"
#include <l4/ipc.h>
#include <l4/space.h>
#include <string.h>

/* Label of the child's observation reply. Must differ from
 * ITEST_LABEL_THREAD_DONE (0xD0E, framework/itest.c) and from all
 * message labels used by the suites (0x201..0x20B). */
#define PAYLOAD_REPLY_LABEL 0x9A17u

/* Per-message receiver configuration, consumed by the child thread.
 * The parent does not use this table; it crafts its own mr[]/tag. */
struct payload_msg_spec
{
    unsigned br0;          /* acceptor word for the child's BR0 */
    unsigned br1;          /* BR1: rcv string descriptor word 0 (0 if unused) */
    unsigned br2;          /* BR2: rcv string descriptor word 1 = buffer ptr */
    unsigned expected_len; /* expected string length; 0 = no string expected */
    unsigned br3;          /* BR3..BR6: further rcv string descriptor pairs
                            * (0 if unused) -- only needed by messages with
                            * more than one string item (itest_payctl's
                            * string_items_br_exhausted case) */
    unsigned br4;
    unsigned br5;
    unsigned br6;
};

/* What the parent observed for one request-response roundtrip. */
struct payload_result
{
    unsigned send_tag_raw;    /* parent MR0 after the send-only IPC */
    unsigned send_error_raw;  /* parent TCR error word after the send */
    unsigned reply_tag_raw;   /* parent MR0 after collecting the reply */
    unsigned child_tag_raw;   /* child MR0 after its recv (reply mr[1]) */
    unsigned child_error_raw; /* child TCR error word   (reply mr[2]) */
    unsigned child_mr[4];     /* child MR1..MR4         (reply mr[3..6]) */
    unsigned child_br0_after; /* child BR0 after recv   (reply mr[7], OOB
                                 sentinel) */
    unsigned bytes_match;     /* rcv_buf == expected    (reply mr[8]) */
};

/* --- spec p.67-68 error word helpers (TCR: p bit 0, e bits 3:1) ----------- */

static inline unsigned payload_err_e(unsigned error_raw)
{
    return (error_raw >> 1) & 7u;
}

/* "defined error code": spec p.67-68 lists e=1..7; e=0 is not an error. */
static inline int payload_err_defined(unsigned error_raw)
{
    const unsigned e = payload_err_e(error_raw);
    return e >= 1u && e <= 7u;
}

/* --- msg tag word helpers (L4_msg_tag_t: u bits 5:0, t bits 11:6,
 *       flags bits 15:12 with E = bit 15, label bits 31:16) ---------------- */

static inline unsigned payload_tag_u(unsigned raw) { return raw & 0x3Fu; }
static inline unsigned payload_tag_t(unsigned raw)
{
    return (raw >> 6) & 0x3Fu;
}
static inline unsigned payload_tag_label(unsigned raw) { return raw >> 16; }

/* E flag in MR0 (spec p.67: "If set (E = 1) IPC failed"). */
static inline unsigned payload_tag_e(unsigned raw) { return (raw >> 15) & 1u; }

/* C bit of a typed-item descriptor word (spec p.51: lowermost bit). */
static inline unsigned payload_item_c(unsigned word0) { return word0 & 1u; }

/* --- parent side ---------------------------------------------------------- */

/* Performs one request-response roundtrip. The caller must have crafted
 * mr[1..u+t] already; this helper sets the tag (mr[0]), sends, collects the
 * child's observation reply and returns everything the parent saw.
 *
 * Blocks forever (L4_never) if the kernel hangs inside copy_payload() —
 * that is the intended behavior for the hang-inducing cases: the host
 * runner then reports the suite as missing (exit 2). */
static inline struct payload_result
payload_roundtrip(L4_thread_id child, unsigned u, unsigned t, unsigned label)
{
    struct payload_result res;
    L4_set_msg_tag((L4_msg_tag_t){.u = u, .t = t, .flags = 0, .label = label});
    L4_thread_id from;
    const L4_msg_tag_t send_tag =
        L4_ipc(child, L4_NILTHREAD, L4_timeouts(L4_never, L4_never), &from);
    res.send_tag_raw = send_tag.raw;
    res.send_error_raw = L4_error_code();
    const L4_msg_tag_t reply_tag =
        L4_ipc(L4_NILTHREAD, child, L4_timeouts(L4_never, L4_never), &from);
    res.reply_tag_raw = reply_tag.raw;
    unsigned w[8];
    L4_store_mrs(1, 8, w);
    res.child_tag_raw = w[0];
    res.child_error_raw = w[1];
    res.child_mr[0] = w[2];
    res.child_mr[1] = w[3];
    res.child_mr[2] = w[4];
    res.child_mr[3] = w[5];
    res.child_br0_after = w[6];
    res.bytes_match = w[7];
    /* Protocol sanity: the reply must carry our reply label, otherwise the
     * request-response alternation desynchronized (e.g. the recv picked up
     * a different message from the child). */
    ITEST_CHECK_MSG(payload_tag_label(res.reply_tag_raw) == PAYLOAD_REPLY_LABEL,
                    "payload protocol desync: bad reply label");
    ITEST_CHECK_MSG(payload_tag_e(res.reply_tag_raw) == 0u,
                    "payload protocol desync: reply IPC failed");
    return res;
}

/* --- child side ----------------------------------------------------------- */

/* Serves `count` messages per the spec table: for each message, load the
 * acceptor + rcv string descriptor into BR0..BR2, clear the receive buffer,
 * receive, record what the kernel delivered, and send it back to the parent
 * as 8 untyped reply words. Returns after the last message (the framework
 * then reports thread completion to the parent via itest_thread_join). */
static inline void payload_child_serve(const struct payload_msg_spec *specs,
                                       unsigned count, L4_thread_id parent,
                                       unsigned char *rcv_buf,
                                       unsigned rcv_buf_size,
                                       const unsigned char *expected)
{
    for (unsigned i = 0; i < count; ++i)
    {
        L4_load_br(0, specs[i].br0);
        L4_load_br(1, specs[i].br1);
        L4_load_br(2, specs[i].br2);
        L4_load_br(3, specs[i].br3);
        L4_load_br(4, specs[i].br4);
        L4_load_br(5, specs[i].br5);
        L4_load_br(6, specs[i].br6);
        memset(rcv_buf, 0, rcv_buf_size);
        L4_thread_id from;
        const L4_msg_tag_t tag = L4_ipc(L4_NILTHREAD, parent,
                                        L4_timeouts(L4_never, L4_never), &from);
        /* Observe BEFORE crafting the reply: the reply overwrites mr[1..8]. */
        const unsigned tag_raw = tag.raw;
        const unsigned error_raw = L4_error_code();
        unsigned mr[4];
        L4_store_mrs(1, 4, mr);
        unsigned br0_after = 0;
        L4_store_br(0, &br0_after);
        unsigned bytes_match = 0;
        if (specs[i].expected_len != 0)
            bytes_match =
                (memcmp(rcv_buf, expected, specs[i].expected_len) == 0) ? 1u
                                                                        : 0u;
        unsigned w[8] = {tag_raw, error_raw, mr[0],     mr[1],
                         mr[2],   mr[3],     br0_after, bytes_match};
        L4_set_msg_tag((L4_msg_tag_t){
            .u = 8, .t = 0, .flags = 0, .label = PAYLOAD_REPLY_LABEL});
        L4_load_mrs(1, 8, w);
        L4_ipc(parent, L4_NILTHREAD, L4_timeouts(L4_never, L4_never), &from);
    }
}

/* Case function for the spawn-failure path: if the suite's single child
 * thread could not be created, run a one-case suite reporting the failure
 * instead of sending to L4_NILTHREAD. Usage in itest_suite_main():
 *   child = itest_thread_spawn(1, child_fn, (void *)L4_my_global_id());
 *   if (child == L4_NILTHREAD) {
 *       static const struct itest_case fail[] = {{"spawn",
 * payload_spawn_failed_case}}; itest_run(SUITE, fail, 1);
 *   }
 *   itest_run(SUITE, cases, count);
 */
static inline void payload_spawn_failed_case(void)
{
    ITEST_CHECK_MSG(0, "payload suite: child thread spawn failed");
}

#endif
