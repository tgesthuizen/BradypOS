/*
 * Integration test for the kernel's kalarm event list and kevent
 * lifecycle (kern/kalarm.c, kern/thread.c, kern/syscall/ipc.c).
 *
 * Regression tests for the kernel bugfixes on this branch:
 *
 * 1. kalarm list corruption (kern/kalarm.c, fixed in 43af74bb6): the old
 *    register_kalarm_event treated the insertion-point successor as the
 *    predecessor (dropping the list tail from forward traversal and
 *    creating backward cycles), and update_kalarm_event computed the
 *    insertion point before unlinking. The reschedule event is
 *    re-registered via update_kalarm_event on EVERY context switch, so
 *    the list practically always has >= 1 event and new events insert
 *    mid-list; on the old kernel such inserts orphan pending events and
 *    threads never wake. Cases: timeout_wakeup, multi_event_calendar,
 *    timeout_early_wakeup_pause.
 *
 * 2. kevent lifecycle (kern/thread.c set_thread_state/delete_thread,
 *    kern/syscall/ipc.c set_thread_timeout, fixed in b33e39264): a
 *    thread's kevent is shared between pause (KALARM_UNPAUSE) and IPC
 *    timeouts (KALARM_TIMEOUT); the old code never unregistered it when
 *    a blocked thread was woken before its timeout fired, so
 *    re-registering the same event corrupted the kalarm list, and
 *    pause_thread kasserts kevent.prev/next == NULL on the stale event
 *    (kernel panic in debug builds). Cases:
 *    timeout_early_wakeup_reblock, timeout_early_wakeup_pause,
 *    pause_after_early_timeout.
 *
 * 3. find_ipc_partner_local double-advance (kern/syscall/ipc.c, fixed in
 *    9caa4136f): NOT covered by this suite -- see the local-id finding
 *    below. The local_id_ipc case substitutes a find_ipc_partner_anylocal
 *    test with three siblings.
 *
 * 4. zero-timeout wedge (kern/syscall/ipc.c set_thread_timeout, fixed in
 *    3de2b8024): L4_is_time_equal() compares time values and both
 *    L4_never and L4_zero_time have mantissa 0, so the L4_never check
 *    matched a zero timeout first and the IPC blocked forever with no
 *    kalarm event registered. The kernel now compares the raw encoding:
 *    raw 0 is L4_never, any other zero-mantissa duration polls and
 *    fails immediately with a timeout error when the phase cannot
 *    complete. Cases: zero_send_timeout_poll, zero_recv_timeout_poll,
 *    zero_timeout_poll_success.
 *
 * 5. unbounded do_ipc/ipc_recv recursion (kern/syscall/ipc.c, fixed in
 *    8cc11af0f): completing a send-blocked partner's receive phase
 *    recursed into do_ipc() while the partner stayed TS_SEND_BLOCKED,
 *    so partner walks re-found blocked threads forever and the
 *    512-byte kernel stack overflowed (silent BSS corruption, no MPU).
 *    The kernel now marks completed senders TS_IPC_COMPLETING and
 *    drains their receive phases iteratively in syscall_ipc(). Case:
 *    anylocal_send_cycle. Expected fail-before mode on the old kernel:
 *    machine wedge/panic (runner timeout or fault), not a clean wrong
 *    result.
 *
 * 6. NULL deref in the ipc_send() not-ready log (kern/syscall/ipc.c,
 *    find_ipc_partner): the global-id search returned notready
 *    WITHOUT setting *tcb_out when the thread existed but was not in
 *    the required state, and the notready dbg_log dereferenced
 *    to_tcb->global_id -- NULL on exactly that path. Latent in
 *    practice (dbg_log is runtime-gated by debug_should_log[], which
 *    nothing sets), but wrong and faulting on platforms that trap
 *    near-0 reads. find_ipc_partner now sets *tcb_out whenever the
 *    requested thread exists, and the log falls back to the requested
 *    specifier. The zero_send_timeout_poll case exercises this path
 *    (send to an existing but busy-polling partner) and must keep
 *    passing.
 *
 * 7. timepoint timeout panic (kern/syscall/ipc.c set_thread_timeout):
 *    any userspace program could reset the machine by passing an
 *    absolute-timeout (point=1) encoding -- the kernel panicked on
 *    it. The kernel now fails the phase cleanly with a timeout error
 *    in the respective phase (no dedicated error code exists: the
 *    L4_ipc_error_t err field is 3 bits, all eight codes assigned).
 *    Case: timepoint_timeout_error. Expected fail-before mode on the
 *    old kernel: kernel panic -> processor reset (runner
 *    timeout/fault), not a clean wrong result.
 *
 * 8. thread-mode heap-mutation atomicity (kern/syscall/ipc.c
 *    do_ipc()/do_ipc_receive_phase(), kern/syscall/space_control.c,
 *    kern/syscall/thread_control.c and all previously plain
 *    cpsid/cpsie critical sections): kernel-thread (thread-mode)
 *    scheduler-heap/kalarm mutations ran unprotected and could be
 *    suspended mid-RMW by SysTick (every tick) or PendSV (every 10
 *    ticks, via the reschedule kalarm event) preemption, interleaving
 *    with the preemptor's own heap ops. All thread-mode mutation
 *    sites are now wrapped in nestable PRIMASK save/restore critical
 *    sections (kern/platform.h). Case: ipc_resched_stress -- an
 *    IPC-heavy ping-pong + churn workload that samples the race window
 *    at every tick; whether the race reproduces within a bounded run
 *    is timing-dependent (see the case comment and the commit
 *    report).
 *
 * Local-id finding (research result, why no case addresses children by
 * local id): tcb->local_id is set to the UTCB location at create
 * (kern/syscall/thread_control.c: local_id = utcb_location). The
 * framework passes &__utcb + 160 * slot as utcb_location
 * (tests/framework/itest.c, ITEST_UTCB_STRIDE = 160) and __utcb is
 * 512-byte aligned (tests/framework/data.s, .align 9), so the children's
 * genuine local ids are &__utcb+160 and &__utcb+320, whose low 7 bits are
 * 0x20/0x40. L4_is_local_id() (include/l4/thread.h) requires low 7 bits
 * == 0, so a child's genuine local id never dispatches to
 * find_ipc_partner_local -- find_ipc_partner falls through to the global
 * id lookup and reports nonexistent_partner, on any kernel. Moreover
 * L4_local_id_of() is declared in include/l4/thread.h but defined nowhere
 * in lib/l4, so there is no public API to derive a local id from a global
 * id; L4_my_local_id() only yields the caller's own id. The one genuine
 * local id that IS constructible from userspace (the main thread's own,
 * via L4_my_local_id()) belongs to the thread at sibling index 0
 * (as->first_thread, kern/memory.c create_as), which the old
 * double-advance loop examined first -- so it cannot regression-test the
 * double-advance fix either. Per the suite instructions no masked/fake id
 * is forced; local_id_ipc therefore exercises find_ipc_partner_anylocal
 * (L4_ANYLOCALTHREAD) with main + 2 children and the
 * find_ipc_partner_local happy path via the genuine local id the kernel
 * hands to a receiver (in the same address space the `from` out parameter
 * is the sender's UTCB address, and children reply to it).
 *
 * Finite timeout encoding (include/l4/time.h): L4_time_t is
 * { m:10, e:5, point:1 }; the kernel converts a relative timeout to
 * systick ticks as (m << e) / 10 (kern/syscall/ipc.c set_thread_timeout;
 * one systick tick = 10 ms, kern/systick.c). L4_never (raw 0) registers
 * no event and waits forever; any other zero-mantissa encoding is a
 * zero timeout and polls -- the kernel compares the raw encoding in
 * set_thread_timeout() because L4_is_time_equal() (lib/l4/schedule.c)
 * cannot distinguish the two (both adjust to value 0). Every finite
 * timeout here uses m > 0 and point == 0; timepoint (point=1)
 * encodings are covered separately by timepoint_timeout_error (the
 * kernel rejects them with a clean phase error instead of panicking);
 * the zero-timeout poll behavior itself is covered by the
 * zero_*_timeout_poll cases. Encodings used (m << e is
 * always an exact multiple of 10):
 *   50 ticks:  m = 500,  e = 0   (raw 500)
 *   100 ticks: m = 1000, e = 0   (raw 1000)
 *   200 ticks: m = 1000, e = 1   (raw 2024)
 *   300 ticks: m = 750,  e = 2   (raw 2798)
 *
 * Timeout error reporting (kern/syscall/ipc.c do_ipc_timeout): the woken
 * thread's mr[0] gets the L4_ipc_flag_error_indicator flag and
 * utcb->error = { err = L4_ipc_error_timeout, p = (state ==
 * TS_RECV_BLOCKED) }, i.e. L4_error_code() == p | (err << 1); for a
 * receive-phase timeout p == 1.
 *
 * Bounding: every main-thread IPC wait runs with a finite recv timeout
 * and is additionally backstopped by a rescuer child that busy-polls
 * itest_clock() (it never blocks, so a broken kalarm list cannot wedge
 * it) and sends a LABEL_RESCUE message when a wait's deadline plus
 * RESCUE_SLACK ticks passes without main waking. A rescue turns a
 * dropped-event regression into a case FAIL instead of an infinite hang.
 * All flag waits use bounded clock-polling loops. Waits that verify a
 * child's own kalarm event (unpause/timeout) are verified by main via
 * bounded clock polling of shared flags, never by unbounded joins.
 */

