/*
 * Integration test for the kernel's IPC syscall (kern/syscall/ipc.c).
 *
 * Verifies:
 * - ping_pong:           untyped message words and the message tag are
 *                        transferred correctly between two threads in both
 *                        directions, and the receiver learns the sender's
 *                        id (copy_payload()).
 * - nonexistent_partner: IPC to/from a nonexistent thread fails
 *                        immediately with L4_ipc_error_nonexistent_partner.
 * - term_write_retries_zero / term_write_zero_bounded: the itest
 *                        framework's term-service client
 *                        (tests/framework/itest.c) yields and retries
 *                        transient 0-byte TERM_WRITE replies (TX FIFO
 *                        full) instead of giving up, bounded by the
 *                        time-based retry budget of include/term.h --
 *                        regression test for the UART byte-loss bug
 *                        (issue #54). Runs against a mock term server
 *                        because the real pl011 never replies 0 on the
 *                        rp2040js emulator (its UART drains instantly).
 */

#include "itest.h"
#include <l4/ipc.h>
#include <stddef.h>
#include <string.h>
#include <term.h>

#define LABEL_PING 0x100u
#define LABEL_PONG 0x101u

static volatile unsigned child_got_ping;
static volatile unsigned child_error;

static void ping_child_fn(void *arg)
{
    const L4_thread_id parent = (L4_thread_id)arg;
    L4_thread_id from;
    const L4_msg_tag_t tag =
        L4_ipc(L4_NILTHREAD, parent, L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(tag))
    {
        child_error = 1;
        return;
    }
    if (tag.label != LABEL_PING)
    {
        child_error = 2;
        return;
    }
    if (tag.u != 1)
    {
        child_error = 3;
        return;
    }
    unsigned v = 0;
    L4_store_mr(1, &v);
    if (v != 41)
    {
        child_error = 4;
        return;
    }
    /* Same address space => the kernel hands us the sender's local id
     * (its UTCB address); resolve it to the global id. */
    if (L4_global_id_of(from) != parent)
    {
        child_error = 5;
        return;
    }
    child_got_ping = 1;

    /* Reply with label PONG and payload v + 1. */
    L4_set_msg_tag(
        (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = LABEL_PONG});
    L4_load_mr(1, v + 1);
    const L4_msg_tag_t send_tag =
        L4_ipc(parent, L4_NILTHREAD, L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(send_tag))
    {
        child_error = 6;
        return;
    }
}

static void case_ping_pong(void)
{
    child_got_ping = 0;
    child_error = 0;
    const L4_thread_id parent = L4_my_global_id();
    const L4_thread_id child =
        itest_thread_spawn(1, ping_child_fn, (void *)parent);
    ITEST_CHECK_MSG(child != L4_NILTHREAD, "spawn failed");
    if (child == L4_NILTHREAD)
        return;

    /* Send the ping and wait for the pong in one IPC call. */
    L4_set_msg_tag(
        (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = LABEL_PING});
    L4_load_mr(1, 41);
    L4_thread_id from;
    const L4_msg_tag_t tag =
        L4_ipc(child, child, L4_timeouts(L4_never, L4_never), &from);
    ITEST_CHECK_MSG(!L4_ipc_failed(tag), "ping/pong IPC failed");
    ITEST_CHECK_MSG(tag.label == LABEL_PONG, "wrong reply label");
    ITEST_CHECK_MSG(tag.u == 1, "wrong reply word count");
    unsigned v = 0;
    L4_store_mr(1, &v);
    ITEST_CHECK_MSG(v == 42, "wrong reply payload");
    ITEST_CHECK_MSG(L4_global_id_of(from) == child, "wrong reply sender");

    const int code = itest_thread_join(1);
    ITEST_CHECK_MSG(code == 0, "child exit code != 0");
    ITEST_CHECK_MSG(child_got_ping == 1, "child never received the ping");
    ITEST_CHECK_MSG(child_error == 0, "child reported an error");
    ITEST_CHECK_MSG(itest_thread_delete(1), "thread-control delete failed");
}

