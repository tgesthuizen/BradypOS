/*
 * itest_irq.c — integration tests for userspace interrupt handling
 * (kern/irq.c, kern/syscall/ipc.c IRQ hooks, include/l4/irq.h) and for
 * the interrupt-driven, idling pl011 driver (usr/pl011/pl011.c).
 *
 * Test model and hardware rules:
 * - Test binaries never touch hardware directly. The only IRQ source
 *   used here is UART0 RX, fed by the HOST RUNNER
 *   (tests/emulator/run-integration-tests.ts): a protocol line
 *   "ITEST-FEED <hexbyte>" printed through the term service makes the
 *   runner call mcu.uart[0].feedByte(), simulating an external serial
 *   source. The rp2040js UART model then raises IRQ 20 (UART0) if the
 *   pl011 driver has unmasked RX interrupts (UARTIMSC) and the kernel
 *   has enabled the line (L4_irq_attach in pl011).
 * - Attach/detach and wait-semantics cases use IRQs 30/31, which no
 *   peripheral drives (RP2040 implements IRQs 0..25), so enabling those
 *   NVIC lines is inert on both the emulator and real hardware.
 *
 * What is verified where:
 * - attach_detach, irq_wait_semantics: pure kernel API semantics, no
 *   IRQ source needed; run on emulator and real hardware alike.
 * - deliver_to_handler, no_delivery_to_wrong_thread: need the runner
 *   feed (emulator) or a real serial source on UART0 RX (hardware).
 *   On hardware without a feed they fail cleanly (bounded timeouts),
 *   they never hang.
 * - unregistered_pend: needs the runner's ITEST-PEND trigger
 *   (emulator only; on hardware it would need a real peripheral
 *   raising a line whose registration is simultaneously absent -- the
 *   case fails cleanly with bounded timeouts without the trigger).
 *
 * IRQ message format (include/l4/irq.h): tag {u=1, t=0,
 * label=L4_IRQ_MSG_LABEL}, MR1 = IRQ number, sender (UTCB sender field
 * and the L4_ipc `from` out parameter) = L4_irq_thread_id(irq).
 *
 * Error codes (kern/syscall/ipc.c, include/l4/ipc.h): L4_error_code()
 * returns the raw L4_ipc_error_t word {p:1, err:3, offset:28}:
 *   recv-phase timeout:           p=1, err=1 (L4_ipc_error_timeout)
 *                                   => raw 0x3
 *   recv-phase nonexistent partner: p=1, err=2 => raw 0x5
 *
 * Finite timeout encoding (include/l4/time.h, cf. itest_kipc.c):
 * 50 ticks:  m=500, e=0 (raw 500); 100 ticks: m=1000, e=0 (raw 1000).
 * One systick tick = 10 ms.
 */

#include "itest.h"

#include <l4/ipc.h>
#include <l4/irq.h>
#include <l4/schedule.h>
#include <stddef.h>

#define TIMEOUT_50T ((L4_time_t){.m = 500, .e = 0, .point = 0})
#define TIMEOUT_100T ((L4_time_t){.m = 1000, .e = 0, .point = 0})

#define IPC_ERR_RECV_TIMEOUT 0x3u
#define IPC_ERR_RECV_NONEXISTENT 0x5u

/* IRQs no peripheral drives (RP2040 implements external IRQs 0..25). */
#define UNUSED_IRQ_A 30u
#define UNUSED_IRQ_B 31u

/* Bound for the term-read retry loops, in systick ticks. */
#define READ_DEADLINE_TICKS 300u

/* ------------------------------------------------------------------ */
/* Case: attach/detach semantics                                       */
/* ------------------------------------------------------------------ */

static int attach_child_result;

static void attach_child_fn(void *arg)
{
    (void)arg;
    int result = 0;
    /* The IRQ is registered to the main thread: attaching self must be
     * rejected, and detach/unmask by a non-handler must be denied. */
    if (L4_irq_attach(UNUSED_IRQ_B) != L4_IRQ_ERR_REGISTERED)
        result = 1;
    if (L4_irq_detach(UNUSED_IRQ_B) != L4_IRQ_ERR_DENIED)
        result = 2;
    if (L4_irq_unmask(UNUSED_IRQ_B) != L4_IRQ_ERR_DENIED)
        result = 3;
    itest_thread_exit(result);
}