#include "itest.h"

#include <l4/ipc.h>
#include <l4/schedule.h>
#include <stddef.h>

/* Message labels used between main and its children. Must not collide
 * with ITEST_LABEL_THREAD_DONE (0xD0E, tests/framework/itest.c). */
#define LABEL_RESCUE 0x5C1u
#define LABEL_EARLY 0xEA1u
#define LABEL_REQ 0x2A1u
#define LABEL_REP 0x2A2u
#define LABEL_LOCALID 0x1D1u

/* Finite relative timeouts, see the header comment for the encoding. */
#define TIMEOUT_50T ((L4_time_t){.m = 500, .e = 0, .point = 0})
#define TIMEOUT_100T ((L4_time_t){.m = 1000, .e = 0, .point = 0})
#define TIMEOUT_200T ((L4_time_t){.m = 1000, .e = 1, .point = 0})
#define TIMEOUT_300T ((L4_time_t){.m = 750, .e = 2, .point = 0})

/* Systick ticks represented by the encodings above ((m << e) / 10). */
#define TICKS_50 50u
#define TICKS_100 100u
#define TICKS_200 200u
#define TICKS_300 300u

/* Accepted wake latency after a timeout deadline, and the extra margin
 * the rescuer backstop waits before intervening. RESCUE_SLACK must be
 * larger than WAKE_SLACK so a valid-but-late wake still beats the
 * rescue. */
#define WAKE_SLACK 100u
#define RESCUE_SLACK 200u

/* Ticks between arming an early-sender cycle and its message. */
#define EARLY_DELTA 20u

/* Bounds for flag-polling loops, in ticks. */
#define POLL_BOUND 300u
#define GO_BOUND 3000u

/* ------------------------------------------------------------------------- */
/* Rescuer backstop (slot 2)                                                  */
/* ------------------------------------------------------------------------- */

/* Shared with the rescuer child. Main publishes a wait by writing
 * rsc_deadline, then rsc_main_woke = 0, then rsc_cycle (last, so the
 * rescuer never sees a new cycle with a stale deadline). */
static volatile unsigned rsc_cycle;
static volatile unsigned rsc_deadline;
static volatile unsigned rsc_main_woke;
static volatile unsigned rsc_done;
static volatile unsigned rsc_rescued;

static unsigned wait_id_counter;

static void reset_ctl(void)
{
    rsc_cycle = 0;
    rsc_deadline = 0;
    rsc_main_woke = 0;
    rsc_done = 0;
    rsc_rescued = 0;
    wait_id_counter = 0;
}

/* Backstop thread: busy-polls the clock and the shared control block. It
 * never blocks on anything kalarm-based, so it stays runnable even when
 * the kalarm list is corrupted. If a wait's deadline passes while main is
 * still blocked, it sends LABEL_RESCUE so the case fails cleanly instead
 * of hanging, then parks forever (recv-block on self; L4_never registers
 * no kalarm event). */
static void rescuer_fn(void *arg)
{
    const L4_thread_id main_id = (L4_thread_id)arg;
    L4_thread_id from;

    for (;;)
    {
        if (rsc_done)
            return;
        const unsigned c = rsc_cycle;
        if (c == 0)
            continue;
        const unsigned dl = rsc_deadline;
        while (itest_clock() < dl && !rsc_main_woke && rsc_cycle == c)
            ;
        /* Re-check after the poll: main may have woken (or re-armed)
         * while this thread was preempted. */
        if (rsc_cycle != c || rsc_main_woke)
            continue;
        if (rsc_done)
            return;
        rsc_rescued = c;
        L4_set_msg_tag(
            (L4_msg_tag_t){.u = 0, .t = 0, .flags = 0, .label = LABEL_RESCUE});
        L4_ipc(main_id, L4_NILTHREAD, L4_timeouts(L4_never, L4_never), &from);
        for (;;)
            L4_ipc(L4_NILTHREAD, L4_my_global_id(),
                   L4_timeouts(L4_never, L4_never), &from);
    }
}

/* ------------------------------------------------------------------------- */
/* Main-thread wait helpers                                                   */
/* ------------------------------------------------------------------------- */

struct wait_result
{
    L4_msg_tag_t tag;
    unsigned long delta;
    int rescued;
};

/* Arms the rescuer backstop for a wait of `ticks` ticks and returns the
 * start time for delta measurement. */
static unsigned long arm_wait(unsigned ticks)
{
    const unsigned long t0 = itest_clock();
    rsc_deadline = (unsigned)(t0 + ticks + RESCUE_SLACK);
    rsc_main_woke = 0;
    rsc_cycle = ++wait_id_counter;
    return t0;
}

static struct wait_result end_wait(L4_msg_tag_t tag, unsigned long t0)
{
    struct wait_result r;
    rsc_main_woke = 1;
    rsc_cycle = 0;
    r.tag = tag;
    r.delta = itest_clock() - t0;
    r.rescued = (tag.label == LABEL_RESCUE) && !L4_ipc_failed(tag);
    return r;
}

/* Recv-block (send phase skipped) from `from_spec` with a finite recv
 * timeout of `ticks` ticks, backstopped by the rescuer. */
static struct wait_result main_wait(L4_thread_id from_spec,
                                    L4_time_t recv_timeout, unsigned ticks)
{
    const unsigned long t0 = arm_wait(ticks);
    L4_thread_id from;
    const L4_msg_tag_t tag = L4_ipc(L4_NILTHREAD, from_spec,
                                    L4_timeouts(L4_never, recv_timeout), &from);
    return end_wait(tag, t0);
}

/* Checks that a wait woke via the IPC timeout path: error flag set,
 * L4_ipc_error_timeout in the receive phase, and the clock delta inside
 * a sane window around the deadline. */
static void check_timeout_wake(const struct wait_result *r, unsigned ticks)
{
    ITEST_CHECK_MSG(!r->rescued, "backstopped: event never fired");
    ITEST_CHECK_MSG(L4_ipc_failed(r->tag), "timeout wake without error");
    const unsigned err = L4_error_code();
    ITEST_CHECK_MSG(((err >> 1) & 7) == L4_ipc_error_timeout,
                    "wrong IPC error code");
    ITEST_CHECK_MSG((err & 1) == 1, "timeout in wrong IPC phase");
    ITEST_CHECK_MSG(r->delta + 1 >= ticks, "woke before its deadline");
    ITEST_CHECK_MSG(r->delta <= ticks + WAKE_SLACK, "woke long after deadline");
}

/* Ends the rescuer: if it ever delivered a backstop message it parked
 * itself (delete without join); otherwise signal done, join its
 * completion message and delete it. */
static void finish_rescuer(void)
{
    if (rsc_rescued != 0)
    {
        ITEST_CHECK_MSG(itest_thread_delete(2), "rescuer delete failed");
        return;
    }
    rsc_done = 1;
    const int code = itest_thread_join(2);
    ITEST_CHECK_MSG(code == 0, "rescuer exit code != 0");
    ITEST_CHECK_MSG(itest_thread_delete(2), "rescuer delete failed");
}

/* ------------------------------------------------------------------------- */
/* Actor children (slot 1)                                                    */
/* ------------------------------------------------------------------------- */

/* Early sender control: main publishes es_send_time, then es_go = cycle. */
static volatile unsigned es_go;
static volatile unsigned es_send_time;
static volatile unsigned es_cycles;
static volatile unsigned es_done;

/* Sends LABEL_EARLY (mr[1] = cycle) to main once per cycle after
 * busy-waiting until es_send_time, then parks. The send blocks until main
 * recv-blocks, so it self-synchronizes with main's wait. */
