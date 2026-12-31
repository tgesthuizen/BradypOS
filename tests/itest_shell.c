/*
 * itest_shell.c — integration tests for the shell input/echo path:
 * UART0 RX delivery through the interrupt-driven, idling pl011 driver
 * (usr/pl011/pl011.c) and the term-service round trip that bsh's
 * readline() echo relies on (usr/bsh/bsh.c). Regression net for two
 * fixes on main:
 * - pl011 sporadic input (commit adec5e135): the UARTIFLS RX FIFO
 *   trigger level was never written (reset default: half-full = 8
 *   bytes, so single keystrokes raised no RX interrupt) and the
 *   receive-timeout interrupt (RTIM, IMSC bit 6) was not unmasked.
 * - bsh missing echo (commit d5e829c60): readline() did not echo
 *   received characters back through the term service.
 *
 * Test model and hardware rules (same as itest_irq.c):
 * - Test binaries never touch hardware directly. All UART interaction
 *   goes through the term service (pl011) via IPC. The HOST RUNNER
 *   (tests/emulator/run-integration-tests.ts) intercepts two magic
 *   protocol lines printed through the term service:
 *   "ITEST-FEED <hexbyte> [delay]" makes the runner call
 *   mcu.uart[0].feedByte(), simulating an external serial source on
 *   UART0 RX; "ITEST-EXPECT-TX <hexbyte>" arms a host-side check that
 *   the byte appears in the subsequent UART0 TX output (the runner
 *   reports a synthetic "expect_tx_<hex>" case for the suite: PASS
 *   when the byte shows up on the wire, FAIL at the suite's
 *   ITEST-DONE when it never does). Only the host can observe what
 *   the driver actually wrote to UARTDR, so TX verification is
 *   inherently host-side.
 * - This suite is deliberately NOT in tests/dist/itest.yaml (the
 *   concurrent distribution): that image runs bsh/shterm, which also
 *   read from the term service and would consume the fed bytes
 *   nondeterministically. It runs in the sequential distribution
 *   (tests/dist/sequential.yaml), where the suite is the only term
 *   RX consumer while it runs.
 *
 * What is verified where (rp2040js UART model,
 * src/peripherals/uart.ts in the emulator image):
 * - The emulator models ONLY the RX interrupt (RIM, IMSC bit 4) and
 *   TXINTR: feedByte() sets the RX interrupt status unconditionally
 *   (its source carries a "TODO check if the FIFO has reached the
 *   threshold level"), and neither UARTIFLS nor the receive-timeout
 *   interrupt (RTIM, bit 6) is modeled. In the emulator these cases
 *   therefore catch: RIM dropped from UARTIMSC, IRQ 20 not attached /
 *   not enabled at the NVIC, the RX FIFO not drained on IRQ, and
 *   TERM_READ/TERM_WRITE protocol regressions -- plus TX-path
 *   regressions (uart_write_nonblocking) via the host-side
 *   ITEST-EXPECT-TX checks.
 * - The UARTIFLS-trigger/RTIM half of fix adec5e135 is only observable
 *   on real PL011 hardware: with the trigger at its reset default and
 *   RTIM masked, single keystrokes sit in the hardware FIFO until 8
 *   accumulate and every wait below times out. The same test binary
 *   runs on hardware and fails cleanly there (bounded timeouts) when
 *   no serial source feeds UART0 RX. Closing the emulator gap would
 *   need an rp2040js patch modeling UARTIFLS/RTIM (precedent:
 *   tests/emulator/rp2040js-mpu.patch).
 * - bsh itself is not part of the test image (see above), so the
 *   readline() echo fix is verified via echo_roundtrip, which
 *   performs the exact term-service round trip the fixed readline()
 *   echo does -- read a byte via TERM_READ, echo it back with a
 *   single-byte TERM_WRITE -- with the echoed byte verified on the
 *   wire by the host.
 *
 * All waits are bounded by the system clock (READ_DEADLINE_TICKS);
 * without the runner's feed (real hardware without a serial source)
 * the input cases fail cleanly, they never hang.
 */