static void case_attach_detach(void)
{
    /* Out-of-range IRQ and unknown op are invalid. */
    ITEST_CHECK_MSG(L4_irq_attach(L4_IRQ_COUNT) == L4_IRQ_ERR_INVAL,
                    "attach_detach: irq >= 32 not rejected");
    ITEST_CHECK_MSG(L4_irq_control((enum L4_irq_op)99, UNUSED_IRQ_B,
                                   L4_NILTHREAD) == L4_IRQ_ERR_INVAL,
                    "attach_detach: unknown op not rejected");
    /* Attaching a nonexistent handler thread fails. Thread number
     * 0x1000 is far outside the sequentially assigned range. */
    ITEST_CHECK_MSG(L4_irq_control(L4_IRQ_OP_ATTACH, UNUSED_IRQ_B,
                                   L4_global_id(0x1000, 1)) ==
                        L4_IRQ_ERR_NO_THREAD,
                    "attach_detach: nonexistent handler not rejected");
    /* Detach/unmask on an unregistered IRQ report NOT_REGISTERED. */
    ITEST_CHECK_MSG(L4_irq_detach(UNUSED_IRQ_B) == L4_IRQ_ERR_NOT_REGISTERED,
                    "attach_detach: detach of unregistered IRQ");
    ITEST_CHECK_MSG(L4_irq_unmask(UNUSED_IRQ_B) == L4_IRQ_ERR_NOT_REGISTERED,
                    "attach_detach: unmask of unregistered IRQ");

    /* Attach self (L4_NILTHREAD handler = caller), idempotent re-attach. */
    ITEST_CHECK_MSG(L4_irq_attach(UNUSED_IRQ_B) == L4_IRQ_OK,
                    "attach_detach: attach self failed");
    ITEST_CHECK_MSG(L4_irq_attach(UNUSED_IRQ_B) == L4_IRQ_OK,
                    "attach_detach: re-attach self not idempotent");

    /* A second thread sees REGISTERED/DENIED. */
    attach_child_result = -1;
    const L4_thread_id child = itest_thread_spawn(1, attach_child_fn, NULL);
    ITEST_CHECK_MSG(child != L4_NILTHREAD, "attach_detach: spawn failed");
    if (child != L4_NILTHREAD)
    {
        const int code = itest_thread_join(1);
        ITEST_CHECK_MSG(code == 0, "attach_detach: child saw wrong results");
        ITEST_CHECK_MSG(itest_thread_delete(1),
                        "attach_detach: child delete failed");
    }

    /* The registered handler may unmask and detach. */
    ITEST_CHECK_MSG(L4_irq_unmask(UNUSED_IRQ_B) == L4_IRQ_OK,
                    "attach_detach: unmask by handler failed");
    ITEST_CHECK_MSG(L4_irq_detach(UNUSED_IRQ_B) == L4_IRQ_OK,
                    "attach_detach: detach by handler failed");
    ITEST_CHECK_MSG(L4_irq_detach(UNUSED_IRQ_B) == L4_IRQ_ERR_NOT_REGISTERED,
                    "attach_detach: double detach not rejected");
}

/* ------------------------------------------------------------------ */
/* Case: IRQ pseudo-id receive semantics                               */
/* ------------------------------------------------------------------ */