static void early_sender_busy_fn(void *arg)
{
    const L4_thread_id main_id = (L4_thread_id)arg;
    L4_thread_id from;

    for (unsigned c = 1; c <= es_cycles; ++c)
    {
        const unsigned long start = itest_clock();
        while (es_go < c && itest_clock() - start < GO_BOUND)
            ;
        if (es_go < c)
            break;
        while (itest_clock() < es_send_time)
            ;
        L4_set_msg_tag(
            (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = LABEL_EARLY});
        L4_load_mr(1, c);
        L4_ipc(main_id, L4_NILTHREAD, L4_timeouts(L4_never, L4_never), &from);
    }
    es_done = 1;
    for (;;)
        L4_ipc(L4_NILTHREAD, L4_my_global_id(), L4_timeouts(L4_never, L4_never),
               &from);
}

/* Same as early_sender_busy_fn, but passes the time by pausing itself
 * via L4_thread_switch (registers an UNPAUSE kalarm event at now+1)
 * instead of busy-waiting. */
static void early_sender_pause_fn(void *arg)
{
    const L4_thread_id main_id = (L4_thread_id)arg;
    L4_thread_id from;

    for (unsigned c = 1; c <= es_cycles; ++c)
    {
        const unsigned long start = itest_clock();
        while (es_go < c && itest_clock() - start < GO_BOUND)
            ;
        if (es_go < c)
            break;
        L4_yield();
        L4_set_msg_tag(
            (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = LABEL_EARLY});
        L4_load_mr(1, c);
        L4_ipc(main_id, L4_NILTHREAD, L4_timeouts(L4_never, L4_never), &from);
    }
    es_done = 1;
    for (;;)
        L4_ipc(L4_NILTHREAD, L4_my_global_id(), L4_timeouts(L4_never, L4_never),
               &from);
}

/* Pause actor control (multi_event_calendar phases b and c). */
static volatile unsigned pa_go;
static volatile unsigned pa_woke;
static volatile unsigned long pa_woke_at;

/* Waits for pa_go, pauses itself once via L4_thread_switch (UNPAUSE
 * kalarm event at now+1), records the wake, then parks. */
static void pause_actor_fn(void *arg)
{
    (void)arg;
    L4_thread_id from;
    const unsigned long start = itest_clock();
    while (!pa_go && itest_clock() - start < GO_BOUND)
        ;
    if (pa_go)
    {
        pa_go = 0;
        L4_yield();
        pa_woke_at = itest_clock();
        pa_woke = 1;
    }
    for (;;)
        L4_ipc(L4_NILTHREAD, L4_my_global_id(), L4_timeouts(L4_never, L4_never),
               &from);
}

/* Timeout actor control (multi_event_calendar phase a). */
static volatile unsigned ta_go;
static volatile unsigned ta_woke;
static volatile unsigned ta_err;
static volatile unsigned long ta_woke_at;

/* Waits for ta_go, recv-blocks from itself with a finite 100-tick
 * timeout (nobody ever sends, so it must wake with the timeout error),
 * records the result, then parks. */
static void timeout_actor_fn(void *arg)
{
    (void)arg;
    L4_thread_id from;
    const unsigned long start = itest_clock();
    while (!ta_go && itest_clock() - start < GO_BOUND)
        ;
    if (ta_go)
    {
        const L4_msg_tag_t tag =
            L4_ipc(L4_NILTHREAD, L4_my_global_id(),
                   L4_timeouts(L4_never, TIMEOUT_100T), &from);
        ta_err = L4_error_code();
        ta_woke_at = itest_clock();
        ta_woke = L4_ipc_failed(tag) ? 1u : 2u;
    }
    for (;;)
        L4_ipc(L4_NILTHREAD, L4_my_global_id(), L4_timeouts(L4_never, L4_never),
               &from);
}

/* ------------------------------------------------------------------------- */
/* Cases                                                                      */
/* ------------------------------------------------------------------------- */

/* Plain single finite recv timeout to a partner that exists but never
 * sends (the rescuer). Targets bug 1 (mid-list insert drops the event)
 * and the basic IPC timeout path. */
static void case_timeout_wakeup(void)
{
    reset_ctl();
    const L4_thread_id rescuer =
        itest_thread_spawn(2, rescuer_fn, (void *)L4_my_global_id());
    ITEST_CHECK_MSG(rescuer != L4_NILTHREAD, "rescuer spawn failed");
    if (rescuer == L4_NILTHREAD)
        return;

    const struct wait_result r = main_wait(rescuer, TIMEOUT_200T, TICKS_200);
    check_timeout_wake(&r, TICKS_200);

    finish_rescuer();
}

/* Several pending kalarm events with distinct deadlines must each fire:
 * (a) main's 300-tick recv timeout while an actor's own 100-tick timeout
 *     is pending (plus the ever-pending reschedule event);
 * (b) a child pauses itself via L4_thread_switch (UNPAUSE event at
 *     now+1) and must wake -- verified by main via bounded clock polling;
 * (c) combined: the child pauses while main has a pending 200-tick
 *     timeout; both must wake, the child long before main's deadline.
 * Targets bug 1. */
static void case_multi_event_calendar(void)
{
    reset_ctl();
    const L4_thread_id rescuer =
        itest_thread_spawn(2, rescuer_fn, (void *)L4_my_global_id());
    ITEST_CHECK_MSG(rescuer != L4_NILTHREAD, "rescuer spawn failed");
    if (rescuer == L4_NILTHREAD)
        return;

    /* --- phase (a): two pending timeouts with distinct deadlines --- */
    ta_go = 0;
    ta_woke = 0;
    ta_err = 0;
    ta_woke_at = 0;
    const L4_thread_id actor = itest_thread_spawn(1, timeout_actor_fn, NULL);
    ITEST_CHECK_MSG(actor != L4_NILTHREAD, "actor spawn failed");
    if (actor == L4_NILTHREAD)
    {
        finish_rescuer();
        return;
    }
    const unsigned long t0 = itest_clock();
    ta_go = 1;
    const struct wait_result r = main_wait(rescuer, TIMEOUT_300T, TICKS_300);
    check_timeout_wake(&r, TICKS_300);
    /* The actor's 100-tick timeout must have fired well before main's
     * 300-tick deadline. */
    ITEST_CHECK_MSG(ta_woke == 1, "actor timeout never fired");
    if (ta_woke == 1)
    {
        ITEST_CHECK_MSG(((ta_err >> 1) & 7) == L4_ipc_error_timeout,
                        "actor wrong error code");
        ITEST_CHECK_MSG(ta_woke_at - t0 + 1 >= TICKS_100,
                        "actor woke before deadline");
        ITEST_CHECK_MSG(ta_woke_at - t0 <= TICKS_300 - 50,
                        "actor woke too late");
    }
    ITEST_CHECK_MSG(itest_thread_delete(1), "actor delete failed");

    /* --- phase (b): child pauses via thread_switch and must wake --- */
    pa_go = 0;
    pa_woke = 0;
    pa_woke_at = 0;
    const L4_thread_id pa1 = itest_thread_spawn(1, pause_actor_fn, NULL);
    ITEST_CHECK_MSG(pa1 != L4_NILTHREAD, "pause actor spawn failed");
    if (pa1 != L4_NILTHREAD)
    {
        const unsigned long pb0 = itest_clock();
        pa_go = 1;
        unsigned long waited = 0;
        while (!pa_woke && waited < POLL_BOUND)
            waited = itest_clock() - pb0;
        ITEST_CHECK_MSG(pa_woke == 1, "paused child never woke");
        if (pa_woke)
            ITEST_CHECK_MSG(pa_woke_at - pb0 <= POLL_BOUND,
                            "child wake too late");
        ITEST_CHECK_MSG(itest_thread_delete(1), "pause actor delete failed");
    }

    /* --- phase (c): child paused while main has a pending timeout --- */
    pa_go = 0;
    pa_woke = 0;
    pa_woke_at = 0;
    const L4_thread_id pa2 = itest_thread_spawn(1, pause_actor_fn, NULL);
    ITEST_CHECK_MSG(pa2 != L4_NILTHREAD, "pause actor spawn failed");
    if (pa2 != L4_NILTHREAD)
    {
        /* Arm main's timeout wait first, then release the actor: the
         * actor's UNPAUSE event (now+1) and main's 200-tick timeout event
         * are pending in the kalarm list at the same time. */
        const unsigned long pc0 = arm_wait(TICKS_200);
        pa_go = 1;
        L4_thread_id from;
        const L4_msg_tag_t tag = L4_ipc(
            L4_NILTHREAD, rescuer, L4_timeouts(L4_never, TIMEOUT_200T), &from);
        const struct wait_result rc = end_wait(tag, pc0);
        check_timeout_wake(&rc, TICKS_200);
        ITEST_CHECK_MSG(pa_woke == 1, "combo child never woke");
        if (pa_woke)
        {
            ITEST_CHECK_MSG(pa_woke_at - pc0 <= TICKS_200 - 50,
                            "combo child woke too late");
            ITEST_CHECK_MSG(pa_woke_at <= pc0 + rc.delta,
                            "combo child woke after main");
        }
        ITEST_CHECK_MSG(itest_thread_delete(1), "pause actor delete failed");
    }

    finish_rescuer();
}

