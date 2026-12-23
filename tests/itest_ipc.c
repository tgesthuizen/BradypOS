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
 */

#include "itest.h"
#include <l4/ipc.h>
#include <stddef.h>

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

void itest_suite_main(void)
{
    static const struct itest_case cases[] = {
        {"ping_pong", case_ping_pong},
        {"nonexistent_partner", case_nonexistent_partner},
    };
    itest_run("itest_ipc", cases, sizeof(cases) / sizeof(cases[0]));
}
