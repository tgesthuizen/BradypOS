#ifndef BRADYPOS_ITEST_H
#define BRADYPOS_ITEST_H

/*
 * Minimal integration-test framework for BradypOS userspace test binaries.
 *
 * Test binaries are ordinary userspace programs (like usr/bsh) that are
 * spawned by root via /etc/inittab when the image is built with
 * -DBRADYPOS_INTEGRATION_TESTS=ON. They report results by writing protocol
 * lines through the term service (the pl011 driver) via IPC -- tests never
 * touch UART hardware directly; the host-side runner
 * (tests/emulator/run-integration-tests.ts) parses the emulator output.
 * Test images must therefore contain pl011 (all specs in tests/dist/ do).
 *
 * Reporting protocol (one line each, LF-terminated):
 *   ITEST-CASES <suite> <case> [<case> ...]   announced at suite start;
 *                                             long lists wrap across
 *                                             several ITEST-CASES lines,
 *                                             which the runner accumulates
 *   TEST <suite>.<case> PASS
 *   TEST <suite>.<case> FAIL <detail>
 *   ITEST-DONE <suite> <passed> <failed>
 *
 * Every protocol line is at most 126 content bytes (ITEST_LINE_MAX in
 * itest.c), is prefixed with a newline and emitted as a single
 * TERM_WRITE message (128 bytes with framing, fitting pl011's 128-byte
 * acceptor), so a line can never be interleaved with output from other
 * threads (bsh, the pl011 driver, other test binaries): pl011 processes
 * one message at a time. Longer logical output (case lists, FAIL
 * details) is wrapped into multiple complete lines; continuation detail
 * lines are indented and match no protocol pattern, so the runner
 * ignores them. itest_libc reports via newlib printf instead and is not
 * bound by this limit (it runs alone in its image).
 *
 * Thread model / limitations (derived from the kernel sources):
 * - All threads of a test binary share one address space (BradypOS is a
 *   single-address-space OS), so globals are shared between the main thread
 *   and its children.
 * - Each thread needs its own UTCB. The kernel only accepts UTCB locations
 *   inside the UTCB-area fpage that root assigns to the binary
 *   (syscall_thread_control() checks fpage_contains_object()) and requires
 *   64-byte alignment (L4_UTCB_ALIGN, so every UTCB address is a valid
 *   local thread ID per L4 X.2 p.14), so the framework carves up to
 *   ITEST_MAX_THREADS UTCBs at a 192-byte stride out of the binary's
 *   1024-byte __utcb area (see framework/data.s; root derives the area
 *   fpage size from the runtime __utcb alignment, usr/root/exec.c).
 * - Child thread numbers are derived from our own thread number:
 *   child_no = own_no + ITEST_THREAD_NO_STRIDE * slot. Root assigns program
 *   thread numbers sequentially starting at 0x42, so with the stride of 0x40
 *   children never collide with program threads as long as fewer than 0x40
 *   programs are spawned.
 * - Child threads may be alive concurrently (slots 1 and 2): the kernel
 *   bug that previously corrupted the address-space sibling list when a
 *   second child was created (missing prev_sibling fixup in
 *   kern/syscall/thread_control.c) is fixed, and thread_list
 *   insert/delete corruption in kern/thread.c is fixed as well.
 * - The kernel has THREAD_MAX_COUNT = 16 thread slots in total; tests must
 *   delete their children when done.
 */

#include <l4/thread.h>
#include <l4/time.h>
#include <l4/utcb.h>
#include <stdbool.h>
#include <stddef.h>

enum
{
    /* main thread + 2 children; slots at stride 192 in the 1024-byte
     * UTCB area (main +0, children +192/+384; 384+140 <= 1024) */
    ITEST_MAX_THREADS = 3,
    /* child thread number stride, see comment above */
    ITEST_THREAD_NO_STRIDE = 0x40,
    /* bytes of stack per child thread */
    ITEST_CHILD_STACK_SIZE = 1024,
};

/* UTCB slot stride inside a binary's UTCB area (framework/data.s for
 * suite binaries, usr/root/data.s for root). 192 = 3*64 keeps every slot
 * 64-byte aligned, so each UTCB address is a valid local thread ID
 * (L4 X.2 p.14: low 6 bits 0) and passes the kernel's L4_UTCB_ALIGN
 * validation. sizeof(L4_utcb_t) is 140 bytes. Exported so suites with
 * custom threads (itest_kthread) place their UTCBs at the same
 * 64-aligned offsets. */
#define ITEST_UTCB_STRIDE 192u

typedef void (*itest_case_fn)(void);

struct itest_case
{
    const char *name;
    itest_case_fn fn;
};