/* Shared driver for the early-wakeup/reblock cases. Each cycle:
 *  wait A: main recv-blocks from any local thread with a 200-tick
 *          timeout; the actor sends LABEL_EARLY after ~EARLY_DELTA ticks
 *          (busy-wait variant) or after pausing via L4_thread_switch
 *          (pause variant) -- main must wake EARLY with the message.
 *  wait B: main immediately recv-blocks again with a new 100-tick timeout
 *          from a partner that never sends (the rescuer) -- this must
 *          time out correctly. On the old kernel the kevent from wait A
 *          is still linked (never unregistered at the early wake), so
 *          re-registering it in wait B corrupts the kalarm list and the
 *          timeout never fires.
 * Targets bug 2 (and bug 1 for the pause variant's UNPAUSE events). */
static void run_early_wakeup_reblock(unsigned cycles, int pause_variant)
{
    reset_ctl();
    const L4_thread_id rescuer =
        itest_thread_spawn(2, rescuer_fn, (void *)L4_my_global_id());
    ITEST_CHECK_MSG(rescuer != L4_NILTHREAD, "rescuer spawn failed");
    if (rescuer == L4_NILTHREAD)
        return;

    es_go = 0;
    es_done = 0;
    es_cycles = cycles;
    const L4_thread_id actor = itest_thread_spawn(
        1, pause_variant ? early_sender_pause_fn : early_sender_busy_fn,
        (void *)L4_my_global_id());
    ITEST_CHECK_MSG(actor != L4_NILTHREAD, "actor spawn failed");
    if (actor == L4_NILTHREAD)
    {
        finish_rescuer();
        return;
    }

    int aborted = 0;
    for (unsigned c = 1; c <= cycles && !aborted; ++c)
    {
        /* --- wait A: early wake via the actor's message --- */
        es_send_time = (unsigned)(itest_clock() + EARLY_DELTA);
        es_go = c;
        const struct wait_result ra =
            main_wait(L4_ANYLOCALTHREAD, TIMEOUT_200T, TICKS_200);
        if (ra.rescued)
        {
            ITEST_CHECK_MSG(0, "early wait backstopped");
            aborted = 1;
            break;
        }
        ITEST_CHECK_MSG(!L4_ipc_failed(ra.tag), "early wait woke with error");
        ITEST_CHECK_MSG(ra.tag.label == LABEL_EARLY, "early wait wrong label");
        unsigned v = 0;
        L4_store_mr(1, &v);
        ITEST_CHECK_MSG(v == c, "early wait wrong payload");
        ITEST_CHECK_MSG(ra.delta < TICKS_200, "early wait was not early");
        if (L4_ipc_failed(ra.tag) || ra.tag.label != LABEL_EARLY)
        {
            aborted = 1;
            break;
        }

        /* --- wait B: immediate reblock must time out correctly --- */
        const struct wait_result rb =
            main_wait(rescuer, TIMEOUT_100T, TICKS_100);
        if (rb.rescued)
        {
            ITEST_CHECK_MSG(0, "reblock backstopped: stale kevent");
            aborted = 1;
            break;
        }
        check_timeout_wake(&rb, TICKS_100);
        if (!L4_ipc_failed(rb.tag))
        {
            ITEST_CHECK_MSG(0, "reblock woke without timeout");
            aborted = 1;
            break;
        }
    }

    ITEST_CHECK_MSG(itest_thread_delete(1), "actor delete failed");
    finish_rescuer();
}

static void case_timeout_early_wakeup_reblock(void)
{
    run_early_wakeup_reblock(4, 0);
}

static void case_timeout_early_wakeup_pause(void)
{
    run_early_wakeup_reblock(3, 1);
}

/* After a timed IPC completes early (woken by a message long before its
 * timeout), main pauses itself via L4_thread_switch. On the fixed kernel
 * the kevent was unregistered at the early wake, so pause_thread's
 * kassert(kevent.prev/next == NULL) holds and the UNPAUSE event fires one
 * tick later; on the old kernel the stale timeout event is still linked
 * and the kassert panics (debug builds) or the re-registration corrupts
 * the kalarm list. Afterwards a fresh finite timeout must still work.
 * Targets bug 2. */
static void case_pause_after_early_timeout(void)
{
    reset_ctl();
    const L4_thread_id rescuer =
        itest_thread_spawn(2, rescuer_fn, (void *)L4_my_global_id());
    ITEST_CHECK_MSG(rescuer != L4_NILTHREAD, "rescuer spawn failed");
    if (rescuer == L4_NILTHREAD)
        return;

    es_go = 0;
    es_done = 0;
    es_cycles = 1;
    const L4_thread_id actor =
        itest_thread_spawn(1, early_sender_busy_fn, (void *)L4_my_global_id());
    ITEST_CHECK_MSG(actor != L4_NILTHREAD, "actor spawn failed");
    if (actor == L4_NILTHREAD)
    {
        finish_rescuer();
        return;
    }

    /* Timed IPC that completes early: 200-tick timeout, message after
     * ~EARLY_DELTA ticks. */
    es_send_time = (unsigned)(itest_clock() + EARLY_DELTA);
    es_go = 1;
    const struct wait_result ra =
        main_wait(L4_ANYLOCALTHREAD, TIMEOUT_200T, TICKS_200);
    ITEST_CHECK_MSG(!ra.rescued, "early wait backstopped");
    ITEST_CHECK_MSG(!L4_ipc_failed(ra.tag), "early wait woke with error");
    ITEST_CHECK_MSG(ra.tag.label == LABEL_EARLY, "early wait wrong label");
    ITEST_CHECK_MSG(ra.delta < TICKS_200, "early wait was not early");
    if (ra.rescued || L4_ipc_failed(ra.tag) || ra.tag.label != LABEL_EARLY)
    {
        ITEST_CHECK_MSG(itest_thread_delete(1), "actor delete failed");
        finish_rescuer();
        return;
    }

    /* Pause via L4_thread_switch; the UNPAUSE event fires at now+1. */
    const unsigned long y0 = itest_clock();
    L4_yield();
    const unsigned long ydelta = itest_clock() - y0;
    ITEST_CHECK_MSG(ydelta <= 60, "unpause after early IPC too slow");

    /* Main must still be fully functional: a fresh finite timeout to a
     * partner that never sends must time out correctly. */
    const struct wait_result rb = main_wait(rescuer, TIMEOUT_50T, TICKS_50);
    check_timeout_wake(&rb, TICKS_50);

    ITEST_CHECK_MSG(itest_thread_delete(1), "actor delete failed");
    finish_rescuer();
}

/* ------------------------------------------------------------------------- */
/* local_id_ipc: substituted anylocal test (see the header comment)          */
/* ------------------------------------------------------------------------- */

static volatile L4_thread_id peer_main_id;
static volatile unsigned peer_err[3];
static volatile unsigned peer_served[3];

/* Anylocal peer: reports its genuine local id (its UTCB address) to main,
 * then serves one request received via L4_ANYLOCALTHREAD and replies to
 * the sender's local id (the `from` value the kernel handed over -- in
 * the same address space this is main's UTCB address, a genuine local id
 * that satisfies L4_is_local_id), then parks. */
