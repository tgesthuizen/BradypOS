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
#include <l4/schedule.h>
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
/* Case: spawn_frame_write -- copy_payload() wild write through stale ctx.sp */
/* ------------------------------------------------------------------------- */

/* Stack for the raw probe threads of case_spawn_frame_write. Static so
 * the parent can fill it with a canary and inspect it directly (all
 * threads of a test binary share one address space). */
#define PROBE_STACK_SIZE 1024
static unsigned char probe_stack[PROBE_STACK_SIZE] __attribute__((aligned(16)));

/* UTCBs for the probe threads, carved out of this binary's 512-byte
 * __utcb page at the same 160-byte-stride offsets the framework uses for
 * its child slots (sizeof(L4_utcb_t) = 140 <= 160). This case uses no
 * framework children, so both slot areas are free; cases run
 * sequentially and every other case deletes its children. */
extern L4_utcb_t __utcb;
#define PROBE_UTCB_1 ((L4_utcb_t *)((unsigned char *)&__utcb + 160))
#define PROBE_UTCB_2 ((L4_utcb_t *)((unsigned char *)&__utcb + 320))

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
        {"insert_order", case_insert_order},
        {"delete_middle", case_delete_middle},
        {"tcb_exhaustion", case_tcb_exhaustion},
        {"create_delete_churn", case_create_delete_churn},
        {"hardfault_kill", case_hardfault_kill},
        {"spawn_frame_write", case_spawn_frame_write},
    };
    itest_run("itest_kthread", cases, sizeof(cases) / sizeof(cases[0]));
}