static void case_irq_wait_semantics(void)
{
    L4_thread_id from;

    /* Receiving from the pseudo id of an UNREGISTERED IRQ fails
     * immediately with nonexistent_partner (no blocking). */
    L4_msg_tag_t tag = L4_ipc(L4_NILTHREAD, L4_irq_thread_id(UNUSED_IRQ_A),
                              L4_timeouts(L4_never, L4_never), &from);
    ITEST_CHECK_MSG(
        L4_ipc_failed(tag),
        "irq_wait_semantics: unregistered pseudo-id recv did not fail");
    ITEST_CHECK_MSG(
        L4_error_code() == IPC_ERR_RECV_NONEXISTENT,
        "irq_wait_semantics: wrong error for unregistered pseudo-id");

    /* Registered but nothing pending: the receive blocks and times out
     * with a receive-phase timeout (it must NOT fail with
     * nonexistent_partner). */
    ITEST_CHECK_MSG(L4_irq_attach(UNUSED_IRQ_A) == L4_IRQ_OK,
                    "irq_wait_semantics: attach failed");
    tag = L4_ipc(L4_NILTHREAD, L4_irq_thread_id(UNUSED_IRQ_A),
                 L4_timeouts(L4_never, TIMEOUT_50T), &from);
    ITEST_CHECK_MSG(L4_ipc_failed(tag),
                    "irq_wait_semantics: idle pseudo-id recv did not time out");
    ITEST_CHECK_MSG(L4_error_code() == IPC_ERR_RECV_TIMEOUT,
                    "irq_wait_semantics: wrong error for idle pseudo-id recv");
    ITEST_CHECK_MSG(L4_irq_detach(UNUSED_IRQ_A) == L4_IRQ_OK,
                    "irq_wait_semantics: detach failed");

    /* Control: an ordinary ANYTHREAD receive with nothing pending
     * behaves the same (timeout), so the pseudo-id path did not break
     * normal receives. */
    tag = L4_ipc(L4_NILTHREAD, L4_ANYTHREAD, L4_timeouts(L4_never, TIMEOUT_50T),
                 &from);
    ITEST_CHECK_MSG(L4_ipc_failed(tag) &&
                        L4_error_code() == IPC_ERR_RECV_TIMEOUT,
                    "irq_wait_semantics: ANYTHREAD control recv misbehaved");
}

/* ------------------------------------------------------------------ */
/* Cases: end-to-end IRQ delivery through the idling pl011 driver      */
/* ------------------------------------------------------------------ */

/* Polls the term service for one expected byte, bounded by the system
 * clock. Returns 1 when the byte arrived, 0 on timeout. */
static int wait_for_term_byte(unsigned char expected)
{
    unsigned char buf[8];
    const unsigned long deadline = itest_clock() + READ_DEADLINE_TICKS;
    while ((long)(deadline - itest_clock()) > 0)
    {
        const int n = itest_term_read(buf, sizeof buf);
        if (n > 0)
            return buf[0] == expected ? 1 : -1;
        L4_yield();
    }
    return 0;
}

static void case_deliver_to_handler(void)
{
    /* Printing the magic line makes the host runner feed byte 0x58
     * into UART0 RX (synchronously, while pl011 writes the line's
     * final byte to TX). The feed raises UART0 IRQ 20; the kernel must
     * deliver an IRQ message to pl011 (the registered handler), which
     * drains the RX FIFO into its ring -- the byte then becomes
     * readable through the term service. With the old busy-polling
     * driver this also worked, but only because TERM_READ drained the
     * hardware FIFO on demand; the idling driver fills its ring
     * exclusively from IRQ servicing, so this case proves the whole
     * chain: peripheral IRQ -> kernel ISR -> softirq -> IPC delivery ->
     * idling driver -> client read. */
    itest_print_line("ITEST-FEED 58");
    const int res = wait_for_term_byte(0x58);
    ITEST_CHECK_MSG(res == 1,
                    "deliver_to_handler: fed byte never arrived via term read");
    ITEST_CHECK_MSG(res != -1, "deliver_to_handler: wrong byte from term read");
}