static void anylocal_peer_fn(void *arg)
{
    const unsigned slot = (unsigned)arg;
    L4_thread_id from;
    L4_thread_id reply_to;
    unsigned v = 0;
    L4_msg_tag_t tag;

    L4_set_msg_tag(
        (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = LABEL_LOCALID});
    L4_load_mr(1, (unsigned)L4_my_local_id());
    L4_ipc(peer_main_id, L4_NILTHREAD, L4_timeouts(L4_never, L4_never), &from);

    tag = L4_ipc(L4_NILTHREAD, L4_ANYLOCALTHREAD,
                 L4_timeouts(L4_never, TIMEOUT_300T), &from);
    if (!L4_ipc_failed(tag) && tag.label == LABEL_REQ && tag.u >= 1)
    {
        L4_store_mr(1, &v);
        if (v == 41)
        {
            peer_served[slot] = 1;
            reply_to = from;
            L4_set_msg_tag(
                (L4_msg_tag_t){.u = 2, .t = 0, .flags = 0, .label = LABEL_REP});
            L4_load_mr(1, v + 1);
            L4_load_mr(2, slot);
            L4_ipc(reply_to, L4_NILTHREAD, L4_timeouts(L4_never, L4_never),
                   &from);
        }
        else
        {
            peer_err[slot] = 3;
        }
    }
    else
    {
        peer_err[slot] = L4_ipc_failed(tag) ? 1u : 2u;
    }

    for (;;)
        L4_ipc(L4_NILTHREAD, L4_my_global_id(), L4_timeouts(L4_never, L4_never),
               &from);
}

/* Substitute for the assigned local-id test (see the header comment for
 * the research finding): with main + 2 children (3 siblings in one
 * address space), exchange request/reply IPC via L4_ANYLOCALTHREAD
 * (find_ipc_partner_anylocal) with each child, where the children reply
 * to the genuine local id the kernel handed them (find_ipc_partner_local
 * happy path). Phase 0 documents at runtime why children cannot be
 * addressed by their genuine local ids. This case does NOT cover the
 * find_ipc_partner_local double-advance fix. */
static void case_local_id_ipc(void)
{
    peer_err[1] = 0;
    peer_err[2] = 0;
    peer_served[1] = 0;
    peer_served[2] = 0;
    peer_main_id = L4_my_global_id();

    const L4_thread_id child_a =
        itest_thread_spawn(1, anylocal_peer_fn, (void *)1);
    ITEST_CHECK_MSG(child_a != L4_NILTHREAD, "child A spawn failed");
    const L4_thread_id child_b =
        itest_thread_spawn(2, anylocal_peer_fn, (void *)2);
    ITEST_CHECK_MSG(child_b != L4_NILTHREAD, "child B spawn failed");
    if (child_a == L4_NILTHREAD || child_b == L4_NILTHREAD)
    {
        if (child_a != L4_NILTHREAD)
            ITEST_CHECK_MSG(itest_thread_delete(1), "child A delete failed");
        if (child_b != L4_NILTHREAD)
            ITEST_CHECK_MSG(itest_thread_delete(2), "child B delete failed");
        return;
    }

    /* Phase 0: collect each child's genuine local id and document the
     * finding -- it is the child's UTCB address (L4_global_id_of resolves
     * it in the shared address space) but fails L4_is_local_id(), so it
     * cannot be used as an IPC specifier (nonexistent_partner). */
    for (unsigned slot = 1; slot <= 2; ++slot)
    {
        const L4_thread_id child = slot == 1 ? child_a : child_b;
        L4_thread_id from;
        const L4_msg_tag_t tag = L4_ipc(
            L4_NILTHREAD, child, L4_timeouts(L4_never, TIMEOUT_100T), &from);
        ITEST_CHECK_MSG(!L4_ipc_failed(tag), "localid report failed");
        ITEST_CHECK_MSG(tag.label == LABEL_LOCALID, "localid wrong label");
        if (L4_ipc_failed(tag) || tag.label != LABEL_LOCALID)
            continue;
        unsigned lid = 0;
        L4_store_mr(1, &lid);
        ITEST_CHECK_MSG(L4_global_id_of(lid) == child,
                        "reported id not sender UTCB");
        ITEST_CHECK_MSG(!L4_is_local_id(lid),
                        "child local id passes L4_is_local_id");
        L4_thread_id from2;
        const L4_msg_tag_t t2 = L4_ipc(
            L4_NILTHREAD, lid, L4_timeouts(L4_never, TIMEOUT_50T), &from2);
        ITEST_CHECK_MSG(L4_ipc_failed(t2),
                        "child local id accepted as specifier");
        const unsigned err = L4_error_code();
        ITEST_CHECK_MSG(((err >> 1) & 7) == L4_ipc_error_nonexistent_partner,
                        "wrong error for child local id");
    }

    /* Rounds 1+2: request/reply with each child via L4_ANYLOCALTHREAD.
     * Whichever child is first viable in the sibling list serves a round;
     * a child that already served parks (recv-blocked on itself, not
     * viable), so the second round must reach the other child. */
    unsigned served_mask = 0;
    for (unsigned round = 0; round < 2; ++round)
    {
        L4_set_msg_tag(
            (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = LABEL_REQ});
        L4_load_mr(1, 41);
        L4_thread_id from;
        const L4_msg_tag_t tag =
            L4_ipc(L4_ANYLOCALTHREAD, L4_ANYLOCALTHREAD,
                   L4_timeouts(TIMEOUT_100T, TIMEOUT_100T), &from);
        ITEST_CHECK_MSG(!L4_ipc_failed(tag), "anylocal round failed");
        ITEST_CHECK_MSG(tag.label == LABEL_REP, "anylocal wrong reply label");
        if (L4_ipc_failed(tag) || tag.label != LABEL_REP)
            break;
        unsigned v = 0;
        unsigned who = 0;
        L4_store_mr(1, &v);
        L4_store_mr(2, &who);
        ITEST_CHECK_MSG(v == 42, "anylocal wrong payload");
        ITEST_CHECK_MSG(who == 1 || who == 2, "anylocal bad slot");
        if (who != 1 && who != 2)
            break;
        ITEST_CHECK_MSG((served_mask & (1u << who)) == 0,
                        "anylocal same child twice");
        served_mask |= 1u << who;
        /* `from` is the replying child's local id (its UTCB address). */
        ITEST_CHECK_MSG(L4_global_id_of(from) == (who == 1 ? child_a : child_b),
                        "anylocal wrong sender");
    }
    ITEST_CHECK_MSG(served_mask == 0x6, "anylocal missed a child");
    ITEST_CHECK_MSG(peer_err[1] == 0 && peer_err[2] == 0,
                    "peer reported error");
    ITEST_CHECK_MSG(peer_served[1] == 1 && peer_served[2] == 1,
                    "peer not served");

    ITEST_CHECK_MSG(itest_thread_delete(1), "child A delete failed");
    ITEST_CHECK_MSG(itest_thread_delete(2), "child B delete failed");
}

/* ------------------------------------------------------------------------- */
/* Zero-timeout polls (bug 4: a zero timeout wedged the caller forever)       */
/* ------------------------------------------------------------------------- */

/* Polls L4_schedule (bounded by POLL_BOUND ticks) until the child shows
 * the wanted tstate. Returns true when the state was seen. */
static bool child_tstate_is(L4_thread_id child, unsigned want)
{
    const unsigned long t0 = itest_clock();
    unsigned long waited = 0;
    while (waited < POLL_BOUND)
    {
        unsigned old_ctrl;
        const unsigned st = L4_schedule(child, (unsigned)-1, (unsigned)-1,
                                        (unsigned)-1, (unsigned)-1, &old_ctrl);
        if (st == want)
            return true;
        if (st == L4_tstate_error)
            return false;
        waited = itest_clock() - t0;
    }
    return false;
}

/* Zero-timeout actor control (zero_*_timeout_poll cases). */
static volatile L4_thread_id zt_main_id;
static volatile unsigned zt_go;
static volatile unsigned zt_done;
static volatile unsigned zt_tag_raw;
static volatile unsigned zt_err;
static volatile unsigned long zt_delta;

/* Zero-timeout poll actor: on zt_go, issues an IPC whose active phase
 * uses L4_zero_time against main, which is busy-polling and therefore
 * verifiably not ready, records the result, then parks. A correct
 * kernel returns immediately with the error indicator and a timeout
 * error in the active phase; the old kernel mistook the zero timeout
 * for L4_never and blocked the actor forever (it never records, main's
 * bounded poll expires and the case fails). arg: 0 = active send phase
 * to main, 1 = active receive phase from main. */
static void zero_timeout_actor_fn(void *arg)
{
    const unsigned phase = (unsigned)arg;
    L4_thread_id from;
    const unsigned long start = itest_clock();
    while (!zt_go && itest_clock() - start < GO_BOUND)
        ;
    if (zt_go)
    {
        const unsigned long t0 = itest_clock();
        const L4_msg_tag_t tag =
            phase == 0 ? L4_ipc(zt_main_id, L4_NILTHREAD,
                                L4_timeouts(L4_zero_time, L4_zero_time), &from)
                       : L4_ipc(L4_NILTHREAD, zt_main_id,
                                L4_timeouts(L4_zero_time, L4_zero_time), &from);
        zt_delta = itest_clock() - t0;
        zt_tag_raw = tag.raw;
        zt_err = L4_error_code();
        zt_done = 1;
    }
    for (;;)
        L4_ipc(L4_NILTHREAD, L4_my_global_id(), L4_timeouts(L4_never, L4_never),
               &from);
}

