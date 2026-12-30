/*
 * Integration test suite "itest_kthread" -- regression tests for the kernel
 * thread-list / thread-control fixes on branch tests/kern-regression.
 *
 * Each case targets a specific kernel bug that is fixed on this branch and
 * must PASS here; on the unfixed kernel the cases fail with wrong results,
 * a hang or a kernel crash (fail-before verification is done separately):
 *
 * - insert_order (kern/thread.c thread_list_find): the old binary search
 *   returned wrong insertion points for mid-list inserts, leaving
 *   thread_list unsorted; find_thread_by_global_id() then fails to find
 *   EXISTING threads and IPC partner resolution reports
 *   ipc_partner_nonexistent. The case spawns children and raw filler
 *   threads in an order that makes the old search mis-insert (verified by
 *   simulating the old search over 49 plausible boot-time thread lists:
 *   the slot2 child insert lands one slot too early on every one of them,
 *   and one of the children becomes unfindable while the suite main stays
 *   findable, so the failure is a clean wrong result, not a hang), then
 *   verifies both children are still reachable via a direct IPC ping by
 *   global id. Also covers the reverse spawn order and a
 *   spawn-join-delete-spawn cycle.
 * - delete_middle (kern/thread.c thread_list_delete): the old delete
 *   incremented the TCB indices of the successor entries instead of
 *   shifting them left, corrupting the list on every mid-list delete. The
 *   case deletes the slot1 child (mid-list) while slot2 is alive and
 *   verifies slot2 is still pingable by its global id and that a freshly
 *   re-spawned child can be pinged too.
 * - sibling_unlink (kern/syscall/thread_control.c create path
 *   prev_sibling fixup): a new thread is linked into the address-space
 *   sibling list after the space specifier without updating the old
 *   successor's prev_sibling, so deleting the first-spawned child first
 *   unlinks it through the stale pointer and drops the second child from
 *   the forward sibling list. The case deletes slot1 first, waits until
 *   slot2 is verifiably send-blocked (L4_schedule reports
 *   L4_tstate_pending_send), then recv-blocks from L4_ANYLOCALTHREAD:
 *   the anylocal partner search walks the sibling list and must find
 *   slot2's pending send. A global-id ping would not exercise the sibling
 *   list, and letting slot2 send after the parent recv-blocks would
 *   complete through slot2's send path instead -- both are avoided.
 * - as_move_relink, sibling_recycle, sibling_head_delete (Gitea issue
 *   #48, kern/thread.c delete_thread/create_thread, kern/memory.c
 *   create_as, kern/syscall/thread_control.c modify path): the AS
 *   sibling list was not maintained on thread delete / AS move --
 *   as->first_thread went stale when the head was deleted, create_thread
 *   left recycled TCBs with stale sibling pointers that delete_thread
 *   then walked, and the modify path moved the AS reference without
 *   relinking the thread into the new AS's list. as_move_relink
 *   verifies both halves of the AS move: the moved thread must be
 *   linked into the NEW AS's list (probed from our AS) and unlinked
 *   from the OLD AS's list (probed by running the old AS's owner
 *   inside the old AS). All three cases probe
 *   through L4_ANYLOCALTHREAD partner resolution, the only
 *   userspace-observable operation that walks the sibling list (see the
 *   section comment above the cases for the full description and the
 *   fail-before modes).
 * - tcb_exhaustion (kern/syscall/thread_control.c create path): the old
 *   code did not check create_thread()'s NULL return and dereferenced NULL
 *   once all 16 TCB slots were used. The case raw-creates threads with
 *   space_specifier == dest (which bypasses the UTCB fpage check, see
 *   syscall_thread_control_create) until one fails, requires return 0 with
 *   L4_error_no_memory, verifies the kernel is still alive (clock
 *   advances), then deletes all created threads and verifies they are
 *   really gone.
 * - create_delete_churn (kern/syscall/thread_control.c sibling-list
 *   prev_sibling fixup + thread_list_delete): spawn/join/delete children
 *   in several orders (single, both alive, delete-middle-first, direct
 *   delete of a receive-blocked child, re-spawn of the same id) and verify
 *   after each sequence that surviving threads are still reachable via IPC
 *   ping and that L4_schedule reports sensible thread states.
 * - hardfault_kill (kern/thread.c delete_thread current_thread_idx
 *   detach): a child that faults must be killed by the kernel's HardFault
 *   handler without wedging the scheduler. EMULATOR LIMITATION (researched
 *   against the rp2040js 1.4.4 sources used by
 *   tests/emulator/run-integration-tests.ts): the rp2040js Cortex-M0+ core
 *   never raises HardFault -- exceptionEntry() is only invoked for NMI,
 *   SVCall, PendSV, SysTick and IRQs; UDF/BKPT instructions are routed to
 *   the emulator's onBreak hook and execution continues, unimplemented
 *   opcodes only produce a log warning, and writes to the boot ROM region
 *   (address < 16 KiB) silently succeed into the emulated ROM array
 *   (rp2040.js writeUint32). No userspace fault trigger exists in this
 *   emulator, so the case executes a single UDF (once -- the host runner
 *   aborts after 50 breakpoint hits), detects that the child survived, and
 *   passes with a skip note. The kill path (poll L4_schedule until the
 *   child is gone, then verify liveness) is fully implemented and activates
 *   automatically on any emulator/hardware that does raise HardFault.
 *   The ROM-write trigger from the task description is deliberately NOT
 *   attempted: in rp2040js it cannot fault and would only corrupt the
 *   emulated boot ROM.
 * - space_control_kthread (kern/syscall/space_control.c kernel-thread
 *   guard): the old code looked the space specifier up purely by global
 *   id, so a KERNEL THREAD (thread number below L4_USER_THREAD_START,
 *   as == NULL) could be named as the target -- on the privileged path
 *   that ran create_as() on the kernel thread and did sibling-list
 *   surgery on a thread with no address space (undefined state), and
 *   on the unprivileged path it mis-reported the attempt as
 *   L4_error_no_privilege. The case attempts space_control on both
 *   boot-time kernel-thread ids (the kernel thread and the idle
 *   thread) and expects L4_error_invalid_space, then verifies the
 *   kernel is unaffected (clock advances, a child can still be
 *   spawned, pinged and retired). Root itself is user-numbered
 *   (thread no == L4_USER_THREAD_START) and assigns itself an AS at
 *   boot through this same syscall, so it must keep working -- every
 *   suite in the distribution depends on that boot path.
 * - stack_canary (issue #59, kern/stack_canary.c + kern/start.s +
 *   kern/systhread.c): the kernel fills both kernel stacks (512-byte exception
 *   stack region, 1024-byte kernel thread stack) with a canary
 *   pattern at boot and scans them on every systick, publishing
 *   the high-water marks in the KIP (include/l4/kip.h). The case reads
 *   the marks via L4_kernel_interface(), drives deferred syscalls with an
 *   echo-child ping round trip, waits a few ticks and re-reads: both
 *   marks must be non-zero (without the canary the KIP words stay 0 and
 *   the case FAILs -- fail-before verified against a kernel built
 *   without kern/stack_canary.c), must not decrease, and must stay below
 *   the 90% panic threshold (reaching the checks at all proves no
 *   false-positive panic on a normal boot/load).
 *
 * Framework notes:
 * - Children run an "echo loop": they block receiving from the parent and
 *   answer LABEL_PING with LABEL_PONG (payload+1) until they receive
 *   LABEL_STOP, then return (which makes the framework send its completion
 *   message). A child that has already returned parks receive-blocked from
 *   ITSELF (framework park_forever) and can no longer be pinged by the
 *   parent -- which is why all pings happen while children service their
 *   echo loop, before they are stopped/joined.
 * - itest_thread_join() blocks with an L4_never timeout and cannot be used
 *   for a child that the kernel killed (it never sends its completion
 *   message). join_child_bounded() below implements the same protocol with
 *   a finite receive timeout so nothing can wedge the suite.
 * - After a kernel-side kill the framework's slot state still shows the
 *   child as running and itest_thread_delete() would fail (the thread is
 *   gone). The hardfault_kill kill path therefore re-creates the same
 *   global id with a raw create (space == dest) so that
 *   itest_thread_delete() can retire the slot.
 * - All IPC uses finite relative timeouts (200 systick ticks, see
 *   IPC_TIMEOUT) so a broken kernel fails a check instead of hanging the
 *   suite; on the fixed kernel every rendezvous completes within a few
 *   context switches, far below the timeout.
 */

#include "itest.h"
#include <l4/errors.h>
#include <l4/ipc.h>
#include <l4/kip.h>
#include <l4/schedule.h>
#include <l4/space.h>
#include <l4/thread.h>
#include <l4/time.h>
#include <stddef.h>
#include <string.h>

/* Message labels for the echo protocol between the suite main and its
 * children. Must not collide with the framework's completion label
 * (LABEL_THREAD_DONE) or the term/service protocol labels. */
#define LABEL_PING 0xE1u
#define LABEL_PONG 0xE2u
#define LABEL_STOP 0xE3u

/* Must match ITEST_LABEL_THREAD_DONE in tests/framework/itest.c -- the
 * label children use for their completion message to the parent. */
#define LABEL_THREAD_DONE 0xD0Eu

/* Finite relative IPC timeout of 200 systick ticks. The kernel converts a
 * relative L4_time_t to ticks as (m << e) / 10 (kern/syscall/ipc.c,
 * set_thread_timeout), so m=1000, e=1 yields (1000 << 1) / 10 = 200 ticks.
 * L4_never (raw 0) parks forever (no kalarm event is registered).
 * L4_zero_time polls: the phase completes immediately or fails immediately
 * with a timeout error (set_thread_timeout() compares the raw encoding --
 * L4_is_time_equal() cannot distinguish L4_never from a zero duration,
 * both adjust to value 0). The zero-timeout poll behavior itself is
 * covered by the itest_kipc zero_*_timeout_poll cases; every wait here
 * still uses a finite timeout.
 * 200 ticks is ~20 scheduler quanta (the kernel reschedules every 10
 * ticks) and orders of magnitude above the few context switches a
 * healthy ping round trip needs, but bounded so a broken kernel fails
 * the case instead of hanging the suite. */
#define IPC_TIMEOUT ((L4_time_t){.m = 1000, .e = 1, .point = 0})

/* Set by a child when its echo protocol fails; read by the suite main. */
static volatile unsigned child_ipc_error;
/* Set by the fault-trigger child before executing the trigger. */
static volatile unsigned fault_child_ran;

/* ------------------------------------------------------------------------- */
/* Echo child                                                                */
/* ------------------------------------------------------------------------- */

/* Child function: block receiving from the parent and answer pings until
 * told to stop. arg is the parent's global thread id. */