static void case_deliver_while_blocked(void)
{
    /* Delayed feed: the runner feeds byte 0x5A 25000 executed
     * instructions after this line is written. By then pl011 has
     * finished the TERM_WRITE reply and is blocked in its receive
     * (measured: the CPU goes idle ~11K instructions after the magic
     * line), so the IRQ fires while the handler is recv-blocked and
     * the kernel must deliver the IRQ message from the SIRQ_IRQ
     * softirq immediately -- not via the
     * latch-and-deliver-on-next-receive hook that the immediate-feed
     * cases exercise (those fire while pl011 is mid-TX-write).
     *
     * The first read after the yields must already return the byte:
     * if softirq delivery were broken, the IRQ would stay latched
     * while pl011 sleeps, and this thread's first TERM_READ would
     * reach pl011 as an ordinary message (returning 0 bytes) and only
     * then trigger the hook delivery -- so a retry loop would mask
     * the bug. This thread yields (pausing without contacting the
     * term service) until the feed has fired, then reads exactly
     * once. Yield window vs. feed delay: one systick tick is ~10K
     * executed instructions in the emulator (SYST_CALIB = 0x270f), so
     * 8 yields span ~80K instructions around the 25K-instruction
     * feed delay.
     */
    itest_print_line("ITEST-FEED 5A 25000");
    for (int i = 0; i < 8; ++i)
        L4_yield();
    unsigned char buf[8];
    const int n = itest_term_read(buf, sizeof buf);
    ITEST_CHECK_MSG(n == 1, "deliver_while_blocked: first read returned no "
                            "byte (softirq delivery broken?)");
    ITEST_CHECK_MSG(n != 1 || buf[0] == 0x5A,
                    "deliver_while_blocked: wrong byte from term read");
}

static volatile int listener_result;

static void listener_child_fn(void *arg)
{
    (void)arg;
    /* Block receiving from ANY sender. The UART0 IRQ message must NOT
     * be delivered here: only the registered handler (pl011) receives
     * it. Expected outcome: receive timeout, no message at all. */
    L4_thread_id from;
    const L4_msg_tag_t tag = L4_ipc(L4_NILTHREAD, L4_ANYTHREAD,
                                    L4_timeouts(L4_never, TIMEOUT_100T), &from);
    if (L4_ipc_failed(tag))
    {
        listener_result = (L4_error_code() == IPC_ERR_RECV_TIMEOUT) ? 0 : 2;
        itest_thread_exit(listener_result);
    }
    /* Any message at all is wrong. */
    listener_result = 1;
    itest_thread_exit(listener_result);
}

static void case_no_delivery_to_wrong_thread(void)
{
    listener_result = -1;
    const L4_thread_id child = itest_thread_spawn(1, listener_child_fn, NULL);
    ITEST_CHECK_MSG(child != L4_NILTHREAD,
                    "no_delivery_to_wrong_thread: spawn failed");
    if (child == L4_NILTHREAD)
        return;

    /* Let the child run and block in its receive before triggering the
     * feed (one yield pauses this thread for a tick, which is plenty
     * of virtual time for the child to block). */
    L4_yield();

    /* Feed byte 0x59; pl011 must receive the IRQ message and service
     * it, the child must receive nothing. */
    itest_print_line("ITEST-FEED 59");
    const int res = wait_for_term_byte(0x59);
    ITEST_CHECK_MSG(res == 1,
                    "no_delivery_to_wrong_thread: fed byte never arrived");

    const int code = itest_thread_join(1);
    ITEST_CHECK_MSG(
        code == 0,
        "no_delivery_to_wrong_thread: wrong thread received a message");
    ITEST_CHECK_MSG(itest_thread_delete(1),
                    "no_delivery_to_wrong_thread: child delete failed");
}

/* ------------------------------------------------------------------ */
/* Case: unregistered-IRQ ISR path (mask + latch, no halt, deliver to   */
/* a future attacher)                                                   */
/* ------------------------------------------------------------------ */