/* Defined by each test binary; called by the framework crt0 (_start).
 * Must not return (call itest_run(), which parks the thread). */
void itest_suite_main(void);

/* Runs all cases, prints the protocol lines for each of them plus the
 * final ITEST-DONE line, then parks the calling thread forever. */
__attribute__((noreturn)) void
itest_run(const char *suite, const struct itest_case *cases, unsigned count);

/* Records a check result for the currently running test case. The first
 * failing check of a case determines its FAIL detail string. */
void itest_check(bool condition, const char *detail);

#define ITEST_CHECK(cond) itest_check((cond), #cond)
#define ITEST_CHECK_MSG(cond, msg) itest_check((cond), (msg))

/* Writes a single line through the term service, framed with newlines and
 * sent as one IPC message (atomic against other printers). Mostly useful
 * for debugging tests; prefer the protocol helpers above for actual
 * results. */
void itest_print_line(const char *line);

/* Diagnostic helper: prints "<prefix><value as 8-digit hex>" as a line. */
void itest_print_hex_line(const char *prefix, unsigned value);

/* Reads up to `size` bytes from the term service (pl011) into `buf`.
 * Non-blocking read: returns the number of bytes the driver's RX ring
 * held at request time (0 when empty), or -1 on IPC/protocol errors.
 * Used by suites that verify interrupt-driven RX (itest_irq); ordinary
 * suites only write. */
int itest_term_read(void *buf, unsigned size);
/* Writes `size` raw bytes at `buf` to the term service (pl011) via the
 * TERM_WRITE protocol, WITHOUT the newline framing itest_print_line()
 * adds, using the same chunked-write client logic as the framework's
 * own output path. Exposed for suites that verify the UART TX path
 * byte-exactly (itest_shell): the host runner observes the raw bytes on
 * the wire and checks them via its ITEST-EXPECT-TX magic line. Returns
 * true when the server accepted all bytes. */
bool itest_term_write(const void *buf, unsigned size);
/* Sends `size` bytes at `buf` to the term-protocol server `server`
 * (include/term.h TERM_WRITE protocol) using the same client logic as the
 * framework's own output path: chunked writes, and on a 0-byte reply
 * L4_yield() + retry within the time-based retry budget of
 * include/term.h. Returns true when the server accepted all bytes.
 *
 * Exposed so suites can test the client retry policy against a mock term
 * server: the real pl011 never replies 0 on the rp2040js emulator (its
 * UART drains instantly), so the retry path is otherwise untestable
 * there. Not for producing test output -- use the protocol helpers. */
bool itest_term_write_to(L4_thread_id server, const char *buf, size_t size);

/* --- child thread helpers ------------------------------------------------- */

typedef void (*itest_thread_fn)(void *arg);

/* Creates and starts a child thread in `slot` (1..ITEST_MAX_THREADS-1) that
 * runs fn(arg). The child runs on its own stack with its own UTCB inside
 * this binary's address space. Returns the child's global thread id, or
 * L4_NILTHREAD if the thread could not be created. */
L4_thread_id itest_thread_spawn(unsigned slot, itest_thread_fn fn, void *arg);

/* Blocks until the child in `slot` returns from its function and sends its
 * completion message. Returns the child's exit code (0 if its function
 * returned normally), or -1 on IPC errors. */
int itest_thread_join(unsigned slot);

/* Deletes the child thread in `slot`. Returns true on success. */
bool itest_thread_delete(unsigned slot);

/* Called from within a child thread to finish it immediately with the
 * given exit code (instead of returning from its function). */
__attribute__((noreturn)) void itest_thread_exit(int code);

/* --- root-mediated raw thread ops ----------------------------------------- */

/* Asks root to create `dest` in a FRESH address space with the caller as
 * pager and scheduler (unprivileged callers may not invoke
 * ThreadControl/SpaceControl themselves, L4 X.2 §2.4/§2.5). Root picks
 * the UTCB area from its own page pool and configures the AS (pinned
 * KIP + UTCB area); on success *utcb_out receives the child's UTCB
 * address. The caller maps the child's code/stack pages into the AS
 * itself (map items through the pager-message path) and starts the
 * child with the pager start protocol. Returns true on success. */
bool itest_root_thread_create_fresh(L4_thread_id dest, unsigned *utcb_out);

/* Asks root to delete a thread it created for the caller via
 * itest_root_thread_create_fresh (or the framework's unprivileged
 * spawn). Returns true on success. */
bool itest_root_thread_delete(L4_thread_id dest);

/* --- timing helpers ------------------------------------------------------- */

/* Current value of the kernel system clock, in systick ticks. */
unsigned long itest_clock(void);

#endif