static void case_nonexistent_partner(void)
{
    const L4_thread_id bogus =
        L4_global_id(L4_thread_no(L4_my_global_id()) + 0x200, 1);
    L4_thread_id from;

    /* Sending to a nonexistent thread must fail immediately. */
    L4_msg_tag_t tag =
        L4_ipc(bogus, L4_NILTHREAD, L4_timeouts(L4_never, L4_never), &from);
    ITEST_CHECK_MSG(L4_ipc_failed(tag),
                    "send to nonexistent partner did not fail");
    unsigned err = L4_error_code();
    ITEST_CHECK_MSG(((err >> 1) & 7) == L4_ipc_error_nonexistent_partner,
                    "wrong send error code");

    /* Receiving from a nonexistent thread must fail immediately. */
    tag = L4_ipc(L4_NILTHREAD, bogus, L4_timeouts(L4_never, L4_never), &from);
    ITEST_CHECK_MSG(L4_ipc_failed(tag),
                    "recv from nonexistent partner did not fail");
    err = L4_error_code();
    ITEST_CHECK_MSG(((err >> 1) & 7) == L4_ipc_error_nonexistent_partner,
                    "wrong recv error code");
}

/* ------------------------------------------------------------------------- */
/* Term-service client retry (regression test for issue #54)                 */
/* ------------------------------------------------------------------------- */

/* Mock term server: speaks the include/term.h TERM_WRITE protocol like
 * pl011, but replies with a scripted number of leading 0-byte replies
 * before accepting writes. This exercises the client-side retry policy
 * of itest_term_write_to() (tests/framework/itest.c) without real UART
 * backpressure -- the real pl011 never replies 0 on the rp2040js
 * emulator, whose UART drains instantly, so the retry path is otherwise
 * untestable there. On hardware the same 0-byte replies occur whenever
 * output is emitted faster than 115200 baud drains the TX FIFO. */

#define LABEL_TERM_STOP 0x102u

struct mock_term_state
{
    L4_thread_id parent;
    unsigned zero_replies; /* reply 0 to the first N TERM_WRITE requests */
    volatile unsigned requests;
    volatile unsigned last_length;
    volatile unsigned error;
    volatile unsigned stopped;
    volatile unsigned char received[128];
};

static struct mock_term_state mock_term;

static void mock_term_fn(void *arg)
{
    struct mock_term_state *const st = arg;
    static unsigned char buf[128];
    while (1)
    {
        /* Post a string-item acceptor like pl011 does; without one the
         * kernel rejects the client's TERM_WRITE string item with
         * message_overflow. */
        const struct L4_simple_string_item acceptor = {
            .c = 0,
            .type = L4_data_type_string_item,
            .compound = 0,
            .length = sizeof buf,
            .ptr = (unsigned)buf,
        };
        L4_load_br(0, L4_string_items_acceptor.raw);
        L4_load_br_string_item(1, &acceptor);
        L4_thread_id from;
        const L4_msg_tag_t tag = L4_ipc(L4_NILTHREAD, st->parent,
                                        L4_timeouts(L4_never, L4_never), &from);
        if (L4_ipc_failed(tag))
        {
            st->error = 1;
            return;
        }
        if (tag.label == LABEL_TERM_STOP)
        {
            st->stopped = 1;
            return;
        }
        if (tag.label != TERM_WRITE)
        {
            st->error = 2;
            return;
        }
        struct L4_simple_string_item item;
        L4_store_string_item(TERM_WRITE_BUF, &item);
        if (item.length > sizeof buf)
        {
            st->error = 3;
            return;
        }
        ++st->requests;
        st->last_length = item.length;
        memcpy((void *)st->received, buf, item.length);
        const unsigned written =
            st->requests <= st->zero_replies ? 0 : item.length;
        L4_set_msg_tag((L4_msg_tag_t){
            .u = 1, .t = 0, .flags = 0, .label = TERM_WRITE_RET});
        L4_load_mr(TERM_WRITE_RET_SIZE, written);
        const L4_msg_tag_t reply = L4_ipc(
            st->parent, L4_NILTHREAD, L4_timeouts(L4_never, L4_never), &from);
        if (L4_ipc_failed(reply))
        {
            st->error = 4;
            return;
        }
    }
}

static void mock_term_reset(unsigned zero_replies)
{
    mock_term.parent = L4_my_global_id();
    mock_term.zero_replies = zero_replies;
    mock_term.requests = 0;
    mock_term.last_length = 0;
    mock_term.error = 0;
    mock_term.stopped = 0;
}