/* IRQ 12 is reserved on the RP2040: no peripheral drives it and
 * rp2040js models none, so the host runner's ITEST-PEND trigger is
 * the only IRQ source on this line. It is also <= 25, which matters
 * for the emulator's interrupt model (src/cortex-m0-core.ts): on
 * exception entry the pending bit is NOT cleared for IRQs 0..25
 * (level-triggered semantics -- an enabled+pending line re-enters the
 * ISR immediately after the exception return), while IRQs 26..31
 * self-clear. That makes the kernel's mask-in-ISR behavior observable:
 * if external_irq_handler() did not mask the line, the still-pending
 * level would re-enter the ISR forever and wedge the machine (runner
 * timeout / instruction-budget exhaustion). Surviving the pend below
 * is therefore itself the masking proof; the latch and the
 * deliver-to-future-attacher behavior are verified through the IPC
 * message that a later attach receives. */
#define PEND_IRQ 12u

static void case_unregistered_pend(void)
{
    L4_thread_id from;

    /* Arm the line, then detach: detach clears the registration but
     * leaves the NVIC line state alone (include/l4/irq.h), so the line
     * stays ENABLED while unregistered -- exactly the state in which a
     * firing IRQ reaches the kernel's unregistered-IRQ ISR path
     * (mask + latch, no halt). */
    ITEST_CHECK_MSG(L4_irq_attach(PEND_IRQ) == L4_IRQ_OK,
                    "unregistered_pend: attach failed");
    ITEST_CHECK_MSG(L4_irq_detach(PEND_IRQ) == L4_IRQ_OK,
                    "unregistered_pend: detach failed");

    /* The host pends IRQ 12 (emulator only; without the runner
     * trigger nothing fires and the receives below time out cleanly).
     * The kernel ISR must mask the line and latch the IRQ without
     * halting the machine. */
    itest_print_line("ITEST-PEND 12");

    /* The machine must keep running: the clock advances (bounded
     * poll) and the term service still answers -- the protocol lines
     * around this check are themselves term writes. */
    const unsigned long t0 = itest_clock();
    unsigned long waited = 0;
    while (itest_clock() == t0 && waited < READ_DEADLINE_TICKS)
        waited = itest_clock() - t0;
    ITEST_CHECK_MSG(itest_clock() > t0,
                    "unregistered_pend: machine wedged after unregistered IRQ");

    /* The IRQ was latched while unregistered. Re-attaching must not
     * lose it: the next receive from the IRQ pseudo id delivers the
     * latched message (kernel-as-sender). Note the still-pending level
     * re-fires the ISR when attach re-arms the line (the ISR masks it
     * again and re-latches -- the latch was never cleared), which is
     * the intended level-triggered behavior and does not affect the
     * single logical latch verified here. */
    ITEST_CHECK_MSG(L4_irq_attach(PEND_IRQ) == L4_IRQ_OK,
                    "unregistered_pend: re-attach failed");
    const L4_msg_tag_t tag = L4_ipc(L4_NILTHREAD, L4_irq_thread_id(PEND_IRQ),
                                    L4_timeouts(L4_never, TIMEOUT_50T), &from);
    ITEST_CHECK_MSG(!L4_ipc_failed(tag),
                    "unregistered_pend: latched IRQ not delivered to attacher");
    if (!L4_ipc_failed(tag))
    {
        unsigned mr1 = 0;
        L4_store_mr(1, &mr1);
        ITEST_CHECK_MSG(tag.label == L4_IRQ_MSG_LABEL && tag.u == 1 &&
                            tag.t == 0 && mr1 == PEND_IRQ,
                        "unregistered_pend: wrong IRQ message content");
        ITEST_CHECK_MSG(from == L4_irq_thread_id(PEND_IRQ),
                        "unregistered_pend: wrong IRQ message sender");
    }

    /* Exactly once: the delivery cleared the latch and the line is
     * masked again, so a second receive must time out cleanly instead
     * of delivering a duplicate. */
    const L4_msg_tag_t tag2 = L4_ipc(L4_NILTHREAD, L4_irq_thread_id(PEND_IRQ),
                                     L4_timeouts(L4_never, TIMEOUT_50T), &from);
    ITEST_CHECK_MSG(L4_ipc_failed(tag2) &&
                        L4_error_code() == IPC_ERR_RECV_TIMEOUT,
                    "unregistered_pend: duplicate delivery or wrong error");

    ITEST_CHECK_MSG(L4_irq_detach(PEND_IRQ) == L4_IRQ_OK,
                    "unregistered_pend: final detach failed");
}

