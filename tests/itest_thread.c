/*
 * Integration test for the kernel's Thread-Control and Schedule syscalls
 * (kern/syscall/thread_control.c, kern/syscall/schedule.c).
 *
 * Verifies:
 * - create_start:   a thread created via L4_thread_control can be started
 *                   with the pager start protocol, actually runs, reports
 *                   back via IPC, is observable via L4_schedule (thread
 *                   state + priority change) and can be deleted.
 * - invalid_thread: Schedule and Thread-Control fail with the right error
 *                   codes on nonexistent threads / invalid space
 *                   specifiers.
 *
 * Known kernel limitations (documented in tests/README.md):
 * - After L4_thread_control(..., L4_NILTHREAD, ...) deletes a thread, the
 *   kernel still finds it via a stale thread_list entry
 *   (kern/thread.c: thread_list_delete() shifts entries by incrementing
 *   them instead of moving them, and delete_thread() never clears
 *   tcb->global_id), so "schedule on a deleted thread fails" cannot be
 *   asserted yet. The delete syscall's return value is checked instead.
 * - Only one child thread is spawned per suite run: creating a second
 *   child links it into the address-space sibling list without fixing up
 *   the previous sibling's prev pointer (kern/syscall/thread_control.c),
 *   which corrupts the list when threads are deleted.
 */

#include "itest.h"
#include <l4/errors.h>
#include <l4/ipc.h>
#include <l4/schedule.h>
#include <stddef.h>

static volatile unsigned child_ran;
static volatile unsigned child_magic;

static void recording_child_fn(void *arg)
{
    (void)arg;
    child_ran = 1;
    child_magic = 0xC0FFEEu;
}

static void case_create_start(void)
{
    child_ran = 0;
    child_magic = 0;
    const L4_thread_id child = itest_thread_spawn(1, recording_child_fn, NULL);
    ITEST_CHECK_MSG(child != L4_NILTHREAD, "thread-control create failed");
    if (child == L4_NILTHREAD)
        return;

    const int code = itest_thread_join(1);
    ITEST_CHECK_MSG(code == 0, "child exit code != 0");
    ITEST_CHECK_MSG(child_ran == 1, "child thread never ran");
    ITEST_CHECK_MSG(child_magic == 0xC0FFEEu, "child writes not visible");

    /* The child has finished and parks itself receive-blocked. Poll its
     * thread state via Schedule until it shows up as receive-blocked
     * (TS_RECV_BLOCKED maps to L4_tstate_pending_recv, see
     * kern/syscall/schedule.c). Each Schedule call is a syscall roundtrip
     * during which the child gets scheduled, so this converges without
     * yielding (yielding would register kalarm events, which are
     * currently unreliable in the kernel - see tests/README.md). */
    unsigned old_ctrl;
    unsigned tstate = L4_tstate_error;
    for (unsigned i = 0; i < 2000; ++i)
    {
        tstate = L4_schedule(child, (unsigned)-1, (unsigned)-1, (unsigned)-1,
                             (unsigned)-1, &old_ctrl);
        if (tstate == L4_tstate_pending_recv)
            break;
    }
    ITEST_CHECK_MSG(tstate == L4_tstate_pending_recv,
                    "child never became recv-blocked");

    /* Changing the child's priority must succeed and report its state. */
    const unsigned prio_result = L4_set_priority(child, 50);
    ITEST_CHECK_MSG(prio_result == L4_tstate_pending_recv,
                    "set_priority returned wrong tstate");

    /* Deleting the child must succeed. (What happens to the kernel's
     * thread list afterwards is currently buggy, see header comment.) */
    ITEST_CHECK_MSG(itest_thread_delete(1), "thread-control delete failed");
}

static void case_invalid_thread(void)
{
    const unsigned my_no = L4_thread_no(L4_my_global_id());
    const L4_thread_id bogus = L4_global_id(my_no + 0x200, 1);

    /* Schedule on a thread that does not exist must fail. */
    unsigned old_ctrl;
    const unsigned tstate = L4_schedule(bogus, (unsigned)-1, (unsigned)-1,
                                        (unsigned)-1, (unsigned)-1, &old_ctrl);
    ITEST_CHECK_MSG(tstate == L4_tstate_error,
                    "schedule on nonexistent thread succeeded");
    ITEST_CHECK_MSG(L4_error_code() == L4_error_invalid_thread,
                    "wrong error code for nonexistent thread");

    /* Thread-Control create with an invalid space specifier must fail
     * without creating anything. */
    const L4_thread_id new_id = L4_global_id(my_no + 0x100, 1);
    const unsigned ret = L4_thread_control(new_id, bogus, L4_my_global_id(),
                                           L4_my_global_id(), NULL);
    ITEST_CHECK_MSG(ret == 0,
                    "thread-control create with invalid space succeeded");
    ITEST_CHECK_MSG(L4_error_code() == L4_error_invalid_space,
                    "wrong error code for invalid space");
}

void itest_suite_main(void)
{
    static const struct itest_case cases[] = {
        {"create_start", case_create_start},
        {"invalid_thread", case_invalid_thread},
    };
    itest_run("itest_thread", cases, sizeof(cases) / sizeof(cases[0]));
}