/* Shared driver for the zero-timeout poll-failure cases. */
static void run_zero_timeout_poll(unsigned phase)
{
    zt_main_id = L4_my_global_id();
    zt_go = 0;
    zt_done = 0;
    zt_tag_raw = 0;
    zt_err = 0;
    zt_delta = 0;
    const L4_thread_id actor =
        itest_thread_spawn(1, zero_timeout_actor_fn, (void *)phase);
    ITEST_CHECK_MSG(actor != L4_NILTHREAD, "zero-timeout actor spawn failed");
    if (actor == L4_NILTHREAD)
        return;

    /* Release the actor; main keeps busy-polling (never blocked), so
     * the actor's partner is verifiably not ready. */
    const unsigned long t0 = itest_clock();
    zt_go = 1;
    unsigned long waited = 0;
    while (!zt_done && waited < POLL_BOUND)
        waited = itest_clock() - t0;
    ITEST_CHECK_MSG(zt_done == 1, "zero timeout blocked the caller");
    if (zt_done == 1)
    {
        const L4_msg_tag_t tag = {.raw = zt_tag_raw};
        ITEST_CHECK_MSG(L4_ipc_failed(tag),
                        "zero-timeout poll returned without error flag");
        ITEST_CHECK_MSG(((zt_err >> 1) & 7) == L4_ipc_error_timeout,
                        "zero-timeout poll wrong error code");
        ITEST_CHECK_MSG((zt_err & 1) == phase,
                        "zero-timeout poll reported wrong phase");
        ITEST_CHECK_MSG(zt_delta <= TICKS_50,
                        "zero-timeout poll did not return immediately");
    }
    ITEST_CHECK_MSG(itest_thread_delete(1), "zero-timeout actor delete failed");
}

static void case_zero_send_timeout_poll(void) { run_zero_timeout_poll(0); }

static void case_zero_recv_timeout_poll(void) { run_zero_timeout_poll(1); }

/* Poll-success actor: recv-blocks from main until main's zero-timeout
 * send arrives, records the tag, then parks. */
static volatile unsigned zs_done;
static volatile unsigned zs_tag_raw;

static void zero_success_actor_fn(void *arg)
{
    (void)arg;
    L4_thread_id from;
    const L4_msg_tag_t tag = L4_ipc(L4_NILTHREAD, zt_main_id,
                                    L4_timeouts(L4_never, L4_never), &from);
    zs_tag_raw = tag.raw;
    zs_done = 1;
    for (;;)
        L4_ipc(L4_NILTHREAD, L4_my_global_id(), L4_timeouts(L4_never, L4_never),
               &from);
}

/* A zero timeout must still succeed when the phase CAN complete
 * immediately: the actor is verifiably recv-blocked from main, so
 * main's zero-timeout send must deliver right away. Guards against a
 * "fix" that rejects zero timeouts outright instead of polling.
 * Targets bug 4. */
static void case_zero_timeout_poll_success(void)
{
    zt_main_id = L4_my_global_id();
    zs_done = 0;
    zs_tag_raw = 0;
    const L4_thread_id actor =
        itest_thread_spawn(1, zero_success_actor_fn, NULL);
    ITEST_CHECK_MSG(actor != L4_NILTHREAD, "zero-success actor spawn failed");
    if (actor == L4_NILTHREAD)
        return;

    ITEST_CHECK_MSG(child_tstate_is(actor, L4_tstate_pending_recv),
                    "zero-success actor never recv-blocked");

    L4_set_msg_tag(
        (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = LABEL_REQ});
    L4_load_mr(1, 77);
    L4_thread_id from;
    const unsigned long t0 = itest_clock();
    const L4_msg_tag_t tag = L4_ipc(
        actor, L4_NILTHREAD, L4_timeouts(L4_zero_time, L4_zero_time), &from);
    const unsigned long delta = itest_clock() - t0;
    ITEST_CHECK_MSG(!L4_ipc_failed(tag),
                    "zero-timeout send failed although partner was ready");
    ITEST_CHECK_MSG(delta <= TICKS_50, "zero-timeout send not immediate");

    const unsigned long p0 = itest_clock();
    unsigned long waited = 0;
    while (!zs_done && waited < POLL_BOUND)
        waited = itest_clock() - p0;
    ITEST_CHECK_MSG(zs_done == 1, "zero-success actor never woke");
    if (zs_done == 1)
    {
        const L4_msg_tag_t atag = {.raw = zs_tag_raw};
        ITEST_CHECK_MSG(!L4_ipc_failed(atag) && atag.label == LABEL_REQ,
                        "zero-success actor received wrong message");
    }
    ITEST_CHECK_MSG(itest_thread_delete(1), "zero-success actor delete failed");
}

/* ------------------------------------------------------------------------- */
/* timepoint_timeout_error (user-reachable kernel reset via timepoint        */
/* timeout encodings)                                                        */
/* ------------------------------------------------------------------------- */

/* Absolute-timeout (timepoint) encoding: point=1, m=100. The kernel
 * does not support timepoints; before the fix set_thread_timeout()
 * panicked on any timepoint encoding -- and the encoding arrives
 * straight from a userspace register, so ANY program could reset the
 * machine by passing one. The fixed kernel fails the phase cleanly
 * with a timeout error in the respective phase (the L4_ipc_error_t
 * err field is 3 bits and all eight codes are assigned, so no
 * dedicated code exists; see set_thread_timeout() in
 * kern/syscall/ipc.c). Expected fail-before mode on the old kernel:
 * kernel panic -> processor reset -> the distribution restarts or
 * wedges (runner timeout/fault), not a clean wrong result. */
#define TIMEPOINT_T ((L4_time_t){.m = 100, .e = 0, .point = 1})

static volatile unsigned tp_go;
static volatile unsigned tp_done;

/* Busy-polling partner: never blocks, so it is verifiably not ready
 * as an IPC partner (neither recv- nor send-blocked). Releases on
 * tp_go, records tp_done, then parks recv-blocked on itself. */
static void timepoint_partner_fn(void *arg)
{
    (void)arg;
    L4_thread_id from;
    const unsigned long start = itest_clock();
    while (!tp_go && itest_clock() - start < GO_BOUND)
        ;
    tp_done = 1;
    for (;;)
        L4_ipc(L4_NILTHREAD, L4_my_global_id(), L4_timeouts(L4_never, L4_never),
               &from);
}

static void timepoint_probe_fn(void *arg)
{
    (void)arg;
    itest_thread_exit(0);
}