/* ------------------------------------------------------------------ */
/* Case: IRQ storm stress (scheduler-heap integrity under IRQ load)    */
/* ------------------------------------------------------------------ */

/* Rounds of {feed burst + IPC ping-pong + periodic thread churn}. Each
 * round issues STORM_FEEDS_PER_ROUND UART0 RX feeds (each one raises
 * IRQ 20 while pl011 has the line armed) plus a request/response IPC
 * roundtrip with the echo child; every STORM_CHURN_EVERY rounds a
 * slot-2 thread is spawned, joined and deleted. This hammers exactly
 * the interleavings the ISR/PendSV concurrency fix is about: external
 * IRQs preempting PendSV context and kernel-thread IPC processing
 * while the scheduler heap is being mutated.
 *
 * The feeds use varied DELAYS (in executed instructions, counted from
 * when the runner parses the magic line) so that they land at
 * arbitrary points of the following IPC activity -- including inside
 * SVC, PendSV and kernel-thread context, where an ISR-side scheduler
 * heap mutation would interleave with a half-finished heap op of the
 * suspended context. Immediate feeds always fire during pl011's TX
 * write (thread mode) and cannot reach those windows. */
#define STORM_ROUNDS 160
#define STORM_FEEDS_PER_ROUND 6
#define STORM_CHURN_EVERY 4

#define LABEL_PING 0x9A1u
#define LABEL_PONG 0x9A2u

static void storm_echo_child_fn(void *arg)
{
    const L4_thread_id parent = (L4_thread_id)arg;
    for (int i = 0; i < STORM_ROUNDS; ++i)
    {
        L4_thread_id from;
        const L4_msg_tag_t tag = L4_ipc(L4_NILTHREAD, parent,
                                        L4_timeouts(L4_never, L4_never), &from);
        if (L4_ipc_failed(tag) || tag.label != LABEL_PING)
            itest_thread_exit(1);
        L4_set_msg_tag(
            (L4_msg_tag_t){.u = 0, .t = 0, .flags = 0, .label = LABEL_PONG});
        L4_ipc(parent, L4_NILTHREAD, L4_timeouts(L4_never, L4_never), &from);
    }
    itest_thread_exit(0);
}

static void storm_churn_child_fn(void *arg)
{
    (void)arg;
    itest_thread_exit(0);
}

/* Formats "ITEST-FEED 53 <delay>" into buf (delay decimal). */
static void storm_feed_line(char *buf, unsigned delay)
{
    const char prefix[] = "ITEST-FEED 53 ";
    unsigned pos = 0;
    for (unsigned i = 0; i < sizeof(prefix) - 1; ++i)
        buf[pos++] = prefix[i];
    char digits[10];
    unsigned n = 0;
    if (delay == 0)
        digits[n++] = '0';
    while (delay != 0)
    {
        digits[n++] = (char)('0' + delay % 10);
        delay /= 10;
    }
    while (n != 0)
        buf[pos++] = digits[--n];
    buf[pos] = '\0';
}