static void echo_child_fn(void *arg)
{
    const L4_thread_id parent = (L4_thread_id)arg;
    L4_thread_id from;
    while (1)
    {
        const L4_msg_tag_t tag = L4_ipc(
            L4_NILTHREAD, parent, L4_timeouts(L4_zero_time, L4_never), &from);
        if (L4_ipc_failed(tag))
        {
            child_ipc_error = 1;
            return;
        }
        if (tag.label == LABEL_STOP)
            return;
        if (tag.label != LABEL_PING || tag.u != 1)
        {
            child_ipc_error = 2;
            return;
        }
        unsigned v = 0;
        L4_store_mr(1, &v);
        L4_set_msg_tag(
            (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = LABEL_PONG});
        L4_load_mr(1, v + 1);
        const L4_msg_tag_t sent =
            L4_ipc(parent, L4_NILTHREAD, L4_timeouts(IPC_TIMEOUT, L4_zero_time),
                   &from);
        if (L4_ipc_failed(sent))
        {
            child_ipc_error = 3;
            return;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Announce child                                                            */
/* ------------------------------------------------------------------------- */

/* Child function: send one LABEL_PING message with a magic payload to the
 * parent and block in the send phase until the parent recv-blocks, then
 * park receive-blocked from itself. arg is the parent's global thread id.
 * Used to probe whether the child is still reachable through the
 * address-space sibling list (L4_ANYLOCALTHREAD partner resolution walks
 * the sibling list for send-blocked threads). */
static void announce_child_fn(void *arg)
{
    const L4_thread_id parent = (L4_thread_id)arg;
    L4_thread_id from;
    L4_set_msg_tag(
        (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = LABEL_PING});
    L4_load_mr(1, 0xA11u);
    L4_ipc(parent, L4_NILTHREAD, L4_timeouts(L4_never, L4_zero_time), &from);
    for (;;)
        L4_ipc(L4_NILTHREAD, L4_my_global_id(), L4_timeouts(L4_never, L4_never),
               &from);
}

/* ------------------------------------------------------------------------- */
/* Parent-side helpers                                                       */
/* ------------------------------------------------------------------------- */

/* Ping an echo child by its GLOBAL id: send LABEL_PING with `payload` and
 * receive the LABEL_PONG reply (payload+1) in one IPC call. Returns true
 * when the round trip succeeded with the expected label, word count,
 * payload and sender. All partner resolution goes through
 * find_thread_by_global_id() in the kernel, which is exactly the lookup
 * the thread_list bugs break. */
static bool ping_echo_child(L4_thread_id child, unsigned payload)
{
    L4_set_msg_tag(
        (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = LABEL_PING});
    L4_load_mr(1, payload);
    L4_thread_id from;
    const L4_msg_tag_t tag =
        L4_ipc(child, child, L4_timeouts(IPC_TIMEOUT, IPC_TIMEOUT), &from);
    if (L4_ipc_failed(tag))
        return false;
    if (tag.label != LABEL_PONG || tag.u != 1)
        return false;
    unsigned v = 0;
    L4_store_mr(1, &v);
    if (v != payload + 1)
        return false;
    /* Same address space: the kernel hands us the child's local id (its
     * UTCB address); resolve it back to the global id. */
    if (L4_global_id_of(from) != child)
        return false;
    return true;
}

/* Tell an echo child to leave its loop (it then returns, which makes the
 * framework send its completion message). */
static bool stop_echo_child(L4_thread_id child)
{
    L4_set_msg_tag(
        (L4_msg_tag_t){.u = 0, .t = 0, .flags = 0, .label = LABEL_STOP});
    L4_thread_id from;
    const L4_msg_tag_t tag = L4_ipc(
        child, L4_NILTHREAD, L4_timeouts(IPC_TIMEOUT, L4_zero_time), &from);
    return !L4_ipc_failed(tag);
}

/* Bounded variant of itest_thread_join(): receives the child's completion
 * message (label LABEL_THREAD_DONE, exit code in mr[1]) with a finite
 * timeout, so a child that never reports -- e.g. one the kernel killed --
 * cannot wedge the suite. Does not touch the framework's slot state;
 * always follow with itest_thread_delete(). Returns the exit code or -1. */
static int join_child_bounded(L4_thread_id child)
{
    L4_thread_id from;
    const L4_msg_tag_t tag = L4_ipc(
        L4_NILTHREAD, child, L4_timeouts(L4_zero_time, IPC_TIMEOUT), &from);
    if (L4_ipc_failed(tag) || tag.label != LABEL_THREAD_DONE || tag.u != 1)
        return -1;
    unsigned code = 0;
    L4_store_mr(1, &code);
    return (int)code;
}

/* Stop, join (bounded) and delete an echo child. Returns true when all
 * three steps succeeded. */
static bool cleanup_echo_child(unsigned slot, L4_thread_id child)
{
    bool ok = stop_echo_child(child);
    ok &= (join_child_bounded(child) == 0);
    ok &= itest_thread_delete(slot);
    return ok;
}

/* Poll L4_schedule (bounded) until the child shows as receive-blocked --
 * the state it is in while servicing its echo loop. Each poll is a syscall
 * roundtrip during which the child gets scheduled. */
static bool child_recv_blocked(L4_thread_id child)
{
    unsigned old_ctrl;
    for (unsigned i = 0; i < 500; ++i)
    {
        const unsigned st = L4_schedule(child, (unsigned)-1, (unsigned)-1,
                                        (unsigned)-1, (unsigned)-1, &old_ctrl);
        if (st == L4_tstate_pending_recv)
            return true;
        if (st == L4_tstate_error)
            return false;
    }
    return false;
}

/* Poll L4_schedule (bounded) until the child shows as send-blocked. Used
 * to guarantee a child is blocked in its send phase BEFORE the parent
 * issues an L4_ANYLOCALTHREAD receive -- otherwise the rendezvous would
 * complete through the child's send path (global-id lookup of the parent)
 * and never exercise the sibling-list walk the case targets. */
static bool child_send_blocked(L4_thread_id child)
{
    unsigned old_ctrl;
    for (unsigned i = 0; i < 500; ++i)
    {
        const unsigned st = L4_schedule(child, (unsigned)-1, (unsigned)-1,
                                        (unsigned)-1, (unsigned)-1, &old_ctrl);
        if (st == L4_tstate_pending_send)
            return true;
        if (st == L4_tstate_error)
            return false;
    }
    return false;
}

/* Spin (bounded) until the kernel system clock advances by at least one
 * systick tick. */
static bool clock_advances(void)
{
    const unsigned long t0 = itest_clock();
    unsigned long t1 = t0;
    for (unsigned long i = 0; i < 150000 && t1 == t0; ++i)
        t1 = itest_clock();
    return t1 != t0;
}

/* ------------------------------------------------------------------------- */
/* Raw thread helpers (no framework slot involved)                           */
/* ------------------------------------------------------------------------- */

/* Raw thread create with space_specifier == dest. In that case the
 * kernel's create path skips the UTCB fpage validation
 * (kern/syscall/thread_control.c: the fpage check only runs when the space
 * specifier names an existing thread), so the call only depends on free
 * TCB slots. The new thread stays TS_INACTIVE (no pager start message is
 * ever sent) and simply occupies a TCB slot and a thread_list entry --
 * which is exactly what is needed to shift the kernel's binary-search
 * midpoints. scheduler is the caller so that L4_schedule probes on the
 * thread pass the scheduler privilege check. Returns the new global id or
 * L4_NILTHREAD on failure. */
static L4_thread_id raw_create(unsigned thread_no)
{
    const L4_thread_id id = L4_global_id(thread_no, 1);
    const unsigned ret = L4_thread_control(id, id, L4_my_global_id(),
                                           L4_NILTHREAD, L4_my_utcb());
    return ret == 1 ? id : L4_NILTHREAD;
}

/* Delete a raw-created thread. */
static bool raw_delete(L4_thread_id id)
{
    return L4_thread_control(id, L4_NILTHREAD, L4_NILTHREAD, L4_NILTHREAD,
                             (void *)-1) == 1;
}

/* Probe whether the kernel can still find `id` via
 * find_thread_by_global_id(): L4_schedule on one of our raw threads
 * (scheduler == us, same address space) reports L4_tstate_inactive while
 * the thread exists and fails with L4_error_invalid_thread once it is gone
 * or unfindable. */
static bool raw_thread_findable(L4_thread_id id)
{
    unsigned old_ctrl;
    const unsigned st = L4_schedule(id, (unsigned)-1, (unsigned)-1,
                                    (unsigned)-1, (unsigned)-1, &old_ctrl);
    return st == L4_tstate_inactive;
}

/* ------------------------------------------------------------------------- */
/* Case: insert_order -- thread_list_find wrong insertion points             */
/* ------------------------------------------------------------------------- */

static void case_insert_order(void)
{
    const L4_thread_id me = L4_my_global_id();
    const unsigned my_no = L4_thread_no(me);

    /* Sub-scenario A: mid-list insert with search-shifting fillers.
     * Spawn slot1 (own+0x40), then two raw filler threads (own+0x100,
     * own+0x101), then slot2 (own+0x80), which must be inserted between
     * slot1 and the fillers. With the old thread_list_find the slot2
     * insert lands one slot too early on every plausible boot-time thread
     * list (simulated over 49 list variants), leaving thread_list
     * unsorted: one of the children becomes unfindable via
     * find_thread_by_global_id while the suite main stays findable, so the
     * ping below fails cleanly with a wrong result instead of hanging.
     * The fillers are best-effort: they only shift the kernel's search
     * midpoints, and images with a tighter TCB budget may not have room
     * for them -- the plain spawn order still runs then. */
    child_ipc_error = 0;
    const L4_thread_id c1 = itest_thread_spawn(1, echo_child_fn, (void *)me);
    ITEST_CHECK_MSG(c1 != L4_NILTHREAD, "insert_order: spawn slot1 failed");
    const L4_thread_id r0 = raw_create(my_no + 0x100);
    const L4_thread_id r1 = raw_create(my_no + 0x101);
    const L4_thread_id c2 = itest_thread_spawn(2, echo_child_fn, (void *)me);
    ITEST_CHECK_MSG(c2 != L4_NILTHREAD, "insert_order: spawn slot2 failed");

    if (c1 != L4_NILTHREAD)
        ITEST_CHECK_MSG(ping_echo_child(c1, 11),
                        "insert_order: ping slot1 failed");
    if (c2 != L4_NILTHREAD)
        ITEST_CHECK_MSG(ping_echo_child(c2, 22),
                        "insert_order: ping slot2 failed");
    ITEST_CHECK_MSG(child_ipc_error == 0, "insert_order: child protocol error");
    if (r0 != L4_NILTHREAD)
        ITEST_CHECK_MSG(raw_thread_findable(r0),
                        "insert_order: filler r0 unfindable");
    if (r1 != L4_NILTHREAD)
        ITEST_CHECK_MSG(raw_thread_findable(r1),
                        "insert_order: filler r1 unfindable");

    /* The suite main itself must still be able to do IPC and read the
     * clock -- its own lookups go through the same thread list. (The term
     * IPC behind itest_print_line is proven by this suite's own TEST lines
     * reaching the host runner.) */
    ITEST_CHECK_MSG(clock_advances(), "insert_order: system clock stuck");
    itest_print_line(
        "NOTE itest_kthread.insert_order: main IPC and clock alive");

    /* Cleanup. Everything is bounded; on a broken kernel some steps fail,
     * which is the point of the test -- nothing may hang. */
    if (c1 != L4_NILTHREAD)
        ITEST_CHECK_MSG(cleanup_echo_child(1, c1),
                        "insert_order: cleanup slot1 failed");
    if (c2 != L4_NILTHREAD)
        ITEST_CHECK_MSG(cleanup_echo_child(2, c2),
                        "insert_order: cleanup slot2 failed");
    if (r0 != L4_NILTHREAD)
        ITEST_CHECK_MSG(raw_delete(r0),
                        "insert_order: delete filler r0 failed");
    if (r1 != L4_NILTHREAD)
        ITEST_CHECK_MSG(raw_delete(r1),
                        "insert_order: delete filler r1 failed");

    /* Sub-scenario B: reverse spawn order (slot2 first) and a
     * spawn-join-delete-spawn cycle re-using the same slot and id. */
    child_ipc_error = 0;
    const L4_thread_id b2 = itest_thread_spawn(2, echo_child_fn, (void *)me);
    ITEST_CHECK_MSG(b2 != L4_NILTHREAD,
                    "insert_order: reverse spawn slot2 failed");
    if (b2 != L4_NILTHREAD)
    {
        ITEST_CHECK_MSG(ping_echo_child(b2, 33),
                        "insert_order: reverse ping failed");
        ITEST_CHECK_MSG(cleanup_echo_child(2, b2),
                        "insert_order: reverse cleanup failed");
    }
    for (unsigned round = 0; round < 2; ++round)
    {
        const L4_thread_id b1 =
            itest_thread_spawn(1, echo_child_fn, (void *)me);
        ITEST_CHECK_MSG(b1 != L4_NILTHREAD, "insert_order: cycle spawn failed");
        if (b1 == L4_NILTHREAD)
            break;
        ITEST_CHECK_MSG(ping_echo_child(b1, 44 + round),
                        "insert_order: cycle ping failed");
        ITEST_CHECK_MSG(cleanup_echo_child(1, b1),
                        "insert_order: cycle cleanup failed");
    }
    ITEST_CHECK_MSG(child_ipc_error == 0, "insert_order: child protocol error");
}

/* ------------------------------------------------------------------------- */
/* Case: delete_middle -- thread_list_delete corruption                      */
/* ------------------------------------------------------------------------- */

static void case_delete_middle(void)
{
    const L4_thread_id me = L4_my_global_id();
    child_ipc_error = 0;
    const L4_thread_id c1 = itest_thread_spawn(1, echo_child_fn, (void *)me);
    const L4_thread_id c2 = itest_thread_spawn(2, echo_child_fn, (void *)me);
    ITEST_CHECK_MSG(c1 != L4_NILTHREAD, "delete_middle: spawn slot1 failed");
    ITEST_CHECK_MSG(c2 != L4_NILTHREAD, "delete_middle: spawn slot2 failed");

    if (c1 != L4_NILTHREAD && c2 != L4_NILTHREAD)
    {
        ITEST_CHECK_MSG(ping_echo_child(c1, 51),
                        "delete_middle: ping slot1 failed");
        ITEST_CHECK_MSG(ping_echo_child(c2, 52),
                        "delete_middle: ping slot2 failed");

        /* Mid-list delete: slot1's id (own+0x40) sits between the suite
         * main and slot2 (own+0x80) in the sorted thread list. The old
         * thread_list_delete incremented the successor entries instead of
         * shifting them left, corrupting the list on every mid-list
         * delete. */
        ITEST_CHECK_MSG(stop_echo_child(c1),
                        "delete_middle: stop slot1 failed");
        ITEST_CHECK_MSG(join_child_bounded(c1) == 0,
                        "delete_middle: join slot1 failed");
        ITEST_CHECK_MSG(itest_thread_delete(1),
                        "delete_middle: delete slot1 failed");

        /* Slot2 must still be reachable by its global id after the
         * mid-list delete ... */
        ITEST_CHECK_MSG(ping_echo_child(c2, 53),
                        "delete_middle: slot2 unreachable after delete");
        ITEST_CHECK_MSG(child_recv_blocked(c2),
                        "delete_middle: slot2 not recv-blocked");

        /* ... and a freshly spawned child (same id re-inserted mid-list)
         * must be pingable too. */
        const L4_thread_id c1b =
            itest_thread_spawn(1, echo_child_fn, (void *)me);
        ITEST_CHECK_MSG(c1b != L4_NILTHREAD,
                        "delete_middle: re-spawn slot1 failed");
        if (c1b != L4_NILTHREAD)
        {
            ITEST_CHECK_MSG(ping_echo_child(c1b, 54),
                            "delete_middle: ping re-spawned child failed");
            ITEST_CHECK_MSG(cleanup_echo_child(1, c1b),
                            "delete_middle: cleanup re-spawned failed");
        }
        ITEST_CHECK_MSG(cleanup_echo_child(2, c2),
                        "delete_middle: cleanup slot2 failed");
    }
    else
    {
        if (c1 != L4_NILTHREAD)
            ITEST_CHECK_MSG(cleanup_echo_child(1, c1),
                            "delete_middle: cleanup slot1 failed");
        if (c2 != L4_NILTHREAD)
            ITEST_CHECK_MSG(cleanup_echo_child(2, c2),
                            "delete_middle: cleanup slot2 failed");
    }
    ITEST_CHECK_MSG(child_ipc_error == 0,
                    "delete_middle: child protocol error");
}

/* ------------------------------------------------------------------------- */
/* Case: sibling_unlink -- prev_sibling fixup on thread creation             */
/* ------------------------------------------------------------------------- */

/* Targets the missing prev_sibling fixup in the thread_control create path
 * (kern/syscall/thread_control.c): a new thread is inserted into the
 * address-space sibling list right after the space specifier (the suite
 * main), but the old successor's prev_sibling pointer was not updated.
 * Spawning slot1 and then slot2 therefore yields the forward list
 * main -> slot2 -> slot1 while slot1->prev_sibling still points at main.
 * Deleting slot1 first then unlinks it through the STALE prev_sibling:
 * main->next_sibling is overwritten with slot1->next_sibling (NULL),
 * dropping slot2 from the forward sibling list entirely. slot2 still
 * exists and is still found by global id, but L4_ANYLOCALTHREAD partner
 * resolution -- which walks the sibling list -- can no longer see it.
 *
 * The case spawns slot1 (echo child) and slot2 (announce child, blocked in
 * its send phase to the parent), deletes slot1 first, and then recv-blocks
 * from L4_ANYLOCALTHREAD with a finite timeout: on the fixed kernel the
 * sibling walk finds slot2's pending send and the rendezvous completes; on
 * the unfixed kernel the walk comes up empty and the receive times out. */
static void case_sibling_unlink(void)
{
    const L4_thread_id me = L4_my_global_id();
    child_ipc_error = 0;
    const L4_thread_id c1 = itest_thread_spawn(1, echo_child_fn, (void *)me);
    const L4_thread_id c2 =
        itest_thread_spawn(2, announce_child_fn, (void *)me);
    ITEST_CHECK_MSG(c1 != L4_NILTHREAD, "sibling_unlink: spawn slot1 failed");
    ITEST_CHECK_MSG(c2 != L4_NILTHREAD, "sibling_unlink: spawn slot2 failed");
    if (c1 == L4_NILTHREAD || c2 == L4_NILTHREAD)
    {
        if (c1 != L4_NILTHREAD)
            ITEST_CHECK_MSG(itest_thread_delete(1),
                            "sibling_unlink: delete slot1 failed");
        if (c2 != L4_NILTHREAD)
            ITEST_CHECK_MSG(itest_thread_delete(2),
                            "sibling_unlink: delete slot2 failed");
        return;
    }

    /* Delete the FIRST-spawned child while the second is still alive. Its
     * prev_sibling is the stale pointer the missing fixup left behind. */
    ITEST_CHECK_MSG(itest_thread_delete(1),
                    "sibling_unlink: delete slot1 failed");

    /* Wait until slot2 is verifiably blocked in its send phase, so the
     * following receive cannot complete through slot2's send path (which
     * resolves the parent by global id) but must go through the
     * sibling-list walk of the anylocal partner search. */
    ITEST_CHECK_MSG(child_send_blocked(c2),
                    "sibling_unlink: slot2 never send-blocked");

    /* Probe slot2 through the sibling list: recv from ANYLOCALTHREAD. The
     * announce child is blocked in its send phase to us, so the kernel's
     * anylocal partner search must find it by walking the address-space
     * sibling list. A global-id ping would not exercise the sibling list
     * (find_thread_by_global_id uses the sorted thread list instead). */
    L4_thread_id from;
    const L4_msg_tag_t tag =
        L4_ipc(L4_NILTHREAD, L4_ANYLOCALTHREAD,
               L4_timeouts(L4_zero_time, IPC_TIMEOUT), &from);
    ITEST_CHECK_MSG(!L4_ipc_failed(tag),
                    "sibling_unlink: anylocal probe timed out");
    if (!L4_ipc_failed(tag))
    {
        ITEST_CHECK_MSG(tag.label == LABEL_PING && tag.u == 1,
                        "sibling_unlink: wrong probe label");
        unsigned v = 0;
        L4_store_mr(1, &v);
        ITEST_CHECK_MSG(v == 0xA11u, "sibling_unlink: wrong probe payload");
        ITEST_CHECK_MSG(L4_global_id_of(from) == c2,
                        "sibling_unlink: probe from wrong sender");
    }

    /* Slot2 parked after its send completed; a raw delete retires it. */
    ITEST_CHECK_MSG(itest_thread_delete(2),
                    "sibling_unlink: delete slot2 failed");
    ITEST_CHECK_MSG(child_ipc_error == 0,
                    "sibling_unlink: child protocol error");
}

/* ------------------------------------------------------------------------- */
/* Case: tcb_exhaustion -- unchecked create_thread() NULL return             */
/* ------------------------------------------------------------------------- */

static void case_tcb_exhaustion(void)
{
    const L4_thread_id me = L4_my_global_id();
    const unsigned my_no = L4_thread_no(me);
    static L4_thread_id created[24];
    unsigned n_created = 0;
    bool exhaustion_seen = false;

    /* Raw creates with space_specifier == dest until one fails. The old
     * code did not check create_thread()'s NULL return and dereferenced
     * NULL once all 16 TCB slots were used (kernel panic); the fixed
     * kernel must fail the syscall with return 0 and L4_error_no_memory.
     * The ids (own+0x100+i) cannot collide with program thread numbers
     * (root assigns sequentially from 0x42) or with child ids
     * (own+0x40*slot). */
    for (unsigned i = 0; i < 24; ++i)
    {
        const L4_thread_id id = L4_global_id(my_no + 0x100 + i, 1);
        const unsigned ret =
            L4_thread_control(id, id, me, L4_NILTHREAD, L4_my_utcb());
        if (ret == 1)
        {
            created[n_created++] = id;
            continue;
        }
        const bool no_memory = (L4_error_code() == L4_error_no_memory);
        ITEST_CHECK_MSG(no_memory, "tcb_exhaustion: wrong error code");
        exhaustion_seen = no_memory;
        break;
    }
    ITEST_CHECK_MSG(exhaustion_seen,
                    "tcb_exhaustion: no exhaustion in 24 creates");

    /* Every created thread must be findable while it exists ... */
    for (unsigned i = 0; i < n_created; ++i)
        ITEST_CHECK_MSG(raw_thread_findable(created[i]),
                        "tcb_exhaustion: created thread unfindable");

    /* ... the kernel must still be alive after the refused create (clock
     * advances; term IPC keeps working -- proven by this suite's own TEST
     * lines reaching the host runner) ... */
    ITEST_CHECK_MSG(clock_advances(),
                    "tcb_exhaustion: clock stuck after exhaustion");

    /* ... and all created threads must be deletable and really gone
     * afterwards. */
    for (unsigned i = 0; i < n_created; ++i)
        ITEST_CHECK_MSG(raw_delete(created[i]),
                        "tcb_exhaustion: delete failed");
    for (unsigned i = 0; i < n_created; ++i)
        ITEST_CHECK_MSG(!raw_thread_findable(created[i]),
                        "tcb_exhaustion: deleted thread still findable");
}

/* ------------------------------------------------------------------------- */
/* Case: create_delete_churn -- sibling-list fixup / delete robustness       */
/* ------------------------------------------------------------------------- */

static void case_create_delete_churn(void)
{
    const L4_thread_id me = L4_my_global_id();
    child_ipc_error = 0;

    /* Seq 1: single-child lifecycle, twice (re-create the same id after a
     * full stop/join/delete cycle). */
    for (unsigned round = 0; round < 2; ++round)
    {
        const L4_thread_id c = itest_thread_spawn(1, echo_child_fn, (void *)me);
        ITEST_CHECK_MSG(c != L4_NILTHREAD, "churn: seq1 spawn failed");
        if (c == L4_NILTHREAD)
            break;
        ITEST_CHECK_MSG(ping_echo_child(c, 61 + round),
                        "churn: seq1 ping failed");
        ITEST_CHECK_MSG(child_recv_blocked(c),
                        "churn: seq1 child not recv-blocked");
        ITEST_CHECK_MSG(cleanup_echo_child(1, c), "churn: seq1 cleanup failed");
    }

    /* Seq 2: both children alive; stop/join/delete slot1 (mid-list)
     * first -- slot2 must survive and stay pingable, and L4_schedule must
     * keep reporting sensible states. */
    {
        const L4_thread_id c1 =
            itest_thread_spawn(1, echo_child_fn, (void *)me);
        const L4_thread_id c2 =
            itest_thread_spawn(2, echo_child_fn, (void *)me);
        ITEST_CHECK_MSG(c1 != L4_NILTHREAD, "churn: seq2 spawn slot1 failed");
        ITEST_CHECK_MSG(c2 != L4_NILTHREAD, "churn: seq2 spawn slot2 failed");
        if (c1 != L4_NILTHREAD && c2 != L4_NILTHREAD)
        {
            ITEST_CHECK_MSG(ping_echo_child(c1, 71),
                            "churn: seq2 ping slot1 failed");
            ITEST_CHECK_MSG(ping_echo_child(c2, 72),
                            "churn: seq2 ping slot2 failed");
            ITEST_CHECK_MSG(stop_echo_child(c1),
                            "churn: seq2 stop slot1 failed");
            ITEST_CHECK_MSG(join_child_bounded(c1) == 0,
                            "churn: seq2 join slot1 failed");
            ITEST_CHECK_MSG(itest_thread_delete(1),
                            "churn: seq2 delete slot1 failed");
            ITEST_CHECK_MSG(ping_echo_child(c2, 73),
                            "churn: seq2 slot2 lost after delete");
            ITEST_CHECK_MSG(child_recv_blocked(c2),
                            "churn: seq2 slot2 bad tstate");
            ITEST_CHECK_MSG(cleanup_echo_child(2, c2),
                            "churn: seq2 cleanup slot2 failed");
        }
        else
        {
            if (c1 != L4_NILTHREAD)
                ITEST_CHECK_MSG(cleanup_echo_child(1, c1),
                                "churn: seq2 cleanup slot1 failed");
            if (c2 != L4_NILTHREAD)
                ITEST_CHECK_MSG(cleanup_echo_child(2, c2),
                                "churn: seq2 cleanup slot2 failed");
        }
    }

    /* Seq 3: slot2 spawned first, then slot1; delete slot2 directly while
     * it is receive-blocked in its echo loop (no stop/join) -- slot1 must
     * survive and stay pingable. */
    {
        const L4_thread_id c2 =
            itest_thread_spawn(2, echo_child_fn, (void *)me);
        const L4_thread_id c1 =
            itest_thread_spawn(1, echo_child_fn, (void *)me);
        ITEST_CHECK_MSG(c2 != L4_NILTHREAD, "churn: seq3 spawn slot2 failed");
        ITEST_CHECK_MSG(c1 != L4_NILTHREAD, "churn: seq3 spawn slot1 failed");
        if (c2 != L4_NILTHREAD && c1 != L4_NILTHREAD)
        {
            ITEST_CHECK_MSG(ping_echo_child(c2, 81),
                            "churn: seq3 ping slot2 failed");
            ITEST_CHECK_MSG(ping_echo_child(c1, 82),
                            "churn: seq3 ping slot1 failed");
            ITEST_CHECK_MSG(itest_thread_delete(2),
                            "churn: seq3 direct delete failed");
            ITEST_CHECK_MSG(ping_echo_child(c1, 83),
                            "churn: seq3 slot1 lost after delete");
            ITEST_CHECK_MSG(child_recv_blocked(c1),
                            "churn: seq3 slot1 bad tstate");
            ITEST_CHECK_MSG(cleanup_echo_child(1, c1),
                            "churn: seq3 cleanup slot1 failed");
        }
        else
        {
            if (c2 != L4_NILTHREAD)
                ITEST_CHECK_MSG(cleanup_echo_child(2, c2),
                                "churn: seq3 cleanup slot2 failed");
            if (c1 != L4_NILTHREAD)
                ITEST_CHECK_MSG(cleanup_echo_child(1, c1),
                                "churn: seq3 cleanup slot1 failed");
        }
    }

    /* Seq 4: delete a receive-blocked child directly, then re-spawn the
     * same id and ping it again. */
    {
        const L4_thread_id c = itest_thread_spawn(1, echo_child_fn, (void *)me);
        ITEST_CHECK_MSG(c != L4_NILTHREAD, "churn: seq4 spawn failed");
        if (c != L4_NILTHREAD)
        {
            ITEST_CHECK_MSG(ping_echo_child(c, 91), "churn: seq4 ping failed");
            ITEST_CHECK_MSG(itest_thread_delete(1),
                            "churn: seq4 direct delete failed");
            const L4_thread_id c2 =
                itest_thread_spawn(1, echo_child_fn, (void *)me);
            ITEST_CHECK_MSG(c2 != L4_NILTHREAD, "churn: seq4 re-spawn failed");
            if (c2 != L4_NILTHREAD)
            {
                ITEST_CHECK_MSG(ping_echo_child(c2, 92),
                                "churn: seq4 re-ping failed");
                ITEST_CHECK_MSG(cleanup_echo_child(1, c2),
                                "churn: seq4 cleanup failed");
            }
        }
    }
    ITEST_CHECK_MSG(child_ipc_error == 0, "churn: child protocol error");
}

/* ------------------------------------------------------------------------- */
/* Case: hardfault_kill -- HardFault kill must detach current_thread_idx     */
/* ------------------------------------------------------------------------- */

/* Fault-trigger child: executes a permanently undefined Thumb instruction
 * (UDF #0, 0xde00) exactly once. On real Cortex-M0+ hardware this raises
 * HardFault and the kernel's handler (kern/memory.c __isr_hardfault) kills
 * the thread via delete_thread(). In the rp2040js emulator no userspace
 * instruction raises HardFault (the core routes UDF/BKPT to its onBreak
 * hook and only logs unimplemented opcodes -- verified against the
 * rp2040js 1.4.4 sources), so the child survives and the case takes its
 * skip path. The instruction executes exactly once because the host runner
 * aborts the run after 50 breakpoint hits. */
static void fault_child_fn(void *arg)
{
    (void)arg;
    fault_child_ran = 1;
    asm volatile(".hword 0xde00");
}

static void case_hardfault_kill(void)
{
    const L4_thread_id me = L4_my_global_id();
    fault_child_ran = 0;
    const L4_thread_id child = itest_thread_spawn(1, fault_child_fn, NULL);
    ITEST_CHECK_MSG(child != L4_NILTHREAD, "hardfault_kill: spawn failed");
    if (child == L4_NILTHREAD)
        return;

    /* Poll L4_schedule (bounded) until the kernel reports the child gone
     * (L4_tstate_error + L4_error_invalid_thread -- the HardFault handler
     * killed and deleted it) or until it finishes normally
     * (L4_tstate_pending_send: it is blocked sending its completion
     * message). Each poll is a syscall roundtrip during which the child
     * gets scheduled. itest_thread_join() must NOT be used here: a killed
     * child never sends its completion message and the join would block
     * forever. */
    bool killed = false;
    unsigned old_ctrl;
    for (unsigned i = 0; i < 2000; ++i)
    {
        const unsigned st = L4_schedule(child, (unsigned)-1, (unsigned)-1,
                                        (unsigned)-1, (unsigned)-1, &old_ctrl);
        if (st == L4_tstate_error)
        {
            killed = (L4_error_code() == L4_error_invalid_thread);
            break;
        }
        if (st == L4_tstate_pending_send)
            break;
    }
    ITEST_CHECK_MSG(fault_child_ran == 1, "hardfault_kill: child never ran");

    if (killed)
    {
        /* The kernel killed the child (HardFault path). The framework slot
         * still shows the child as running; re-create the same global id
         * (raw create, space == dest) so itest_thread_delete() can retire
         * the slot, then verify system liveness. */
        ITEST_CHECK_MSG(raw_create(L4_thread_no(child)) == child,
                        "hardfault_kill: re-create after kill failed");
        ITEST_CHECK_MSG(itest_thread_delete(1),
                        "hardfault_kill: slot cleanup after kill failed");
        ITEST_CHECK_MSG(clock_advances(),
                        "hardfault_kill: clock stuck after kill");
        /* A new child can be spawned, pinged, joined and deleted. */
        const L4_thread_id c2 =
            itest_thread_spawn(2, echo_child_fn, (void *)me);
        ITEST_CHECK_MSG(c2 != L4_NILTHREAD,
                        "hardfault_kill: spawn after kill failed");
        if (c2 != L4_NILTHREAD)
        {
            ITEST_CHECK_MSG(ping_echo_child(c2, 77),
                            "hardfault_kill: ping after kill failed");
            ITEST_CHECK_MSG(cleanup_echo_child(2, c2),
                            "hardfault_kill: cleanup after kill failed");
        }
        return;
    }

    /* No fault trigger in this emulator (see fault_child_fn and the file
     * header): the child survived the undefined instruction. Retire it
     * cleanly and pass the case with a skip note.
     * skip: no fault trigger in emulator */
    ITEST_CHECK_MSG(join_child_bounded(child) == 0,
                    "hardfault_kill: join of survived child failed");
    ITEST_CHECK_MSG(itest_thread_delete(1),
                    "hardfault_kill: delete of survived child failed");
    itest_print_line(
        "NOTE itest_kthread.hardfault_kill skip: no fault trigger in emulator");
}

/* ------------------------------------------------------------------------- */
/* Case: space_control_kthread -- kernel-thread space specifiers rejected     */
/* ------------------------------------------------------------------------- */

/* Regression test for the kernel-thread guard in syscall_space_control
 * (kern/syscall/space_control.c). Kernel threads (thread number below
 * L4_USER_THREAD_START, as == NULL) have no address space, so naming one
 * as the space specifier is undefined state. The fixed kernel rejects
 * such targets with L4_error_invalid_space for EVERY caller class; this
 * suite's main thread is privileged (it runs inside
 * root's initial AS), so the case exercises the privileged path, where
 * the kernel-thread guard must still fire before any privilege
 * consideration. The KIP area must be the kernel's own KIP fpage,
 * otherwise the call fails with L4_error_kip_area before reaching the
 * target checks. */
static void case_space_control_kthread(void)
{
    const unsigned kip_addr = (unsigned)L4_kernel_interface(NULL, NULL, NULL);
    const L4_fpage_t kip_area =
        L4_fpage_add_rights(L4_fpage_log2(kip_addr, 10), L4_readable);
    const L4_fpage_t utcb_area = L4_fpage_add_rights(
        L4_fpage_log2((unsigned)L4_my_utcb(), 9), L4_readable | L4_writable);
    unsigned old_control = 0;

    /* The two kernel threads that exist at boot: the kernel thread
     * itself (kern_id) and the idle thread. */
    static const unsigned kthread_nos[] = {L4_SYSTEM_THREAD_START,
                                           L4_SYSTEM_THREAD_START + 1};
    for (unsigned i = 0; i < sizeof(kthread_nos) / sizeof(kthread_nos[0]); ++i)
    {
        const unsigned ret =
            L4_space_control(L4_global_id(kthread_nos[i], 1), 0, kip_area,
                             utcb_area, L4_NILTHREAD, &old_control);
        ITEST_CHECK_MSG(ret == 0,
                        "space_control_kthread: kernel-thread target accepted");
        ITEST_CHECK_MSG(L4_error_code() == L4_error_invalid_space,
                        "space_control_kthread: wrong error code");
    }

    /* The kernel must be unaffected: the clock still advances and a
     * child can still be spawned, pinged and retired. */
    ITEST_CHECK_MSG(clock_advances(), "space_control_kthread: clock stuck");
    const L4_thread_id me = L4_my_global_id();
    const L4_thread_id c1 = itest_thread_spawn(1, echo_child_fn, (void *)me);
    ITEST_CHECK_MSG(c1 != L4_NILTHREAD,
                    "space_control_kthread: spawn after attack failed");
    if (c1 != L4_NILTHREAD)
    {
        ITEST_CHECK_MSG(ping_echo_child(c1, 91),
                        "space_control_kthread: ping after attack failed");
        ITEST_CHECK_MSG(cleanup_echo_child(1, c1),
                        "space_control_kthread: cleanup after attack failed");
    }
    ITEST_CHECK_MSG(child_ipc_error == 0,
                    "space_control_kthread: child protocol error");
}

/* ------------------------------------------------------------------------- */
/* Case: stack_canary -- kernel stack high-water monitoring (issue #59)       */
/* ------------------------------------------------------------------------- */

/* The kernel fills both kernel stacks with a canary pattern at boot
 * (the 512-byte exception stack at KERN_STACK_REGION_BASE in
 * kern/start.s, the 1024-byte kernel thread process stack kern_stack
 * in kern/include/kern/systhread.h) and
 * scans them on every systick tick (stack_canary_check, called from
 * __isr_systick in kern/kalarm.c), publishing the high-water marks in
 * bytes in the KIP words kern_stack_high_water /
 * kern_thread_stack_high_water (include/l4/kip.h).
 *
 * The case reads the marks via L4_kernel_interface(), drives deferred
 * syscalls (an echo-child ping round trip runs two SYS_IPC syscalls on
 * the kernel thread stack plus the context switches on the exception
 * stack), waits a few systick ticks so the canary samples the stacks
 * after that load, and re-reads the marks:
 * - both must be > 0 -- on a kernel WITHOUT the canary nothing ever
 *   writes the KIP words, they stay 0 and the case FAILs (fail-before
 *   verified by running this suite against a kernel built without
 *   kern/stack_canary.c);
 * - they must not decrease between the two reads;
 * - they must stay below the 90% panic threshold (460 of the 512-byte
 *   exception stack region, 921 of the 1024-byte kernel thread stack) --
 *   at or above it the kernel panics, which wedges the machine, so
 *   reaching these checks at all also proves the canary does not
 *   false-positive on a normal boot/load. */
static void case_stack_canary(void)
{
    volatile L4_kip_t *const kip =
        (volatile L4_kip_t *)L4_kernel_interface(NULL, NULL, NULL);
    ITEST_CHECK_MSG(kip != NULL, "stack_canary: L4_kernel_interface failed");
    if (kip == NULL)
        return;
    /* Layout sanity: utcb_info sits immediately after the reserved area
     * that holds the two high-water words; if the KIP offsets ever
     * drifted between kern/kip.s and include/l4/kip.h, this catches it
     * before the high-water reads below are trusted. The alignment
     * field must match L4_UTCB_ALIGN_LOG2 (include/l4/thread.h): a
     * thread's local ID is its UTCB address and spec p.14 encodes local
     * IDs with the 6 lowermost bits 0. */
    ITEST_CHECK_MSG(kip->utcb_info ==
                        ((9u << 16) | (L4_UTCB_ALIGN_LOG2 << 10) | (140 / 4)),
                    "stack_canary: KIP layout mismatch");

    const unsigned exc_before = kip->kern_stack_high_water;
    const unsigned thread_before = kip->kern_thread_stack_high_water;

    /* Drive kernel stack usage: spawn an echo child and ping it a few
     * times (deferred SYS_IPC on the kernel thread stack, context
     * switches on the exception stack), then retire it. */
    const L4_thread_id me = L4_my_global_id();
    child_ipc_error = 0;
    const L4_thread_id child = itest_thread_spawn(1, echo_child_fn, (void *)me);
    ITEST_CHECK_MSG(child != L4_NILTHREAD, "stack_canary: spawn failed");
    if (child != L4_NILTHREAD)
    {
        for (unsigned i = 0; i < 8; ++i)
            ITEST_CHECK_MSG(ping_echo_child(child, 0x50 + i),
                            "stack_canary: ping failed");
        ITEST_CHECK_MSG(cleanup_echo_child(1, child),
                        "stack_canary: cleanup failed");
    }
    ITEST_CHECK_MSG(child_ipc_error == 0, "stack_canary: child IPC error");

    /* Wait (bounded) for a few systick ticks so the canary check, which
     * runs from __isr_systick, samples both stacks after the load above. */
    const unsigned long t0 = itest_clock();
    unsigned long waited = 0;
    for (unsigned long i = 0; i < 1500000 && waited < 3; ++i)
        waited = itest_clock() - t0;
    ITEST_CHECK_MSG(waited >= 3, "stack_canary: system clock did not advance");

    const unsigned exc_after = kip->kern_stack_high_water;
    const unsigned thread_after = kip->kern_thread_stack_high_water;
    itest_print_hex_line(
        "NOTE itest_kthread.stack_canary exc-stack high-water ", exc_after);
    itest_print_hex_line(
        "NOTE itest_kthread.stack_canary thread-stack high-water ",
        thread_after);

    ITEST_CHECK_MSG(exc_after > 0,
                    "stack_canary: exception stack high-water still 0");
    ITEST_CHECK_MSG(thread_after > 0,
                    "stack_canary: kernel thread stack high-water still 0");
    ITEST_CHECK_MSG(exc_after >= exc_before,
                    "stack_canary: exception stack high-water decreased");
    ITEST_CHECK_MSG(thread_after >= thread_before,
                    "stack_canary: kernel thread stack high-water decreased");
    /* Panic thresholds at 90% (STACK_CANARY_PANIC_PERCENT in
     * kern/stack_canary.c): the exception stack region is still 512
     * bytes (KERN_STACK_REGION_SIZE in kern/include/kern/hardware.h)
     * -> 460; the kernel thread stack was enlarged to 1024 bytes
     * (KERN_STACK_SIZE in kern/include/kern/systhread.h) -> 921. At or
     * above the threshold the kernel panics. */
    ITEST_CHECK_MSG(
        exc_after < 460,
        "stack_canary: exception stack high-water at panic threshold");
    ITEST_CHECK_MSG(
        thread_after < 921,
        "stack_canary: kernel thread stack high-water at panic threshold");
}

/* ------------------------------------------------------------------------- */
/* Case: spawn_frame_write -- copy_payload() wild write through stale ctx.sp */
/* ------------------------------------------------------------------------- */

/* Stack for the raw probe threads of case_spawn_frame_write. Static so
 * the parent can fill it with a canary and inspect it directly (all
 * threads of a test binary share one address space). */
#define PROBE_STACK_SIZE 1024
static unsigned char probe_stack[PROBE_STACK_SIZE] __attribute__((aligned(16)));

/* UTCBs for the probe threads: the free slots above our own in our
 * address space's UTCB area, at the framework's slot stride
 * (ITEST_UTCB_STRIDE; sizeof(L4_utcb_t) = 140 <= 192). This suite runs
 * privileged inside root's initial AS, so our UTCB is a slot
 * in root's 1024-byte UTCB area and the slots above ours are free and
 * inside the AS's UTCB-area fpage, which the kernel validates on
 * create. This case uses no framework children, so both slot areas are
 * free; cases run sequentially and every other case deletes its
 * children. */
#define PROBE_UTCB_1                                                           \
    ((L4_utcb_t *)((unsigned char *)L4_my_utcb() + ITEST_UTCB_STRIDE))
#define PROBE_UTCB_2                                                           \
    ((L4_utcb_t *)((unsigned char *)L4_my_utcb() + 2 * ITEST_UTCB_STRIDE))

/* Probe thread numbers, far above any framework child number
 * (main_no + 0x40 * slot with slot <= 2) so they cannot collide with a
 * live thread of this or a concurrently running suite. */
#define PROBE_T1_NO_OFFSET 0x200
#define PROBE_T2_NO_OFFSET 0x240

/* Set to the parent's global id before probe thread 1 is started. */
static L4_thread_id probe_parent;

static unsigned probe_get_got(void)
{
    unsigned got;
    asm volatile("mov %0, r9" : "=r"(got));
    return got;
}

static void probe_child_main(void);

/* Entry trampoline for probe thread 1: pop {utcb, got} exactly like
 * every in-tree entry point (crt0, bsh, pl011, itest_driver), then run
 * probe_child_main. */
__attribute__((naked)) static void probe_child_trampoline(void)
{
    asm volatile("pop {r0, r1}\n\t"
                 "movs r9, r1\n\t"
                 "bl %c[main]\n\t" ::[main] ""(probe_child_main));
}

/* IPC for the probe thread, using ITS OWN utcb explicitly. The generic
 * L4_ipc()/L4_load_mr() wrappers go through L4_my_utcb(), which the
 * framework overrides to resolve the UTCB from the stack pointer -- it
 * only knows the framework's child stacks, so a thread running on
 * probe_stack would accidentally use the MAIN thread's UTCB. The kernel
 * itself always uses tcb->utcb, so hand-rolling the syscall with the
 * probe thread's own utcb is correct. */
static L4_msg_tag_t probe_ipc(L4_utcb_t *utcb, L4_thread_id to,
                              L4_thread_id from_specifier, unsigned timeouts,
                              L4_thread_id *from)
{
    register L4_thread_id r0 asm("r0") = to;
    register L4_thread_id r1 asm("r1") = from_specifier;
    register unsigned r2 asm("r2") = timeouts;
    register L4_thread_id result asm("r0");
    asm volatile("movs r7, %[SYS_IPC]\n\t"
                 "svc #0\n\t"
                 : "=l"(result)
                 : [SYS_IPC] "i"(SYS_IPC), "0"(r0), "l"(r1), "l"(r2)
                 : "r7", "memory");
    *from = result;
    L4_msg_tag_t tag;
    tag.raw = utcb->mr[0];
    return tag;
}

/* Probe thread 1 body: send one ping to the parent (proving the thread
 * ran, and giving the kernel a chance to save its context with SP inside
 * probe_stack), then park receive-blocked from the parent forever. */
static void probe_child_main(void)
{
    L4_thread_id from;
    PROBE_UTCB_1->mr[0] =
        (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = LABEL_PING}.raw;
    PROBE_UTCB_1->mr[1] = 0xBEEF01u;
    probe_ipc(PROBE_UTCB_1, probe_parent, L4_NILTHREAD,
              L4_timeouts(IPC_TIMEOUT, L4_zero_time), &from);
    while (1)
        probe_ipc(PROBE_UTCB_1, L4_NILTHREAD, probe_parent,
                  L4_timeouts(L4_never, L4_never), &from);
}

/* Create a raw probe thread in our own address space with us as pager
 * and scheduler (=> TS_ACTIVE, never started until we send the pager
 * start message). Returns the thread id or L4_NILTHREAD. */
static L4_thread_id probe_create(unsigned no_offset, L4_utcb_t *utcb)
{
    const L4_thread_id me = L4_my_global_id();
    const L4_thread_id id = L4_global_id(L4_thread_no(me) + no_offset, 1);
    /* The id must not exist yet: with an existing dest the call would
     * take the modify path and silently reconfigure a live thread. */
    unsigned old_ctrl;
    if (L4_schedule(id, (unsigned)-1, (unsigned)-1, (unsigned)-1, (unsigned)-1,
                    &old_ctrl) != L4_tstate_error)
        return L4_NILTHREAD;
    if (L4_thread_control(id, me, me, me, utcb) != 1)
        return L4_NILTHREAD;
    return id;
}

static bool probe_delete(L4_thread_id id)
{
    return L4_thread_control(id, L4_NILTHREAD, L4_NILTHREAD, L4_NILTHREAD,
                             (void *)-1) == 1;
}

static void case_spawn_frame_write(void)
{
    const L4_thread_id me = L4_my_global_id();
    probe_parent = me;
    L4_thread_id from;

    /* --- Phase 1: run a probe thread on probe_stack, then delete it.
     * Its TCB slot is freed while ctx.sp still points at the thread's
     * saved exception frame inside probe_stack. --- */
    memset(PROBE_UTCB_1, 0, sizeof(L4_utcb_t));
    const L4_thread_id t1 = probe_create(PROBE_T1_NO_OFFSET, PROBE_UTCB_1);
    ITEST_CHECK_MSG(t1 != L4_NILTHREAD, "spawn_frame_write: create t1 failed");
    if (t1 == L4_NILTHREAD)
        return;
    /* Second thread_control call takes the modify path and makes the
     * kernel write the UTCB (global_id, pager, ...) -- same pattern as
     * itest_thread_spawn(). */
    ITEST_CHECK_MSG(L4_thread_control(t1, me, me, me, PROBE_UTCB_1) == 1,
                    "spawn_frame_write: modify t1 failed");
    /* Pager start protocol, same layout as itest_thread_spawn(): the
     * thread starts with SP = mr[2]; the kernel places the exception
     * frame below mr[2]; the trampoline pops {utcb, got} from
     * [mr[2], mr[2] + 8). */
    unsigned *const top = (unsigned *)(probe_stack + PROBE_STACK_SIZE);
    unsigned *const start_sp = top - 4;
    start_sp[0] = (unsigned)PROBE_UTCB_1;
    start_sp[1] = probe_get_got();
    L4_set_msg_tag((L4_msg_tag_t){.u = 2, .t = 0, .flags = 0, .label = 0});
    L4_load_mr(1, (unsigned)&probe_child_trampoline);
    L4_load_mr(2, (unsigned)start_sp);
    L4_msg_tag_t tag = L4_ipc(t1, L4_NILTHREAD,
                              L4_timeouts(L4_zero_time, L4_zero_time), &from);
    ITEST_CHECK_MSG(!L4_ipc_failed(tag),
                    "spawn_frame_write: start message t1 failed");
    /* Receive the child's ping (bounded): proves the thread ran and
     * blocked inside probe_stack, so its saved ctx.sp points there. */
    tag =
        L4_ipc(L4_NILTHREAD, t1, L4_timeouts(L4_zero_time, IPC_TIMEOUT), &from);
    ITEST_CHECK_MSG(!L4_ipc_failed(tag) && tag.label == LABEL_PING,
                    "spawn_frame_write: t1 ping not received");
    ITEST_CHECK_MSG(probe_delete(t1), "spawn_frame_write: delete t1 failed");

    /* Fill probe_stack with a canary. On a kernel without the
     * copy_payload() frame-write guard (kern/syscall/ipc.c), the next
     * steps write the sender id through the recycled TCB slot's stale
     * ctx.sp -- which still points into this canary. (On a fresh,
     * never-used TCB slot ctx.sp is 0 and the write hits the boot ROM
     * area, which the rp2040js emulator silently ignores -- which is
     * why this case forces TCB slot reuse.) */
    for (unsigned i = 0; i < PROBE_STACK_SIZE / sizeof(unsigned); ++i)
        ((unsigned *)probe_stack)[i] = 0xC0FFEE00u + i;

    /* --- Phase 2: create probe thread 2 WITHOUT starting it. It
     * recycles probe thread 1's TCB slot (it is the lowest free slot:
     * everything below is occupied by longer-lived threads and nothing
     * allocates in between), so on an unfixed kernel its ctx.sp is
     * probe thread 1's stale stack pointer. It stays TS_ACTIVE. --- */
    memset(PROBE_UTCB_2, 0, sizeof(L4_utcb_t));
    const L4_thread_id t2 = probe_create(PROBE_T2_NO_OFFSET, PROBE_UTCB_2);
    ITEST_CHECK_MSG(t2 != L4_NILTHREAD, "spawn_frame_write: create t2 failed");
    if (t2 == L4_NILTHREAD)
        return;

    /* Send t2 a message that is NOT a pager start message (label != 0).
     * As t2's pager and inside its address space, the kernel takes the
     * pager-message path in ipc_send(); the start-tag check fails and
     * it falls through to copy_payload() with a TS_ACTIVE,
     * never-started receiver -- the exact path root's map-item message
     * hits on every spawn (usr/root/exec.c sends it before the start
     * message). On an unfixed kernel copy_payload() writes the sender
     * id through the receiver's uninitialized/stale ctx.sp. */
    L4_set_msg_tag((L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = 0xE5u});
    L4_load_mr(1, 0xCAFE02u);
    tag = L4_ipc(t2, L4_NILTHREAD, L4_timeouts(L4_zero_time, L4_zero_time),
                 &from);
    ITEST_CHECK_MSG(!L4_ipc_failed(tag),
                    "spawn_frame_write: probe message to t2 failed");

    /* The payload must still be delivered to the never-started thread's
     * UTCB -- only the exception-frame write is guarded, payload
     * delivery is not. Readable directly: same address space. */
    ITEST_CHECK_MSG(PROBE_UTCB_2->mr[1] == 0xCAFE02u,
                    "spawn_frame_write: payload not delivered to t2 UTCB");
    {
        L4_msg_tag_t delivered;
        delivered.raw = PROBE_UTCB_2->mr[0];
        ITEST_CHECK_MSG(delivered.label == 0xE5u && delivered.u == 1,
                        "spawn_frame_write: wrong tag delivered to t2 UTCB");
    }

    /* The canary must be intact: no wild write through the recycled
     * TCB's stale ctx.sp happened. */
    bool canary_ok = true;
    for (unsigned i = 0; i < PROBE_STACK_SIZE / sizeof(unsigned); ++i)
    {
        if (((unsigned *)probe_stack)[i] != 0xC0FFEE00u + i)
        {
            canary_ok = false;
            break;
        }
    }
    ITEST_CHECK_MSG(canary_ok,
                    "spawn_frame_write: wild write through stale ctx.sp "
                    "clobbered probe_stack");

    ITEST_CHECK_MSG(probe_delete(t2), "spawn_frame_write: delete t2 failed");
}

/* AS sibling-list regression cases (Gitea issue #48)                       */
/* ------------------------------------------------------------------------- */

/* Issue #48: the address-space sibling list (as->first_thread, chained
 * via tcb->next_sibling/prev_sibling -- the list the L4_ANYLOCALTHREAD
 * and local-id IPC partner searches in kern/syscall/ipc.c walk) was not
 * maintained correctly:
 *
 * - delete_thread unlinked the victim through its next/prev pointers
 *   but never fixed up as->first_thread when the victim was the head,
 *   and never cleared the victim's own pointers -- a freed TCB stayed
 *   reachable from the list, and a recycled TCB carried stale links
 *   that the next delete_thread walked, splicing unrelated lists.
 * - create_thread did not initialize next_sibling/prev_sibling at all.
 * - the thread_control modify path moved the AS reference on an
 *   address-space change without unlinking the thread from the old
 *   AS's list or linking it into the new one.
 *
 * The three cases below target exactly those violations. All probes go
 * through L4_ANYLOCALTHREAD partner resolution, because that is the
 * only userspace-observable operation that walks the sibling list (a
 * global-id ping uses the sorted thread list instead and cannot see
 * sibling-list corruption). Note that L4_unmap does NOT walk the
 * sibling list (as_revoke_all scans the address-space pool), so an
 * f=0 unmap cannot regression-test these bugs. as_move_relink probes
 * BOTH halves of the modify-path violation: the new-AS probe walks our
 * AS's list (X must be linked in), and the old-AS probe runs the old
 * AS's owner inside the old AS and walks that list (X must NOT still
 * be linked there -- a walk can only observe the old AS's list from
 * inside it, which is why the owner actually runs).
 *
 * Custom threads below use explicit UTCB addresses: the framework's
 * L4_my_utcb() resolves the UTCB from the stack pointer
 * (find_slot_by_sp), which only works for framework children on
 * framework stacks. Their entry code is a tiny naked stub (argument
 * pop, r9 setup, branch -- the same pattern as the framework's
 * itest_thread_trampoline); all logic lives in C bodies that take the
 * UTCB address as a parameter, plus one always-inline helper that
 * replicates the L4_ipc() trap sequence (the wrapper itself is an
 * out-of-line call at -O0, and L4_my_utcb()/L4_load_mr/L4_set_msg_tag
 * are unusable with explicit UTCB addresses). The peer runners
 * (sibling_head_delete's sender/receiver pair and as_move_relink's
 * old-AS probe) execute in a foreign address space whose only mapped
 * code is two consecutive 1024-byte pages, so their entry and body
 * share the dedicated .text.aslist_peer subsection, which the linker
 * keeps consecutive and 1024-byte aligned. sizeof(L4_utcb_t) == 140, so one
 * 1024-byte page holds three UTCBs at offsets 0/192/384 (the framework
 * uses the same ITEST_UTCB_STRIDE inside its UTCB area; 192 = 3*64
 * keeps every slot 64-byte aligned, hence a valid local ID per
 * L4 X.2 p.14 and acceptable to the kernel's L4_UTCB_ALIGN check).
 *
 * Fail-before modes on the unfixed kernel (verified separately):
 * as_move_relink and sibling_head_delete fail with clean IPC timeouts;
 * sibling_recycle fails with a clean timeout as long as the filler
 * deletes on the unfixed kernel do not corrupt the list first (those
 * deletes walk stale pointers of recycled slots themselves -- a wedge
 * via runner timeout is an acceptable fail mode there, the fixed
 * kernel is deterministic because create_thread initializes the links
 * and delete_thread only unlinks threads that belong to an AS).
 * Targeted fail-before for the old-AS half of as_move_relink (modify
 * path with only the as_remove_thread call removed, as_add_thread
 * kept): the new-AS probe still passes, and the old-AS probe FAILs
 * with ASLIST_PROBE_DIRTY -- the owner's walk finds the moved thread's
 * pending send in the old AS's list and the rendezvous completes. */

#define LABEL_ASLIST_REQ 0xE4u
#define LABEL_ASLIST_MAGIC 0x41u
#define LABEL_ASLIST_PEER 0xE5u
#define LABEL_ASLIST_PEER_MAGIC 0x42u

/* Old-AS probe (peer role 3, as_move_relink) report values, written to
 * result[2]: CLEAN = the anylocal receive timed out (the moved thread
 * is no longer linked in the old AS's sibling list), DIRTY = the
 * rendezvous completed (it still is). */
#define ASLIST_PROBE_CLEAN 0xC1u
#define ASLIST_PROBE_DIRTY 0xD1u

/* Tag label of the "go" message the suite main sends to B (peer role
 * 3) to release its old-AS probe. B ignores the payload. */
#define LABEL_ASLIST_GO 0xE6u

/* UTCB pages for the foreign address spaces: 1024-byte aligned static
 * buffers inside this binary's rw segment, so the suite main holds R|W
 * on them (required by the map items below; the main is privileged,
 * so no self-service rights bound applies). Three
 * UTCB slots at ITEST_UTCB_STRIDE fit (384 + 140 <= 1024). */
static unsigned char aslist_utcb_b[1024] __attribute__((aligned(1024)));
static unsigned char aslist_utcb_c[1024] __attribute__((aligned(1024)));

/* Stack for the as_move_relink thread (it runs in OUR address space
 * after the move, so no map items are needed for it). */
static unsigned char aslist_x_stack[256] __attribute__((aligned(8)));

/* Stack for B's old-AS probe run inside AS2 in as_move_relink (mapped
 * into AS2 via map items; B executes the shared peer code pages and
 * reports through the result page). */
static unsigned char aslist_b_stack[512] __attribute__((aligned(512)));

/* Runner pages for sibling_head_delete (mapped into the foreign AS via
 * map items; the result page stays mapped in our AS as well, so the
 * suite main reads the runners' status words directly). */
static unsigned char aslist_stack1[512] __attribute__((aligned(512)));
static unsigned char aslist_stack2[512] __attribute__((aligned(512)));
static volatile unsigned aslist_result[128] __attribute__((aligned(512)));

/* Raw SYS_IPC trap for the custom threads below, shaped like the
 * probe section's probe_ipc() (explicit UTCB address, tag returned
 * from mr[0]) but always_inline: at -O0 probe_ipc() is an out-of-line
 * call, and the peer runner's code page is the only executable memory
 * mapped into the foreign address space, so the runner bodies must
 * contain the trap inline. The trap sequence itself is replicated
 * from L4_ipc() (include/l4/ipc.h), whose wrapper is unusable here for
 * the same reason and because L4_my_utcb() resolves the UTCB from the
 * stack pointer. This is the only hardware fiddling in the runner
 * bodies; all logic lives in C. */
static inline __attribute__((always_inline)) L4_msg_tag_t
aslist_sys_ipc(L4_utcb_t *utcb, L4_thread_id to, L4_thread_id from_specifier,
               unsigned timeouts, L4_thread_id *from)
{
    register L4_thread_id r0 asm("r0") = to;
    register L4_thread_id r1 asm("r1") = from_specifier;
    register unsigned r2 asm("r2") = timeouts;
    register L4_thread_id result asm("r0");
    asm volatile("movs r7, %[SYS_IPC]\n\t"
                 "svc #0\n\t"
                 : "=l"(result)
                 : [SYS_IPC] "i"(SYS_IPC), "0"(r0), "l"(r1), "l"(r2)
                 : "r7", "memory");
    *from = result;
    L4_msg_tag_t tag;
    tag.raw = utcb->mr[0];
    return tag;
}

/* The kernel does not set r9 (the GOT base under -msingle-pic-base)
 * for pager-started threads, so the entry stubs below install it from
 * a stack argument before branching to the C bodies (any global
 * access compiles to a GOT load via r9). The suite main reads its own
 * r9 through the probe section's probe_get_got(). */
static void aslist_announce_run(L4_utcb_t *utcb, L4_thread_id target,
                                L4_thread_id old_owner)
    __attribute__((noreturn, used));
static void aslist_peer_run(L4_utcb_t *utcb, unsigned role,
                            volatile unsigned *result)
    __attribute__((noreturn, used));

/* Entry stub for the as_move_relink announcer (starting code only):
 * pops the stack arguments the suite main prepared -- [SP] = UTCB
 * address, [SP+4] = target global id, [SP+8] = old-AS owner global id,
 * [SP+12] = GOT base -- installs r9 and branches to the C body. The
 * kernel places the 8-word exception frame below the SP value passed
 * to the pager start protocol, so the arguments sit at [SP] upwards
 * after the exception return. The body never returns; the trailing
 * loop is a safety net. */
__attribute__((naked)) static void aslist_announce_entry(void)
{
    asm volatile("pop {r0, r1, r2, r3}\n\t"
                 "movs r9, r3\n\t"
                 "bl %c[entry]\n\t"
                 "b .\n\t"
                 :
                 : [entry] ""(aslist_announce_run));
}

/* C body of the as_move_relink announcer (all logic in C). Writes a
 * LABEL_ASLIST_REQ tag with magic payload into its UTCB through the
 * explicit UTCB pointer, then performs two sends with L4_never send
 * timeouts:
 *
 * - send #1 to the target (the suite main): blocks send-blocked until
 *   main's anylocal probe receives it -- that probe walks OUR AS's
 *   sibling list and tests the NEW-AS half of the AS-move fix;
 * - send #2 to the old AS's owner: blocks send-blocked until the
 *   owner receives, parking X with ipc_from == the owner's global id
 *   so the owner's own anylocal probe (peer role 3) matches X if --
 *   and only if -- X is still linked in the OLD AS's sibling list
 *   (the old-AS half of the fix, which the new-AS probe cannot see).
 *   This send only blocks (rather than completing through the
 *   kernel's pager-message fast path for TS_ACTIVE targets whose
 *   pager shares the sender's AS) because the case starts the owner
 *   FIRST, receive-blocked on a directed go receive from its pager.
 *
 * After both sends, parks receive-blocked from itself. */
__attribute__((noreturn, used)) static void
aslist_announce_run(L4_utcb_t *utcb, L4_thread_id target,
                    L4_thread_id old_owner)
{
    const L4_msg_tag_t tag = {
        .u = 1, .t = 0, .flags = 0, .label = LABEL_ASLIST_REQ};
    utcb->mr[0] = tag.raw;
    utcb->mr[1] = LABEL_ASLIST_MAGIC;

    L4_thread_id from;
    aslist_sys_ipc(utcb, target, L4_NILTHREAD, 0, &from);
    aslist_sys_ipc(utcb, old_owner, L4_NILTHREAD, 0, &from);

    for (;;)
        aslist_sys_ipc(utcb, L4_NILTHREAD, utcb->global_id, 0, &from);
}

/* Entry stub for the anylocal peer runners (starting code only):
 * pops [SP] = UTCB address, [SP+4] = role (1 = sender, 2 = receiver,
 * 3 = old-AS probe), [SP+8] = result page address, [SP+12] = GOT base,
 * installs r9 and branches to the C body.
 *
 * Entry and body live in the dedicated .text.aslist_peer input
 * subsection, which the linker keeps consecutive; the case maps the
 * two 1024-byte fpages covering the subsection's start into the
 * foreign address space, so everything the runners execute --
 * including the inlined SYS_IPC trap and any literal pools -- sits
 * inside the mapped pages. The load base of a read-only segment is
 * its romfs file offset, which is only 16-byte aligned in general,
 * so the subsection can start at any offset within its first
 * 1024-byte page; two consecutive pages cover any subsection of up
 * to 1024 bytes. The subsection is ~512 bytes with this toolchain
 * at -O0 (verified by disassembly); keep it below 1024 bytes. */
__attribute__((naked, section(".text.aslist_peer"), aligned(1024))) static void
aslist_peer_entry(void)
{
    asm volatile("pop {r0, r1, r2, r3}\n\t"
                 "movs r9, r3\n\t"
                 "bl %c[entry]\n\t"
                 "b .\n\t"
                 :
                 : [entry] ""(aslist_peer_run));
}

/* C body of the anylocal peer runners (all logic in C). Roles 1/2
 * (sibling_head_delete) exchange one LABEL_ASLIST_PEER message via
 * L4_ANYLOCALTHREAD with finite timeouts (IPC_TIMEOUT in the active
 * direction, L4_never in the other; L4_timeouts() puts the send
 * timeout in the high half) and write a status word into the result
 * page (1/2 = success, 0xE1/0xE2 = failure). Role 3 (as_move_relink)
 * is the old-AS probe: an anylocal receive with a finite timeout whose
 * outcome (timeout = ASLIST_PROBE_CLEAN, completed rendezvous =
 * ASLIST_PROBE_DIRTY) is written to result[2]. All roles then park
 * receive-blocked from themselves. The body must not call out-of-line
 * functions, touch globals or use switch jump tables: the mapped code
 * pages are the only executable memory in the foreign address space. */
__attribute__((noreturn, used, section(".text.aslist_peer"))) static void
aslist_peer_run(L4_utcb_t *utcb, unsigned role, volatile unsigned *result)
{
    const L4_msg_tag_t tag = {
        .u = 1, .t = 0, .flags = 0, .label = LABEL_ASLIST_PEER};
    utcb->mr[0] = tag.raw;
    utcb->mr[1] = LABEL_ASLIST_PEER_MAGIC;

    L4_thread_id from;
    if (role == 1)
    {
        /* Sender: send to L4_ANYLOCALTHREAD with a finite send
         * timeout; success == no error indicator in the returned
         * mr[0] tag. */
        const L4_msg_tag_t got =
            aslist_sys_ipc(utcb, L4_ANYLOCALTHREAD, L4_NILTHREAD,
                           (unsigned)IPC_TIMEOUT.raw << 16, &from);
        result[0] =
            (got.flags & (1u << L4_ipc_flag_error_indicator)) ? 0xE1u : 1u;
    }
    else if (role == 3)
    {
        /* Old-AS probe (as_move_relink). First wait for the go signal
         * from the pager (the suite main, known via the UTCB's
         * t_pager field written by write_utcb): a DIRECTED receive,
         * so the moved thread's pending send to B does not complete
         * against it -- while B waits for the pager, X's send is not
         * a viable partner and X blocks send-blocked with
         * ipc_from == B's global id instead (a send to a still
         * TS_ACTIVE B would take the kernel's pager-message fast path
         * and complete without blocking). Only then probe anylocal
         * with a finite timeout: a timeout (error indicator set)
         * means the moved thread is no longer linked in the old AS's
         * sibling list; a completed rendezvous means the walk found
         * its pending send there. */
        aslist_sys_ipc(utcb, L4_NILTHREAD, utcb->t_pager, 0, &from);
        const L4_msg_tag_t got =
            aslist_sys_ipc(utcb, L4_NILTHREAD, L4_ANYLOCALTHREAD,
                           (unsigned)IPC_TIMEOUT.raw, &from);
        result[2] = (got.flags & (1u << L4_ipc_flag_error_indicator))
                        ? ASLIST_PROBE_CLEAN
                        : ASLIST_PROBE_DIRTY;
    }
    else
    {
        /* Receiver: receive from L4_ANYLOCALTHREAD with a finite
         * receive timeout; verify the tag and the magic payload. */
        const L4_msg_tag_t got =
            aslist_sys_ipc(utcb, L4_NILTHREAD, L4_ANYLOCALTHREAD,
                           (unsigned)IPC_TIMEOUT.raw, &from);
        const L4_msg_tag_t expect = {
            .u = 1, .t = 0, .flags = 0, .label = LABEL_ASLIST_PEER};
        result[1] =
            (got.raw == expect.raw && utcb->mr[1] == LABEL_ASLIST_PEER_MAGIC)
                ? 2u
                : 0xE2u;
    }

    for (;;)
        aslist_sys_ipc(utcb, L4_NILTHREAD, utcb->global_id, 0, &from);
}

/* Create an unassigned raw thread (dest == space_specifier) with us as
 * scheduler and pager and a chosen UTCB address. Returns the global id
 * or L4_NILTHREAD. */
static L4_thread_id aslist_create_unassigned(unsigned thread_no, void *utcb)
{
    const L4_thread_id me = L4_my_global_id();
    const L4_thread_id id = L4_global_id(thread_no, 1);
    return L4_thread_control(id, id, me, me, utcb) == 1 ? id : L4_NILTHREAD;
}

/* Assign a first address space to the unassigned thread `owner` (which
 * must have us as pager) through SpaceControl (privileged syscall,
 * L4 X.2 p.47 -- this suite main is privileged, running
 * inside root's initial AS). `utcb_page` must be a 1024-byte aligned
 * buffer inside our rw segment. Returns true on success. */
static bool aslist_make_as(L4_thread_id owner, unsigned char *utcb_page)
{
    const unsigned kip = (unsigned)L4_kernel_interface(NULL, NULL, NULL);
    const L4_fpage_t kip_area =
        L4_fpage_add_rights(L4_fpage_log2(kip, 10), L4_readable);
    const L4_fpage_t utcb_area = L4_fpage_add_rights(
        L4_fpage_log2((unsigned)utcb_page, 10), L4_readable | L4_writable);
    unsigned old_ctrl = 0;
    return L4_space_control(owner, 0, kip_area, utcb_area, L4_NILTHREAD,
                            &old_ctrl) == 1;
}

/* Start a TS_ACTIVE thread whose pager is us via the pager start
 * protocol (tag u=2, label=0, mr[1] = entry, mr[2] = SP). The kernel
 * places the 8-word exception frame below mr[2], so the stack must have
 * 32 bytes of headroom below the SP value passed here; the entry stub
 * pops its arguments from [SP] upwards. */
static bool aslist_start_thread(L4_thread_id tid, void *entry, unsigned *sp)
{
    L4_set_msg_tag((L4_msg_tag_t){.u = 2, .t = 0, .flags = 0, .label = 0});
    L4_load_mr(1, (unsigned)entry);
    L4_load_mr(2, (unsigned)sp);
    L4_thread_id from;
    return !L4_ipc_failed(L4_ipc(
        tid, L4_NILTHREAD, L4_timeouts(L4_zero_time, L4_zero_time), &from));
}

/* Case: as_move_relink -- the modify path must relink a thread into the
 * new AS's sibling list on an address-space change.                    */
/* ------------------------------------------------------------------------- */

static void case_as_move_relink(void)
{
    const L4_thread_id me = L4_my_global_id();
    const unsigned my_no = L4_thread_no(me);

    /* B owns a fresh address space (AS2), created through SpaceControl
     * (we are privileged). B runs later as the old-AS probe. */
    const L4_thread_id b_id =
        aslist_create_unassigned(my_no + 0x140, aslist_utcb_b);
    ITEST_CHECK_MSG(b_id != L4_NILTHREAD, "as_move_relink: create B failed");
    if (b_id == L4_NILTHREAD)
        return;
    if (!aslist_make_as(b_id, aslist_utcb_b))
    {
        ITEST_CHECK_MSG(false, "as_move_relink: space_control B failed");
        raw_delete(b_id);
        return;
    }

    /* Prepare B to run inside AS2 as the old-AS probe (peer role 3)
     * below. aslist_make_as already activated B (TS_ACTIVE) and
     * installed its complete-address-space acceptor (write_utcb and
     * set_thread_state in syscall_space_control), so B can receive
     * through the pager-message path. Map the shared peer code pages,
     * B's stack and the result page into AS2 (B is the receiver, so
     * the items apply to B's AS). Two consecutive 1024-byte code
     * fpages, like sibling_head_delete: the loader places read-only
     * segments straight from the romfs image at romfs-file-offset
     * alignment, so the .text.aslist_peer subsection can start anywhere
     * in its first 1024-byte page and a subsection of up to 1024 bytes
     * always fits in the pair. AS2 MPU region budget: KIP + UTCB area
     * + 2 code pages + stack + result = 6 of 8. */
    const unsigned code_base = (unsigned)&aslist_peer_entry & ~0x3FFu;
    ITEST_CHECK_MSG((unsigned)&aslist_peer_run >= code_base &&
                        (unsigned)&aslist_peer_run < code_base + 2048,
                    "as_move_relink: peer body outside the code pages");
    const struct L4_map_item b_items[4] = {
        L4_map_item(L4_fpage_add_rights(L4_fpage_log2(code_base, 10),
                                        L4_readable | L4_executable),
                    code_base),
        L4_map_item(L4_fpage_add_rights(L4_fpage_log2(code_base + 1024, 10),
                                        L4_readable | L4_executable),
                    code_base + 1024),
        L4_map_item(
            L4_fpage_add_rights(L4_fpage_log2((unsigned)aslist_b_stack, 9),
                                L4_readable | L4_writable),
            (unsigned)aslist_b_stack),
        L4_map_item(
            L4_fpage_add_rights(L4_fpage_log2((unsigned)aslist_result, 9),
                                L4_readable | L4_writable),
            (unsigned)aslist_result),
    };
    L4_set_msg_tag((L4_msg_tag_t){.u = 0, .t = 8, .flags = 0, .label = 1});
    for (unsigned i = 0; i < 4; ++i)
        L4_load_map_item(1 + 2 * i, &b_items[i]);
    L4_thread_id map_from;
    if (L4_ipc_failed(L4_ipc(b_id, L4_NILTHREAD,
                             L4_timeouts(L4_zero_time, L4_zero_time),
                             &map_from)))
    {
        ITEST_CHECK_MSG(false, "as_move_relink: map items into AS2 failed");
        raw_delete(b_id);
        return;
    }

    /* Start B inside AS2 as the old-AS probe (peer role 3) BEFORE X
     * runs: B blocks receive-blocked waiting for the go signal from
     * its pager (us). This ordering is required -- while B is still
     * TS_ACTIVE, X's second send to B would take the kernel's
     * pager-message fast path (B's pager shares X's AS) and complete
     * without blocking; once B is receive-blocked on the directed go
     * receive, X's send is not a viable partner for B and X blocks
     * send-blocked with ipc_from == B's global id, which is what the
     * old-AS probe below matches. */
    aslist_result[2] = 0;
    unsigned *const b_sp =
        (unsigned *)(aslist_b_stack + sizeof aslist_b_stack) - 8;
    b_sp[0] = (unsigned)aslist_utcb_b; /* B's UTCB */
    b_sp[1] = 3;                       /* role: old-AS probe */
    b_sp[2] = (unsigned)aslist_result;
    b_sp[3] = probe_get_got();
    ITEST_CHECK_MSG(aslist_start_thread(b_id, &aslist_peer_entry, b_sp),
                    "as_move_relink: start B failed");
    ITEST_CHECK_MSG(child_recv_blocked(b_id),
                    "as_move_relink: B never blocked on the go receive");

    /* X is created IN AS2 (space specifier B, UTCB inside AS2's UTCB
     * page) ... */
    const L4_thread_id x_id = L4_global_id(my_no + 0x180, 1);
    if (L4_thread_control(x_id, b_id, me, me,
                          aslist_utcb_b + ITEST_UTCB_STRIDE) != 1)
    {
        ITEST_CHECK_MSG(false, "as_move_relink: create X in AS2 failed");
        raw_delete(b_id);
        return;
    }
    /* ... then moved into OUR address space (space specifier us). The
     * modify path must unlink X from AS2's sibling list and link it
     * into ours; the old code moved only the AS reference. The UTCB
     * moves to the free slot above ours in our AS's UTCB area (root's
     * own area; no framework child is alive in this case,
     * so the address is free). */
    if (L4_thread_control(x_id, me, me, me,
                          (unsigned char *)L4_my_utcb() + ITEST_UTCB_STRIDE) !=
        1)
    {
        ITEST_CHECK_MSG(false, "as_move_relink: move X into our AS failed");
        raw_delete(x_id);
        raw_delete(b_id);
        return;
    }

    /* Start X (pager start protocol). X runs the announcer in our AS
     * and blocks send-blocked to us. Stack args for the entry stub:
     * UTCB address, target global id, old-AS owner global id (B), GOT
     * base. */
    unsigned *const x_sp =
        (unsigned *)(aslist_x_stack + sizeof aslist_x_stack) - 8;
    x_sp[0] = (unsigned)((unsigned char *)L4_my_utcb() + ITEST_UTCB_STRIDE);
    x_sp[1] = (unsigned)me;
    x_sp[2] = (unsigned)b_id;
    x_sp[3] = probe_get_got();
    ITEST_CHECK_MSG(aslist_start_thread(x_id, &aslist_announce_entry, x_sp),
                    "as_move_relink: start X failed");
    ITEST_CHECK_MSG(child_send_blocked(x_id),
                    "as_move_relink: X never send-blocked");

    /* Probe X through the AS sibling list: receive from
     * L4_ANYLOCALTHREAD. The anylocal partner search walks our AS's
     * sibling list from as->first_thread and finds X's pending send
     * only if the AS-move relinked X into the list. On the old kernel
     * X is in no list of our AS and the probe times out. */
    L4_thread_id from;
    const L4_msg_tag_t tag =
        L4_ipc(L4_NILTHREAD, L4_ANYLOCALTHREAD,
               L4_timeouts(L4_zero_time, IPC_TIMEOUT), &from);
    ITEST_CHECK_MSG(!L4_ipc_failed(tag),
                    "as_move_relink: anylocal probe timed out");
    if (!L4_ipc_failed(tag))
    {
        ITEST_CHECK_MSG(tag.label == LABEL_ASLIST_REQ && tag.u == 1,
                        "as_move_relink: wrong probe label");
        unsigned v = 0;
        L4_store_mr(1, &v);
        ITEST_CHECK_MSG(v == LABEL_ASLIST_MAGIC,
                        "as_move_relink: wrong probe payload");
        /* Same-AS senders are reported by their local id, which the
         * kernel sets to the create-time UTCB address (the modify path
         * moves tcb->utcb but not tcb->local_id). */
        ITEST_CHECK_MSG(from ==
                            (L4_thread_id)(aslist_utcb_b + ITEST_UTCB_STRIDE),
                        "as_move_relink: probe from wrong sender");
    }

    /* --- Old-AS half: X must also be UNLINKED from AS2's list ------ */
    /* The announcer's second send (to B) completes only when B
     * receives, so X now parks send-blocked with ipc_from == B's
     * global id (B is receive-blocked on the go receive, so X's send
     * is not viable for B and blocks). Send #1 definitely completed
     * at the probe above, so a pending-send state now means send #2
     * (child_send_blocked polls with L4_schedule roundtrips that yield
     * the CPU to X). */
    ITEST_CHECK_MSG(child_send_blocked(x_id),
                    "as_move_relink: X never re-blocked on send #2");

    /* Release B's probe now that X is verifiably send-blocked on
     * send #2. Finite send timeout so a missing B fails cleanly
     * instead of wedging the suite. */
    L4_set_msg_tag(
        (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = LABEL_ASLIST_GO});
    ITEST_CHECK_MSG(
        !L4_ipc_failed(L4_ipc(b_id, L4_NILTHREAD,
                              L4_timeouts(IPC_TIMEOUT, L4_zero_time), &from)),
        "as_move_relink: go send to B failed");

    /* B's probe walks AS2's sibling list -- on the fixed kernel X is
     * no longer linked there, the walk finds nothing and the receive
     * times out (ASLIST_PROBE_CLEAN). If the modify path failed to
     * unlink X from the old AS's list, the walk finds X's pending
     * send (viable: ipc_from == B's global id) and the rendezvous
     * completes (ASLIST_PROBE_DIRTY). This is the half of the AS-move
     * fix that the new-AS probe above cannot see: that probe walks
     * OUR AS's list, not AS2's. */

    /* Wait (bounded) for B's report; each L4_schedule roundtrip yields
     * the CPU to B (B's probe needs up to IPC_TIMEOUT ticks). */
    bool reported = false;
    unsigned old_ctrl = 0;
    for (unsigned i = 0; i < 500 && !reported; ++i)
    {
        L4_schedule(b_id, (unsigned)-1, (unsigned)-1, (unsigned)-1,
                    (unsigned)-1, &old_ctrl);
        reported = (aslist_result[2] != 0);
    }
    ITEST_CHECK_MSG(reported, "as_move_relink: old-AS probe never reported");
    ITEST_CHECK_MSG(aslist_result[2] == ASLIST_PROBE_CLEAN,
                    "as_move_relink: moved thread still linked in the OLD AS's "
                    "sibling list");

    ITEST_CHECK_MSG(raw_delete(x_id), "as_move_relink: delete X failed");
    ITEST_CHECK_MSG(raw_delete(b_id), "as_move_relink: delete B failed");
}

/* ------------------------------------------------------------------------- */
/* Case: sibling_recycle -- delete_thread must not walk stale sibling       */
/* pointers of a recycled TCB that belongs to no address space.             */
/* ------------------------------------------------------------------------- */

static void case_sibling_recycle(void)
{
    const L4_thread_id me = L4_my_global_id();
    const unsigned my_no = L4_thread_no(me);
    child_ipc_error = 0;

    /* c1 (slot 1) and c2 (slot 2) live in our AS; the create path
     * inserts after the space specifier, so the sibling list is
     * main -> c2 -> c1. */
    const L4_thread_id c1 = itest_thread_spawn(1, echo_child_fn, (void *)me);
    const L4_thread_id c2 = itest_thread_spawn(2, echo_child_fn, (void *)me);
    ITEST_CHECK_MSG(c1 != L4_NILTHREAD, "sibling_recycle: spawn c1 failed");
    ITEST_CHECK_MSG(c2 != L4_NILTHREAD, "sibling_recycle: spawn c2 failed");
    if (c1 == L4_NILTHREAD || c2 == L4_NILTHREAD)
    {
        if (c1 != L4_NILTHREAD)
            cleanup_echo_child(1, c1);
        if (c2 != L4_NILTHREAD)
            cleanup_echo_child(2, c2);
        return;
    }

    /* Fill every free TCB slot with raw (unassigned) filler threads so
     * the next free slot is deterministic. */
    static L4_thread_id fillers[24];
    unsigned n_fillers = 0;
    for (unsigned i = 0; i < 24; ++i)
    {
        const L4_thread_id id = raw_create(my_no + 0x300 + i);
        if (id == L4_NILTHREAD)
            break;
        fillers[n_fillers++] = id;
    }

    /* Delete c2 (mid-list): exactly one TCB slot is free now -- c2's.
     * The old delete_thread left c2's own sibling pointers stale
     * (prev = main, next = c1). */
    ITEST_CHECK_MSG(itest_thread_delete(2),
                    "sibling_recycle: delete c2 failed");

    /* R lands on c2's recycled TCB slot. The old create_thread did not
     * initialize next_sibling/prev_sibling, so R inherits c2's stale
     * pointers while belonging to no address space. */
    const L4_thread_id r_id = raw_create(my_no + 0x1C0);
    ITEST_CHECK_MSG(r_id != L4_NILTHREAD, "sibling_recycle: create R failed");

    /* Retire one filler so c3 can be spawned, and the rest after the
     * probe (fewer stale-pointer walks on the unfixed kernel). */
    if (n_fillers > 0)
        raw_delete(fillers[--n_fillers]);

    /* c3 (slot 2 again) is created in our AS and inserted after main:
     * main -> c3 -> c1. It blocks send-blocked to us (announce
     * child). */
    const L4_thread_id c3 =
        itest_thread_spawn(2, announce_child_fn, (void *)me);
    ITEST_CHECK_MSG(c3 != L4_NILTHREAD, "sibling_recycle: spawn c3 failed");
    if (c3 != L4_NILTHREAD)
        ITEST_CHECK_MSG(child_send_blocked(c3),
                        "sibling_recycle: c3 never send-blocked");

    /* Deleting R must not touch any sibling list: R belongs to no
     * address space. On the old kernel delete_thread walked R's STALE
     * pointers and spliced main->next = c1, orphaning c3 from the
     * forward sibling list. */
    if (r_id != L4_NILTHREAD)
        ITEST_CHECK_MSG(raw_delete(r_id), "sibling_recycle: delete R failed");

    /* The anylocal partner search walks the sibling list and must
     * still find c3's pending send. On the old kernel the walk
     * main -> c1 -> NULL misses c3 and the probe times out. */
    if (c3 != L4_NILTHREAD)
    {
        L4_thread_id from;
        const L4_msg_tag_t tag =
            L4_ipc(L4_NILTHREAD, L4_ANYLOCALTHREAD,
                   L4_timeouts(L4_zero_time, IPC_TIMEOUT), &from);
        ITEST_CHECK_MSG(!L4_ipc_failed(tag),
                        "sibling_recycle: anylocal probe timed out");
        if (!L4_ipc_failed(tag))
        {
            ITEST_CHECK_MSG(tag.label == LABEL_PING && tag.u == 1,
                            "sibling_recycle: wrong probe label");
            unsigned v = 0;
            L4_store_mr(1, &v);
            ITEST_CHECK_MSG(v == 0xA11u, "sibling_recycle: wrong payload");
            ITEST_CHECK_MSG(L4_global_id_of(from) == c3,
                            "sibling_recycle: probe from wrong sender");
        }
        ITEST_CHECK_MSG(itest_thread_delete(2),
                        "sibling_recycle: delete c3 failed");
    }

    for (unsigned i = 0; i < n_fillers; ++i)
        raw_delete(fillers[i]);

    /* c1 must survive everything and stay pingable by global id. */
    ITEST_CHECK_MSG(ping_echo_child(c1, 55), "sibling_recycle: c1 lost");
    ITEST_CHECK_MSG(cleanup_echo_child(1, c1),
                    "sibling_recycle: cleanup c1 failed");
    ITEST_CHECK_MSG(child_ipc_error == 0,
                    "sibling_recycle: child protocol error");
}

/* ------------------------------------------------------------------------- */
/* Case: sibling_head_delete -- deleting the head of an AS's sibling list   */
/* must advance as->first_thread.                                           */
/* ------------------------------------------------------------------------- */

static void case_sibling_head_delete(void)
{
    const L4_thread_id me = L4_my_global_id();
    const unsigned my_no = L4_thread_no(me);
    L4_thread_id c_id = L4_NILTHREAD, r1_id = L4_NILTHREAD,
                 r2_id = L4_NILTHREAD, d_id = L4_NILTHREAD;
    static L4_thread_id fillers[24];
    unsigned n_fillers = 0;

    /* C owns a fresh address space (AS3) via SpaceControl (we are
     * privileged). C never runs. */
    c_id = aslist_create_unassigned(my_no + 0x200, aslist_utcb_c);
    ITEST_CHECK_MSG(c_id != L4_NILTHREAD,
                    "sibling_head_delete: create C failed");
    if (c_id == L4_NILTHREAD)
        return;
    if (!aslist_make_as(c_id, aslist_utcb_c))
    {
        ITEST_CHECK_MSG(false, "sibling_head_delete: space_control C failed");
        goto out;
    }

    /* R1 and R2 are created IN AS3 (UTCBs inside AS3's UTCB page);
     * the sibling list is main-of-AS3 -> R2 -> R1 (each create inserts
     * after the space specifier C). */
    r1_id = L4_global_id(my_no + 0x240, 1);
    r2_id = L4_global_id(my_no + 0x280, 1);
    if (L4_thread_control(r1_id, c_id, me, me,
                          aslist_utcb_c + ITEST_UTCB_STRIDE) != 1 ||
        L4_thread_control(r2_id, c_id, me, me,
                          aslist_utcb_c + 2 * ITEST_UTCB_STRIDE) != 1)
    {
        ITEST_CHECK_MSG(false, "sibling_head_delete: create runners failed");
        goto out;
    }
    /* Initialize the runners' UTCBs: the create path does not call
     * write_utcb, so re-invoke thread-control on the existing threads
     * -- the modify path calls write_utcb, which also installs the
     * kernel's complete-address-space acceptor that the map items
     * below need. */
    if (L4_thread_control(r1_id, c_id, me, me,
                          aslist_utcb_c + ITEST_UTCB_STRIDE) != 1 ||
        L4_thread_control(r2_id, c_id, me, me,
                          aslist_utcb_c + 2 * ITEST_UTCB_STRIDE) != 1)
    {
        ITEST_CHECK_MSG(false, "sibling_head_delete: init runner UTCBs failed");
        goto out;
    }

    /* Map the runner code pages, both stack pages and the result page
     * into AS3 (map items apply their side effects to the receiver's
     * AS; the runners share AS3, so one message to R1 suffices). The
     * peer entry and body share the dedicated .text.aslist_peer
     * subsection (kept consecutive by the linker), but the loader
     * places read-only segments straight from the romfs image at
     * whatever alignment the romfs file offset happens to have -- NOT
     * necessarily 512- or 1024-byte aligned -- so the subsection can
     * straddle the 1024-byte window that contains its start. Map TWO
     * consecutive 1024-byte fpages: a subsection of up to 1024 bytes
     * starting anywhere in the first page always fits in the pair
     * (the subsection is ~512 bytes with this toolchain at -O0). */
    const unsigned code_base = (unsigned)&aslist_peer_entry & ~0x3FFu;
    ITEST_CHECK_MSG((unsigned)&aslist_peer_run >= code_base &&
                        (unsigned)&aslist_peer_run < code_base + 2048,
                    "sibling_head_delete: peer body outside the code pages");
    const struct L4_map_item items[5] = {
        L4_map_item(L4_fpage_add_rights(L4_fpage_log2(code_base, 10),
                                        L4_readable | L4_executable),
                    code_base),
        L4_map_item(L4_fpage_add_rights(L4_fpage_log2(code_base + 1024, 10),
                                        L4_readable | L4_executable),
                    code_base + 1024),
        L4_map_item(
            L4_fpage_add_rights(L4_fpage_log2((unsigned)aslist_stack1, 9),
                                L4_readable | L4_writable),
            (unsigned)aslist_stack1),
        L4_map_item(
            L4_fpage_add_rights(L4_fpage_log2((unsigned)aslist_stack2, 9),
                                L4_readable | L4_writable),
            (unsigned)aslist_stack2),
        L4_map_item(
            L4_fpage_add_rights(L4_fpage_log2((unsigned)aslist_result, 9),
                                L4_readable | L4_writable),
            (unsigned)aslist_result),
    };
    L4_set_msg_tag((L4_msg_tag_t){.u = 0, .t = 10, .flags = 0, .label = 1});
    for (unsigned i = 0; i < 5; ++i)
        L4_load_map_item(1 + 2 * i, &items[i]);
    L4_thread_id from;
    if (L4_ipc_failed(L4_ipc(r1_id, L4_NILTHREAD,
                             L4_timeouts(L4_zero_time, L4_zero_time), &from)))
    {
        ITEST_CHECK_MSG(false, "sibling_head_delete: map items failed");
        goto out;
    }

    /* Fill every free TCB slot so the next free slot is deterministic. */
    for (unsigned i = 0; i < 24; ++i)
    {
        const L4_thread_id id = raw_create(my_no + 0x400 + i);
        if (id == L4_NILTHREAD)
            break;
        fillers[n_fillers++] = id;
    }

    /* Delete C -- the HEAD of AS3's sibling list. The fixed kernel
     * advances as->first_thread to the next thread (R2); the old
     * kernel left it pointing at the freed TCB. Exactly one TCB slot
     * is free now: C's. */
    ITEST_CHECK_MSG(raw_delete(c_id), "sibling_head_delete: delete C failed");
    c_id = L4_NILTHREAD;

    /* D is created in OUR AS and lands on C's recycled TCB slot (the
     * only free one). On the old kernel AS3's stale first_thread now
     * points at D, whose sibling pointers the create path overwrote
     * with OUR AS's links -- walks of AS3's list dead-end instead of
     * reaching R1/R2. On the fixed kernel AS3's list head is R2 and D
     * is properly linked into our AS, so AS3 is unaffected. */
    d_id = L4_global_id(my_no + 0x2C0, 1);
    if (L4_thread_control(d_id, me, me, me,
                          (unsigned char *)L4_my_utcb() +
                              2 * ITEST_UTCB_STRIDE) != 1)
        ITEST_CHECK_MSG(false, "sibling_head_delete: create D failed");

    for (unsigned i = 0; i < n_fillers; ++i)
        raw_delete(fillers[i]);
    n_fillers = 0;

    /* Start R2 (receiver role) and wait until it is recv-blocked, then
     * start R1 (sender role). Their anylocal exchange walks AS3's
     * sibling list in both directions. */
    aslist_result[0] = 0;
    aslist_result[1] = 0;
    unsigned *const sp2 =
        (unsigned *)(aslist_stack2 + sizeof aslist_stack2) - 8;
    sp2[0] = (unsigned)(aslist_utcb_c + 2 * ITEST_UTCB_STRIDE); /* R2's UTCB */
    sp2[1] = 2; /* role: receiver */
    sp2[2] = (unsigned)aslist_result;
    sp2[3] = probe_get_got(); /* GOT base (r9) */
    ITEST_CHECK_MSG(aslist_start_thread(r2_id, &aslist_peer_entry, sp2),
                    "sibling_head_delete: start R2 failed");
    ITEST_CHECK_MSG(child_recv_blocked(r2_id),
                    "sibling_head_delete: R2 never recv-blocked");

    unsigned *const sp1 =
        (unsigned *)(aslist_stack1 + sizeof aslist_stack1) - 8;
    sp1[0] = (unsigned)(aslist_utcb_c + ITEST_UTCB_STRIDE); /* R1's UTCB */
    sp1[1] = 1;                                             /* role: sender */
    sp1[2] = (unsigned)aslist_result;
    sp1[3] = probe_get_got(); /* GOT base (r9) */
    ITEST_CHECK_MSG(aslist_start_thread(r1_id, &aslist_peer_entry, sp1),
                    "sibling_head_delete: start R1 failed");

    /* Wait (bounded) for both runners to report through the result
     * page; each L4_schedule roundtrip yields the CPU to them. */
    bool reported = false;
    unsigned old_ctrl;
    for (unsigned i = 0; i < 500 && !reported; ++i)
    {
        L4_schedule(r1_id, (unsigned)-1, (unsigned)-1, (unsigned)-1,
                    (unsigned)-1, &old_ctrl);
        reported = (aslist_result[0] != 0 && aslist_result[1] != 0);
    }
    ITEST_CHECK_MSG(reported, "sibling_head_delete: runners never reported");
    ITEST_CHECK_MSG(aslist_result[0] == 1,
                    "sibling_head_delete: sender failed (AS3 walk broken?)");
    ITEST_CHECK_MSG(aslist_result[1] == 2,
                    "sibling_head_delete: receiver failed (AS3 walk broken?)");

out:
    for (unsigned i = 0; i < n_fillers; ++i)
        raw_delete(fillers[i]);
    if (r1_id != L4_NILTHREAD)
        raw_delete(r1_id);
    if (r2_id != L4_NILTHREAD)
        raw_delete(r2_id);
    if (d_id != L4_NILTHREAD)
        raw_delete(d_id);
    if (c_id != L4_NILTHREAD)
        raw_delete(c_id);
}

/* ------------------------------------------------------------------------- */
/* Suite entry point                                                         */
/* ------------------------------------------------------------------------- */

void itest_suite_main(void)
{
    static const struct itest_case cases[] = {
        /* sibling_unlink runs first: every other case deletes children,
         * and on a kernel without the prev_sibling fixup those deletes
         * corrupt the address-space sibling list (silently -- the other
         * cases only probe by global id). A later sibling-list walk would
         * then hit the dangling entries instead of cleanly missing the
         * probe child, wedging the suite instead of failing the case. */
        {"sibling_unlink", case_sibling_unlink},
        /* The issue-#48 cases run right after sibling_unlink: on an
         * unfixed kernel every case that deletes children corrupts the
         * address-space sibling list, and these cases probe it via
         * L4_ANYLOCALTHREAD walks (a corrupted list can wedge a walk
         * instead of cleanly missing the probe). The cases below probe
         * only by global id and are unaffected. */
        {"as_move_relink", case_as_move_relink},
        {"sibling_recycle", case_sibling_recycle},
        {"sibling_head_delete", case_sibling_head_delete},
        {"insert_order", case_insert_order},
        {"delete_middle", case_delete_middle},
        {"tcb_exhaustion", case_tcb_exhaustion},
        {"create_delete_churn", case_create_delete_churn},
        {"hardfault_kill", case_hardfault_kill},
        {"spawn_frame_write", case_spawn_frame_write},
        {"space_control_kthread", case_space_control_kthread},
        /* stack_canary runs last: it spawns/pings/deletes a slot1 child
         * of its own and only reads KIP words otherwise, so it does not
         * disturb the ordering-sensitive cases above. */
        {"stack_canary", case_stack_canary},
    };
    itest_run("itest_kthread", cases, sizeof(cases) / sizeof(cases[0]));
}