static void case_timepoint_timeout_error(void)
{
    tp_go = 0;
    tp_done = 0;
    const L4_thread_id partner =
        itest_thread_spawn(1, timepoint_partner_fn, NULL);
    ITEST_CHECK_MSG(partner != L4_NILTHREAD, "timepoint partner spawn failed");
    if (partner == L4_NILTHREAD)
        return;

    /* The partner must be verifiably running (not blocked) so both
     * phases below take the not-ready path that consults the timeout. */
    ITEST_CHECK_MSG(child_tstate_is(partner, L4_tstate_running),
                    "timepoint partner not running");

    L4_thread_id from;

    /* Send phase with a timepoint timeout to the existing but
     * not-ready partner: must fail immediately with a send-phase
     * timeout error (p=0) -- not reset the machine. */
    L4_set_msg_tag(
        (L4_msg_tag_t){.u = 0, .t = 0, .flags = 0, .label = LABEL_REQ});
    const unsigned long t0 = itest_clock();
    const L4_msg_tag_t stag = L4_ipc(partner, L4_NILTHREAD,
                                     L4_timeouts(TIMEPOINT_T, L4_never), &from);
    const unsigned long sdelta = itest_clock() - t0;
    ITEST_CHECK_MSG(L4_ipc_failed(stag), "timepoint send did not fail cleanly");
    ITEST_CHECK_MSG(((L4_error_code() >> 1) & 7) == L4_ipc_error_timeout &&
                        (L4_error_code() & 1) == 0,
                    "timepoint send reported wrong error code/phase");
    ITEST_CHECK_MSG(sdelta <= TICKS_50, "timepoint send not immediate");

    /* Receive phase with a timepoint timeout from the same not-ready
     * partner: receive-phase timeout error (p=1). */
    const unsigned long t1 = itest_clock();
    const L4_msg_tag_t rtag = L4_ipc(L4_NILTHREAD, partner,
                                     L4_timeouts(L4_never, TIMEPOINT_T), &from);
    const unsigned long rdelta = itest_clock() - t1;
    ITEST_CHECK_MSG(L4_ipc_failed(rtag), "timepoint recv did not fail cleanly");
    ITEST_CHECK_MSG(((L4_error_code() >> 1) & 7) == L4_ipc_error_timeout &&
                        (L4_error_code() & 1) == 1,
                    "timepoint recv reported wrong error code/phase");
    ITEST_CHECK_MSG(rdelta <= TICKS_50, "timepoint recv not immediate");

    /* The machine must have survived both timepoint IPCs: the clock
     * advances, the partner releases and deletes cleanly, and a full
     * spawn/join/delete cycle (thread management + IPC roundtrip)
     * still works. */
    const unsigned long t2 = itest_clock();
    unsigned long waited = 0;
    while (itest_clock() == t2 && waited < POLL_BOUND)
        waited = itest_clock() - t2;
    ITEST_CHECK_MSG(itest_clock() > t2, "timepoint IPCs wedged the machine");

    tp_go = 1;
    waited = 0;
    const unsigned long t3 = itest_clock();
    while (!tp_done && waited < POLL_BOUND)
        waited = itest_clock() - t3;
    ITEST_CHECK_MSG(tp_done == 1, "timepoint partner never released");
    ITEST_CHECK_MSG(itest_thread_delete(1), "timepoint partner delete failed");

    const L4_thread_id probe = itest_thread_spawn(2, timepoint_probe_fn, NULL);
    ITEST_CHECK_MSG(probe != L4_NILTHREAD, "timepoint probe spawn failed");
    if (probe != L4_NILTHREAD)
    {
        ITEST_CHECK_MSG(itest_thread_join(2) == 0,
                        "timepoint probe join failed (IPC broken after "
                        "timepoint IPCs)");
        ITEST_CHECK_MSG(itest_thread_delete(2),
                        "timepoint probe delete failed");
    }
}

/* ------------------------------------------------------------------------- */
/* ipc_resched_stress (thread-mode heap-mutation atomicity against           */
/* SysTick/PendSV preemption)                                                */
/* ------------------------------------------------------------------------- */

/* Rounds of IPC ping-pong with finite timeouts plus periodic thread
 * churn. Every roundtrip drives several kernel-thread (thread-mode)
 * scheduler-heap and kalarm mutations -- block/unblock transitions in
 * do_ipc()/ipc_send()/ipc_recv()/set_thread_timeout() -- while SysTick
 * preempts thread mode EVERY tick and the reschedule kalarm event
 * pends PendSV every 10 ticks. Each preemption samples the mid-RMW
 * interleaving window that the PRIMASK save/restore wraps close (see
 * the concurrency note in kern/include/kern/irq.h): on a kernel
 * without the wraps, a preemption landing inside a half-finished heap
 * op lets the preemptor's own heap ops interleave and corrupts the
 * scheduler heap or kalarm list -- expected fail-before mode: wedge,
 * panic or mis-scheduling (runner timeout/fault or cascading case
 * failures), not a clean wrong result. Reproduction status (honest):
 * NOT reproduced on the unpatched base kernel (588202a95) in the
 * rp2040js emulator -- 4 runs, two workload designs (this ping-pong +
 * churn at 400 and 3000 rounds; a timeout-firing variant where both
 * sides block on 5-tick timeouts so do_ipc_timeout() mutates the heap
 * from ISR context, at 300 and 2000 rounds). The emulator is
 * deterministic, so each run is one sample; the mid-RMW window is
 * small relative to the tick period and a hit only corrupts for
 * specific interleavings. The fix is therefore verified by
 * construction (the call-site audit and wraps, see
 * kern/include/kern/irq.h) plus absence of regressions, not by an
 * observed fail-before; reproducing the race likely needs real
 * hardware or a fault-injection harness. */
#define RESCHED_STRESS_ROUNDS 400
#define RESCHED_STRESS_CHURN_EVERY 25

#define LABEL_RSPING 0x9B1u
#define LABEL_RSPONG 0x9B2u

static void resched_echo_child_fn(void *arg)
{
    const L4_thread_id parent = (L4_thread_id)arg;
    L4_thread_id from;
    for (int i = 0; i < RESCHED_STRESS_ROUNDS; ++i)
    {
        const L4_msg_tag_t tag = L4_ipc(
            L4_NILTHREAD, parent, L4_timeouts(L4_never, TIMEOUT_100T), &from);
        if (L4_ipc_failed(tag) || tag.label != LABEL_RSPING)
            itest_thread_exit(1);
        L4_set_msg_tag(
            (L4_msg_tag_t){.u = 0, .t = 0, .flags = 0, .label = LABEL_RSPONG});
        const L4_msg_tag_t stag = L4_ipc(
            parent, L4_NILTHREAD, L4_timeouts(TIMEOUT_100T, L4_never), &from);
        if (L4_ipc_failed(stag))
            itest_thread_exit(2);
    }
    itest_thread_exit(0);
}

static void resched_churn_child_fn(void *arg)
{
    (void)arg;
    itest_thread_exit(0);
}

static void case_ipc_resched_stress(void)
{
    const L4_thread_id echo =
        itest_thread_spawn(1, resched_echo_child_fn, (void *)L4_my_global_id());
    ITEST_CHECK_MSG(echo != L4_NILTHREAD,
                    "ipc_resched_stress: echo spawn failed");
    if (echo == L4_NILTHREAD)
        return;

    int ipc_failures = 0;
    int churn_failures = 0;
    for (int round = 0; round < RESCHED_STRESS_ROUNDS; ++round)
    {
        /* Ping-pong roundtrip with finite timeouts: each block
         * registers a kalarm timeout event and each wake removes it,
         * on top of the scheduler-heap insert/delete per transition.
         */
        L4_set_msg_tag(
            (L4_msg_tag_t){.u = 0, .t = 0, .flags = 0, .label = LABEL_RSPING});
        L4_thread_id from;
        const L4_msg_tag_t tag =
            L4_ipc(echo, echo, L4_timeouts(TIMEOUT_100T, TIMEOUT_100T), &from);
        if (L4_ipc_failed(tag) || tag.label != LABEL_RSPONG)
            ++ipc_failures;

        /* Thread churn: spawn, join, delete a slot-2 thread (thread-list
         * and sibling-list mutations on top of the IPC load). */
        if (round % RESCHED_STRESS_CHURN_EVERY == 0)
        {
            const L4_thread_id churn =
                itest_thread_spawn(2, resched_churn_child_fn, NULL);
            if (churn == L4_NILTHREAD || itest_thread_join(2) != 0 ||
                !itest_thread_delete(2))
                ++churn_failures;
        }
    }

    const int echo_code = itest_thread_join(1);
    ITEST_CHECK_MSG(echo_code == 0, "ipc_resched_stress: echo child failed");
    ITEST_CHECK_MSG(itest_thread_delete(1),
                    "ipc_resched_stress: echo delete failed");
    ITEST_CHECK_MSG(ipc_failures == 0,
                    "ipc_resched_stress: IPC failures under reschedule load");
    ITEST_CHECK_MSG(churn_failures == 0,
                    "ipc_resched_stress: churn failures under reschedule load");

    /* Post-stress sanity: thread management, IPC and the clock must
     * all still work (the suites running after this one are the
     * broader check -- heap corruption would wedge or mis-schedule
     * them). */
    const L4_thread_id probe =
        itest_thread_spawn(2, resched_churn_child_fn, NULL);
    ITEST_CHECK_MSG(probe != L4_NILTHREAD,
                    "ipc_resched_stress: post-stress spawn failed");
    if (probe != L4_NILTHREAD)
    {
        ITEST_CHECK_MSG(itest_thread_join(2) == 0,
                        "ipc_resched_stress: post-stress join failed");
        ITEST_CHECK_MSG(itest_thread_delete(2),
                        "ipc_resched_stress: post-stress delete failed");
    }
    const unsigned long t0 = itest_clock();
    L4_yield();
    ITEST_CHECK_MSG(itest_clock() > t0,
                    "ipc_resched_stress: clock stuck after stress");
}