#include "itest.h"

#include <l4/schedule.h>
#include <stddef.h>

/* Bound for the term-read retry loops, in systick ticks (one tick is
 * ~10K executed instructions in the emulator, SYST_CALIB = 0x270f; see
 * itest_irq.c). */
#define READ_DEADLINE_TICKS 300u

/* ------------------------------------------------------------------ */
/* Term-service helpers                                                */
/* ------------------------------------------------------------------ */

/* Drains the term service RX ring so each case starts from a known
 * state (earlier cases may have left bytes behind). */
static void drain_term_rx(void)
{
    unsigned char drain[16];
    while (itest_term_read(drain, sizeof drain) > 0)
        ;
}

/* Byte returned by the most recent successful wait_for_term_byte(). */
static unsigned char last_term_byte;

/* Polls the term service for one expected byte, bounded by the system
 * clock. Returns 1 when the byte arrived, 0 on timeout, -1 when a
 * different byte arrived. The received byte is stored in
 * last_term_byte. */
static int wait_for_term_byte(unsigned char expected)
{
    unsigned char buf[8];
    const unsigned long deadline = itest_clock() + READ_DEADLINE_TICKS;
    while ((long)(deadline - itest_clock()) > 0)
    {
        const int n = itest_term_read(buf, sizeof buf);
        if (n > 0)
        {
            last_term_byte = buf[0];
            return buf[0] == expected ? 1 : -1;
        }
        L4_yield();
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Case: single_byte_input                                             */
/* ------------------------------------------------------------------ */

static void case_single_byte_input(void)
{
    /* Feed exactly ONE byte into UART0 RX. Without a delay the feed
     * happens synchronously while pl011 writes the magic line's final
     * byte to TX, so the IRQ fires while the driver is mid-write and
     * the kernel must latch and deliver it on the driver's next
     * receive. The idling pl011 driver fills its RX ring exclusively
     * from IRQ servicing, so the byte becoming readable through
     * TERM_READ proves the whole chain: peripheral IRQ -> kernel ISR
     * -> IPC delivery -> driver drains the FIFO -> client read.
     * Catches: RIM not unmasked in UARTIMSC, IRQ 20 not attached at
     * the NVIC, FIFO not drained on IRQ. */
    drain_term_rx();
    itest_print_line("ITEST-FEED 41");
    const int res = wait_for_term_byte(0x41);
    ITEST_CHECK_MSG(res == 1,
                    "single_byte_input: fed byte never arrived via term read");
    ITEST_CHECK_MSG(res != -1,
                    "single_byte_input: wrong byte from term read");
}

/* ------------------------------------------------------------------ */
/* Case: sporadic_single_bytes                                         */
/* ------------------------------------------------------------------ */

static void case_sporadic_single_bytes(void)
{
    /* Three single bytes, each fed with a delay (in executed
     * instructions, counted from when the runner parses the magic
     * line) so the feed fires while pl011 is blocked in its receive --
     * exercising the kernel's softirq delivery path instead of the
     * latch-and-deliver path of single_byte_input -- and each verified
     * readable BEFORE the next one is fed.
     *
     * On real hardware this is the sporadic-input regression net: with
     * the UARTIFLS trigger at its reset default (half-full = 8 bytes)
     * and RTIM masked, single keystrokes never reach the trigger level
     * and sit in the hardware FIFO until 8 accumulate, so every wait
     * below times out. In the emulator (which models neither UARTIFLS
     * nor RTIM; see the file header) the case catches RIM / IRQ-attach
     * / FIFO-drain regressions. */
    static const struct
    {
        unsigned char byte;
        const char *feed_line;
    } steps[] = {
        {0x42, "ITEST-FEED 42 5000"},
        {0x43, "ITEST-FEED 43 5000"},
        {0x44, "ITEST-FEED 44 5000"},
    };
    drain_term_rx();
    for (unsigned i = 0; i < sizeof(steps) / sizeof(steps[0]); ++i)
    {
        itest_print_line(steps[i].feed_line);
        const int res = wait_for_term_byte(steps[i].byte);
        ITEST_CHECK_MSG(
            res == 1,
            "sporadic_single_bytes: fed byte never arrived via term read");
        ITEST_CHECK_MSG(res != -1,
                        "sporadic_single_bytes: wrong byte from term read");
        if (res != 1)
            return; /* do not feed further bytes into a broken path */
    }
}

/* ------------------------------------------------------------------ */
/* Case: term_output_path                                              */
/* ------------------------------------------------------------------ */

static void case_term_output_path(void)
{
    /* Arm the host runner's TX verification for each byte of the
     * sequence, then write the raw bytes through the term service.
     * The expected bytes are non-printable and neither '\n' nor '\r':
     * protocol output is printable ASCII only (so a host-side match
     * cannot false-trigger on lines like "TEST ... PASS"), and
     * '\n'/'\r' would disturb the runner's line framing (pl011 expands
     * '\n' to "\r\n" on the wire).
     *
     * This case's own check covers only the IPC write being accepted;
     * the bytes actually reaching the UART TX wire is verified
     * host-side via the armed ITEST-EXPECT-TX checks (synthetic
     * expect_tx_01/02/03 cases). Together they cover the full output
     * path: TERM_WRITE IPC -> pl011 -> uart_write_nonblocking ->
     * UARTDR -> wire. */
    itest_print_line("ITEST-EXPECT-TX 01");
    itest_print_line("ITEST-EXPECT-TX 02");
    itest_print_line("ITEST-EXPECT-TX 03");
    static const unsigned char seq[] = {0x01, 0x02, 0x03};
    ITEST_CHECK_MSG(itest_term_write(seq, sizeof seq),
                    "term_output_path: term write not accepted");
}

/* ------------------------------------------------------------------ */
/* Case: echo_roundtrip                                                */
/* ------------------------------------------------------------------ */

static void case_echo_roundtrip(void)
{
    /* Mirrors the echo loop of bsh's readline() (usr/bsh/bsh.c, fix
     * d5e829c60): read a byte from the term service and echo it back
     * with a single-byte TERM_WRITE. bsh itself is not in the test
     * image (it would consume the fed bytes), so this case verifies
     * the same round trip the readline() echo performs:
     * - RX delivery: fed byte -> pl011 IRQ -> ring -> TERM_READ,
     *   checked here against the fed byte;
     * - TX output: TERM_WRITE -> UARTDR -> wire, verified host-side
     *   via the armed ITEST-EXPECT-TX check (synthetic expect_tx_04
     *   case).
     * A broken RX path fails both the check here and the host-side
     * check; a missing echo or broken TX path fails the host-side
     * check at the suite's ITEST-DONE. */
    drain_term_rx();
    itest_print_line("ITEST-EXPECT-TX 04");
    itest_print_line("ITEST-FEED 04 5000");
    const int res = wait_for_term_byte(0x04);
    ITEST_CHECK_MSG(res == 1,
                    "echo_roundtrip: fed byte never arrived via term read");
    ITEST_CHECK_MSG(res != -1, "echo_roundtrip: wrong byte from term read");
    if (res != 1)
        return;
    /* Echo the received byte back, like readline() echoes each
     * accepted character. */
    const unsigned char echo = last_term_byte;
    ITEST_CHECK_MSG(itest_term_write(&echo, 1),
                    "echo_roundtrip: echo write not accepted");
}

/* ------------------------------------------------------------------ */
/* Suite entry point                                                   */
/* ------------------------------------------------------------------ */

void itest_suite_main(void)
{
    static const struct itest_case cases[] = {
        {"single_byte_input", case_single_byte_input},
        {"sporadic_single_bytes", case_sporadic_single_bytes},
        {"term_output_path", case_term_output_path},
        {"echo_roundtrip", case_echo_roundtrip},
    };
    itest_run("itest_shell", cases, sizeof(cases) / sizeof(cases[0]));
}