static void mock_term_stop(L4_thread_id mock)
{
    L4_set_msg_tag(
        (L4_msg_tag_t){.u = 0, .t = 0, .flags = 0, .label = LABEL_TERM_STOP});
    L4_thread_id from;
    L4_ipc(mock, L4_NILTHREAD, L4_timeouts(L4_never, L4_zero_time), &from);
}

static void case_term_write_retries_zero(void)
{
    mock_term_reset(2);
    const L4_thread_id child = itest_thread_spawn(1, mock_term_fn, &mock_term);
    ITEST_CHECK_MSG(child != L4_NILTHREAD, "spawn failed");
    if (child == L4_NILTHREAD)
        return;

    static const char payload[] = "term client must retry 0-byte replies";
    const bool ok = itest_term_write_to(child, payload, sizeof payload - 1);
    ITEST_CHECK_MSG(ok, "write failed despite transient 0-byte replies");

    mock_term_stop(child);
    const int code = itest_thread_join(1);
    ITEST_CHECK_MSG(code == 0, "mock exit code != 0");
    ITEST_CHECK_MSG(itest_thread_delete(1), "thread delete failed");

    ITEST_CHECK_MSG(mock_term.error == 0, "mock reported an error");
    ITEST_CHECK_MSG(mock_term.stopped == 1, "mock never received STOP");
    /* Two scripted 0-byte replies plus the successful write: the client
     * must have retried instead of giving up on the first 0. */
    ITEST_CHECK_MSG(mock_term.requests == 3,
                    "client did not retry the 0-byte replies");
    ITEST_CHECK_MSG(mock_term.last_length == sizeof payload - 1,
                    "wrong write length at the mock");
    ITEST_CHECK_MSG(memcmp((const void *)mock_term.received, payload,
                           sizeof payload - 1) == 0,
                    "payload corrupted on the way to the mock");
}

static void case_term_write_zero_bounded(void)
{
    mock_term_reset(~0u); /* always reply 0 */
    const L4_thread_id child = itest_thread_spawn(1, mock_term_fn, &mock_term);
    ITEST_CHECK_MSG(child != L4_NILTHREAD, "spawn failed");
    if (child == L4_NILTHREAD)
        return;

    static const char payload[] = "bounded";
    const unsigned long t0 = itest_clock();
    const bool ok = itest_term_write_to(child, payload, sizeof payload - 1);
    const unsigned long elapsed = itest_clock() - t0;
    ITEST_CHECK_MSG(!ok, "write to an always-0 server should fail");

    mock_term_stop(child);
    const int code = itest_thread_join(1);
    ITEST_CHECK_MSG(code == 0, "mock exit code != 0");
    ITEST_CHECK_MSG(itest_thread_delete(1), "thread delete failed");

    ITEST_CHECK_MSG(mock_term.error == 0, "mock reported an error");
    /* The client must retry (more than one request) but give up when the
     * retry budget of include/term.h is exhausted instead of retrying
     * forever. Both bounds are verified: the count cap still limits the
     * request count, and the time window bounds the elapsed ticks. The
     * time slack covers one retry iteration's granularity -- a single
     * deferred-IPC round trip costs several emulator ticks, so the window
     * check can overshoot by one iteration. */
    ITEST_CHECK_MSG(mock_term.requests > 1,
                    "client gave up on the first 0-byte reply");
    ITEST_CHECK_MSG(mock_term.requests <= TERM_WRITE_ZERO_RETRY_LIMIT + 1,
                    "client did not stop at the retry count cap");
    ITEST_CHECK_MSG(elapsed <= TERM_WRITE_RETRY_WINDOW_TICKS + 16,
                    "client did not stop at the retry time budget");
}

void itest_suite_main(void)
{
    static const struct itest_case cases[] = {
        {"ping_pong", case_ping_pong},
        {"nonexistent_partner", case_nonexistent_partner},
        {"term_write_retries_zero", case_term_write_retries_zero},
        {"term_write_zero_bounded", case_term_write_zero_bounded},
    };
    itest_run("itest_ipc", cases, sizeof(cases) / sizeof(cases[0]));
}