/* ------------------------------------------------------------------------- */
/* anylocal_send_cycle (bug 5: chained send completion recursed without      */
/* bound and overflowed the kernel stack)                                    */
/* ------------------------------------------------------------------------- */

#define LABEL_CYCLE 0xC1C7u

/* Shared with the cycle children (slots 1 and 2). */
static volatile unsigned cyc_done[3];
static volatile unsigned cyc_tag_raw[3];
static volatile unsigned cyc_payload[3];
static volatile unsigned cyc_sender[3];

/* Cycle child: sends a LABEL_CYCLE message (mr[1] = own slot) to
 * L4_ANYLOCALTHREAD and receives from L4_ANYLOCALTHREAD, both with
 * L4_never timeouts. With no ready partner the send phase blocks
 * (ipc_from = ANYLOCALTHREAD). When main later recv-blocks from
 * ANYLOCALTHREAD, the kernel completes one child's send phase and must
 * run that child's receive phase -- which completes the OTHER child's
 * send phase, chaining a second receive phase. The old kernel ran each
 * completed receive phase by recursing into do_ipc() while the
 * completed sender stayed TS_SEND_BLOCKED, so the partner walk
 * re-found a blocked thread (possibly the sender itself) forever and
 * the 512-byte kernel stack overflowed -- silent BSS corruption, the
 * RP2040 has no MPU. The fixed kernel completes the chain iteratively:
 * main receives one child's message, that child receives the other's,
 * and the second child parks recv-blocked. Records the result, then
 * parks. arg: slot index (1 or 2). */
static void cycle_child_fn(void *arg)
{
    const unsigned slot = (unsigned)arg;
    L4_thread_id from;
    L4_set_msg_tag(
        (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = LABEL_CYCLE});
    L4_load_mr(1, slot);
    const L4_msg_tag_t tag = L4_ipc(L4_ANYLOCALTHREAD, L4_ANYLOCALTHREAD,
                                    L4_timeouts(L4_never, L4_never), &from);
    unsigned v = 0;
    L4_store_mr(1, &v);
    cyc_tag_raw[slot] = tag.raw;
    cyc_payload[slot] = v;
    cyc_sender[slot] = (unsigned)from;
    cyc_done[slot] = 1;
    for (;;)
        L4_ipc(L4_NILTHREAD, L4_my_global_id(), L4_timeouts(L4_never, L4_never),
               &from);
}

/* Two children send-block to L4_ANYLOCALTHREAD; main then probes with a
 * receive from L4_ANYLOCALTHREAD. The probe completes one child's send
 * phase, whose receive phase in turn completes the other child's send
 * phase -- a chain of two receive phases that the kernel must run
 * without recursion. ANYLOCALTHREAD (not ANYTHREAD) keeps the scenario
 * inside this binary's address space: root and the pl011 driver
 * recv-block from L4_ANYTHREAD in other address spaces and would
 * otherwise intercept the children's sends. Targets bug 5. Expected
 * fail-before mode on the old kernel: the completion chain recursed
 * without bound and overflowed the kernel stack, so the machine wedges
 * or panics (runner timeout/fault) -- not a clean wrong result. */
static void case_anylocal_send_cycle(void)
{
    cyc_done[1] = cyc_done[2] = 0;
    cyc_tag_raw[1] = cyc_tag_raw[2] = 0;
    cyc_payload[1] = cyc_payload[2] = 0;
    cyc_sender[1] = cyc_sender[2] = 0;

    const L4_thread_id child_a =
        itest_thread_spawn(1, cycle_child_fn, (void *)1u);
    ITEST_CHECK_MSG(child_a != L4_NILTHREAD, "cycle child A spawn failed");
    if (child_a == L4_NILTHREAD)
        return;
    const L4_thread_id child_b =
        itest_thread_spawn(2, cycle_child_fn, (void *)2u);
    ITEST_CHECK_MSG(child_b != L4_NILTHREAD, "cycle child B spawn failed");
    if (child_b == L4_NILTHREAD)
    {
        ITEST_CHECK_MSG(itest_thread_delete(1), "cycle child A delete failed");
        return;
    }

    /* Both children must be verifiably send-blocked before main probes:
     * their ANYLOCAL sends found no ready partner. */
    ITEST_CHECK_MSG(child_tstate_is(child_a, L4_tstate_pending_send),
                    "cycle child A never send-blocked");
    ITEST_CHECK_MSG(child_tstate_is(child_b, L4_tstate_pending_send),
                    "cycle child B never send-blocked");

    L4_thread_id from;
    const unsigned long t0 = itest_clock();
    const L4_msg_tag_t tag = L4_ipc(L4_NILTHREAD, L4_ANYLOCALTHREAD,
                                    L4_timeouts(L4_never, TIMEOUT_200T), &from);
    const unsigned long delta = itest_clock() - t0;
    ITEST_CHECK_MSG(!L4_ipc_failed(tag), "cycle probe failed");
    ITEST_CHECK_MSG(delta <= TICKS_50, "cycle probe not immediate");
    if (!L4_ipc_failed(tag))
    {
        ITEST_CHECK_MSG(tag.label == LABEL_CYCLE, "cycle probe wrong label");
        unsigned v = 0;
        L4_store_mr(1, &v);
        ITEST_CHECK_MSG(v == 1 || v == 2, "cycle probe wrong payload");
        if (v == 1 || v == 2)
        {
            const unsigned probed = v;
            const unsigned other = probed == 1 ? 2 : 1;
            const L4_thread_id probed_id = probed == 1 ? child_a : child_b;
            const L4_thread_id other_id = other == 1 ? child_a : child_b;
            /* `from` is the probed child's local id (UTCB address). */
            ITEST_CHECK_MSG(L4_global_id_of(from) == probed_id,
                            "cycle probe wrong sender");
            /* The probed child's receive phase must have completed the
             * other child's send phase during the chain: exactly the
             * probed child returns from its IPC (holding the other
             * child's message); the other child parks recv-blocked. */
            const unsigned long p0 = itest_clock();
            unsigned long waited = 0;
            while (!cyc_done[probed] && waited < POLL_BOUND)
                waited = itest_clock() - p0;
            ITEST_CHECK_MSG(cyc_done[probed] == 1,
                            "cycle probed child never completed");
            ITEST_CHECK_MSG(cyc_done[other] == 0,
                            "cycle other child unexpectedly completed");
            if (cyc_done[probed] == 1)
            {
                const L4_msg_tag_t ctag = {.raw = cyc_tag_raw[probed]};
                ITEST_CHECK_MSG(!L4_ipc_failed(ctag) &&
                                    ctag.label == LABEL_CYCLE,
                                "cycle child returned wrong tag");
                ITEST_CHECK_MSG(cyc_payload[probed] == other,
                                "cycle child received wrong payload");
                ITEST_CHECK_MSG(L4_global_id_of(cyc_sender[probed]) == other_id,
                                "cycle child recorded wrong sender");
            }
            ITEST_CHECK_MSG(child_tstate_is(other_id, L4_tstate_pending_recv),
                            "cycle parked child not recv-blocked");
        }
    }

    ITEST_CHECK_MSG(itest_thread_delete(1), "cycle child A delete failed");
    ITEST_CHECK_MSG(itest_thread_delete(2), "cycle child B delete failed");
}

/* ------------------------------------------------------------------------- */
/* Suite                                                                      */
/* ------------------------------------------------------------------------- */

void itest_suite_main(void)
{
    static const struct itest_case cases[] = {
        {"timeout_wakeup", case_timeout_wakeup},
        {"multi_event_calendar", case_multi_event_calendar},
        {"timeout_early_wakeup_reblock", case_timeout_early_wakeup_reblock},
        {"timeout_early_wakeup_pause", case_timeout_early_wakeup_pause},
        {"pause_after_early_timeout", case_pause_after_early_timeout},
        {"local_id_ipc", case_local_id_ipc},
        {"zero_send_timeout_poll", case_zero_send_timeout_poll},
        {"zero_recv_timeout_poll", case_zero_recv_timeout_poll},
        {"zero_timeout_poll_success", case_zero_timeout_poll_success},
        /* ipc_resched_stress runs before timepoint_timeout_error so
         * that a fail-before run on an unpatched kernel (where the
         * timepoint case panics and wedges the machine) still
         * observes the stress case's result first. */
        {"ipc_resched_stress", case_ipc_resched_stress},
        {"timepoint_timeout_error", case_timepoint_timeout_error},
        {"anylocal_send_cycle", case_anylocal_send_cycle},
    };
    itest_run("itest_kipc", cases, sizeof(cases) / sizeof(cases[0]));
}