static void case_irq_storm_stress(void)
{
    /* Start from a known RX-ring state (earlier cases may have left
     * bytes behind). */
    unsigned char drain[16];
    while (itest_term_read(drain, sizeof drain) > 0)
        ;

    const L4_thread_id echo =
        itest_thread_spawn(1, storm_echo_child_fn, (void *)L4_my_global_id());
    ITEST_CHECK_MSG(echo != L4_NILTHREAD,
                    "irq_storm_stress: echo spawn failed");
    if (echo == L4_NILTHREAD)
        return;

    int ipc_failures = 0;
    int churn_failures = 0;
    for (int round = 0; round < STORM_ROUNDS; ++round)
    {
        /* IRQ feed storm burst: each line makes the host runner feed
         * one byte into UART0 RX, raising IRQ 20 (while pl011 has the
         * line armed). The varied delays spread the feeds across the
         * following IPC activity so some land inside SVC/PendSV/
         * kernel-thread context. */
        for (int f = 0; f < STORM_FEEDS_PER_ROUND; ++f)
        {
            char line[24];
            const unsigned delay =
                100 + (unsigned)(round * 977 + f * 6151) % 30000;
            storm_feed_line(line, delay);
            itest_print_line(line);
        }

        /* Heavy IPC: request/response roundtrip with the echo child. */
        L4_set_msg_tag(
            (L4_msg_tag_t){.u = 0, .t = 0, .flags = 0, .label = LABEL_PING});
        L4_thread_id from;
        const L4_msg_tag_t tag =
            L4_ipc(echo, echo, L4_timeouts(L4_never, L4_never), &from);
        if (L4_ipc_failed(tag) || tag.label != LABEL_PONG)
            ++ipc_failures;

        /* Thread churn: spawn, join, delete a slot-2 thread. */
        if (round % STORM_CHURN_EVERY == 0)
        {
            const L4_thread_id churn =
                itest_thread_spawn(2, storm_churn_child_fn, NULL);
            if (churn == L4_NILTHREAD || itest_thread_join(2) != 0 ||
                !itest_thread_delete(2))
                ++churn_failures;
        }
    }

    const int echo_code = itest_thread_join(1);
    ITEST_CHECK_MSG(echo_code == 0, "irq_storm_stress: echo child failed");
    ITEST_CHECK_MSG(itest_thread_delete(1),
                    "irq_storm_stress: echo delete failed");
    ITEST_CHECK_MSG(ipc_failures == 0,
                    "irq_storm_stress: IPC failures during storm");
    ITEST_CHECK_MSG(churn_failures == 0,
                    "irq_storm_stress: thread churn failures during storm");

    /* Scheduler-heap integrity sanity after the storm: thread
     * spawn/join/delete, IPC and the clock must all still work. (The
     * suites that run after this one in the distribution are the
     * broader check -- heap corruption would wedge or mis-schedule
     * them.) */
    const L4_thread_id probe =
        itest_thread_spawn(2, storm_churn_child_fn, NULL);
    ITEST_CHECK_MSG(probe != L4_NILTHREAD,
                    "irq_storm_stress: post-storm spawn failed");
    if (probe != L4_NILTHREAD)
    {
        ITEST_CHECK_MSG(itest_thread_join(2) == 0,
                        "irq_storm_stress: post-storm join failed");
        ITEST_CHECK_MSG(itest_thread_delete(2),
                        "irq_storm_stress: post-storm delete failed");
    }
    /* Post-storm sanity: the clock must still advance. A yield only
     * round-robins the scheduler since the pause state was removed (it
     * no longer waits for a tick), so poll bounded instead of expecting
     * the yield itself to advance the clock. */
    const unsigned long t0 = itest_clock();
    unsigned long now = t0;
    for (unsigned i = 0; i < READ_DEADLINE_TICKS && now == t0; ++i)
    {
        L4_yield();
        now = itest_clock();
    }
    ITEST_CHECK_MSG(now > t0, "irq_storm_stress: clock stuck after storm");

    /* Leave the RX ring empty for any later TERM_READ consumers. */
    while (itest_term_read(drain, sizeof drain) > 0)
        ;
}

/* ------------------------------------------------------------------ */
/* Suite entry point                                                   */
/* ------------------------------------------------------------------ */

void itest_suite_main(void)
{
    static const struct itest_case cases[] = {
        {"attach_detach", case_attach_detach},
        {"irq_wait_semantics", case_irq_wait_semantics},
        {"deliver_to_handler", case_deliver_to_handler},
        {"deliver_while_blocked", case_deliver_while_blocked},
        {"no_delivery_to_wrong_thread", case_no_delivery_to_wrong_thread},
        {"unregistered_pend", case_unregistered_pend},
        {"irq_storm_stress", case_irq_storm_stress},
    };
    itest_run("itest_irq", cases, sizeof(cases) / sizeof(cases[0]));
}
