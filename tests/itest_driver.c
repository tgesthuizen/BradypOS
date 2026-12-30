/*
 * itest_driver.c — sequential integration-test driver.
 *
 * Instead of spawning all test suites at boot (which requires the sum of
 * all suites' threads to fit in THREAD_MAX_COUNT), this driver is the only
 * init entry (via the inittab's `privload` action, so it may delegate
 * privileged spawns to the suites that need them). It auto-discovers
 * test binaries by listing the libexec/tests directory via the VFS
 * (romfs) service, then spawns each one via the ROOT_SPAWN/ROOT_PRIVLOAD
 * protocol (usr/root/spawn.c), waits for the suite to finish
 * (ROOT_EXIT_NOTIFY forwarded by root), then spawns the next suite.
 *
 * Thread budget becomes: system threads + driver (1) + max suite threads,
 * instead of system threads + sum of all suites' threads. This allows many
 * more tests to be packed into a single distribution image.
 *
 * The driver reports progress via the term service using the same protocol
 * as the itest framework, so the host runner
 * (tests/emulator/run-integration-tests.ts) can parse the output.
 *
 * The driver uses a two-pass directory listing: pass 1 collects all suite
 * names from /libexec/tests/, then emits ITEST-CASES with spawn_<name> for
 * each discovered suite. Pass 2 spawns each suite and reports results.
 * This ensures the announced cases match the reported TEST lines, which
 * the host runner cross-checks.
 *
 * Output goes through the term service (pl011 driver) via IPC, not by
 * poking UART registers directly -- the UART driver owns that hardware.
 *
 * Test discovery: all regular files in /libexec/tests/ are treated as
 * test suites. There is no hardcoded list -- dropping a new test binary
 * into the romfs directory is enough to have it run.
 */

#include <l4/ipc.h>
#include <l4/schedule.h>
#include <l4/thread.h>
#include <l4/utcb.h>
#include <root.h>
#include <service.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <term.h>
#include <vfs.h>
#include <vfs/client.h>

/* ------------------------------------------------------------------ */
/* Service discovery                                                    */
/* ------------------------------------------------------------------ */

extern L4_utcb_t __utcb;

/* The UTCB address root chose for this thread, captured from the r0
 * word of the pager start protocol at entry (crt0 below). Ordinary
 * spawns pass this binary's own __utcb; privileged spawns (the driver
 * runs via the inittab's `privload` action so it may delegate
 * privileged suite spawns) relocate the UTCB into root's UTCB area --
 * every UTCB access must then go through L4_my_utcb(), never through
 * the linked __utcb symbol. */
static unsigned driver_utcb_addr;

L4_utcb_t *L4_my_utcb(void)
{
    return driver_utcb_addr != 0 ? (L4_utcb_t *)driver_utcb_addr : &__utcb;
}

static L4_thread_id term_service;
static L4_thread_id romfs_service;

static L4_thread_id fetch_service(const char *svc)
{
    const L4_thread_id root_thread = L4_my_utcb()->t_pager;
    union
    {
        char c[4];
        unsigned u;
    } v;
    memcpy(&v.c, svc, sizeof(v.c));
    L4_load_mr(
        SERV_GET_OP,
        (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = SERV_GET}.raw);
    L4_load_mr(SERV_GET_NAME, v.u);
    L4_thread_id from;
    L4_msg_tag_t tag = L4_ipc(root_thread, root_thread,
                              L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(tag) || tag.label != SERV_GET_RET || tag.u != 1 ||
        tag.t != 0)
    {
        return L4_NILTHREAD;
    }
    unsigned tid;
    L4_store_mr(SERV_GET_RET_TID, &tid);
    return (L4_thread_id)tid;
}

static L4_thread_id wait_for_service(const char *svc)
{
    L4_thread_id tid = L4_NILTHREAD;
    tid = fetch_service(svc);
    while (L4_is_nil_thread(tid))
    {
        L4_yield();
        tid = fetch_service(svc);
    }
    return tid;
}

/* ------------------------------------------------------------------ */
/* Term service output                                                  */
/* ------------------------------------------------------------------ */

static bool term_write(const char *buf, size_t size)
{
    unsigned zero_replies = 0;
    unsigned long stall_start = 0;
    while (size)
    {
        L4_load_mr(
            TERM_WRITE_OP,
            (L4_msg_tag_t){.u = 1, .t = 2, .flags = 0, .label = TERM_WRITE}
                .raw);
        L4_load_mr(TERM_WRITE_FLAGS, 0);
        struct L4_simple_string_item item = {.c = 0,
                                             .type = L4_data_type_string_item,
                                             .compound = 0,
                                             .length = size,
                                             .ptr = (unsigned)buf};
        L4_load_string_item(TERM_WRITE_BUF, &item);
        L4_thread_id from;
        L4_msg_tag_t answer_tag = L4_ipc(
            term_service, term_service, L4_timeouts(L4_never, L4_never), &from);
        if (L4_ipc_failed(answer_tag) || answer_tag.label != TERM_WRITE_RET)
        {
            return false;
        }
        unsigned written;
        L4_store_mr(TERM_WRITE_RET_SIZE, &written);
        if (written > size)
        {
            return false;
        }
        if (written == 0)
        {
            /* 0-byte reply is transient (TX FIFO still full -- the
             * server's TX path is non-blocking): yield and retry within
             * the time-based budget of include/term.h instead of
             * dropping output. */
            if (zero_replies == 0)
                stall_start = (unsigned long)L4_system_clock().raw;
            ++zero_replies;
            if (term_write_retry_exhausted(zero_replies, stall_start))
            {
                return false;
            }
            L4_yield();
            continue;
        }
        zero_replies = 0;
        buf += written;
        size -= written;
    }
    return true;
}

static void term_puts(const char *s) { term_write(s, strlen(s)); }

/* Print an unsigned integer via the term service. */
static void term_put_uint(unsigned v)
{
    char buf[10];
    int i = 0;
    if (v == 0)
    {
        term_puts("0");
        return;
    }
    while (v > 0 && i < 10)
    {
        buf[i++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (i > 0)
    {
        char c[2] = {buf[--i], '\0'};
        term_puts(c);
    }
}

/* ------------------------------------------------------------------ */
/* Driver logic                                                         */
/* ------------------------------------------------------------------ */

/* Suites whose main must run privileged (inside root's own address
 * space): they exercise ThreadControl/SpaceControl semantics directly,
 * which L4 X.2 reserves for privileged threads (§2.4/§2.5). Keep this
 * list in sync with the PRIVILEGED_MAIN target properties in
 * tests/CMakeLists.txt -- mkdist derives the inittab `privload`
 * actions from the same properties. The driver itself runs privileged
 * (privload inittab entry), which is what entitles it to request
 * privileged spawns: root honors ROOT_PRIVLOAD only from requesters it
 * started via a privload itself. */
static const char *const privileged_suites[] = {"itest_kthread",
                                                "itest_thread"};

static bool suite_needs_privileged(const char *name)
{
    for (unsigned i = 0;
         i < sizeof(privileged_suites) / sizeof(privileged_suites[0]); ++i)
        if (strcmp(name, privileged_suites[i]) == 0)
            return true;
    return false;
}

/* Spawn a suite by path via ROOT_SPAWN/ROOT_PRIVLOAD and wait for it to
 * exit.  Returns the suite's exit code, or -1 on spawn failure. */
static int run_suite(const char *path, size_t path_len, bool privileged)
{
    const L4_thread_id root = L4_my_utcb()->t_pager;

    /* Send the spawn request with the path as untyped words.  The word
     * count must include the NUL terminator: when path_len is a
     * multiple of 4 the terminator would otherwise fall outside the
     * last word and root would read a truncated, non-terminated path. */
    const unsigned num_words =
        (path_len + 1 + sizeof(unsigned) - 1) / sizeof(unsigned);
    L4_msg_tag_t tag = {.u = num_words,
                        .t = 0,
                        .flags = 0,
                        .label = privileged ? ROOT_PRIVLOAD : ROOT_SPAWN};
    L4_load_mr(0, tag.raw);

    char path_buf[VFS_PATH_MAX];
    memset(path_buf, 0, sizeof(path_buf));
    memcpy(path_buf, path, path_len);
    for (unsigned i = 0; i < num_words; ++i)
    {
        unsigned word;
        memcpy(&word, path_buf + i * sizeof(unsigned), sizeof(unsigned));
        L4_load_mr(1 + i, word);
    }

    L4_thread_id from;
    L4_msg_tag_t reply =
        L4_ipc(root, root, L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(reply) || reply.label == ROOT_ERROR)
    {
        return -1;
    }
    if (reply.label != ROOT_SPAWN_RET || reply.u < 1)
    {
        return -1;
    }

    /* Wait for the exit notification forwarded by root */
    L4_msg_tag_t exit_tag =
        L4_ipc(L4_NILTHREAD, root, L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(exit_tag) || exit_tag.label != ROOT_EXIT_NOTIFY)
    {
        return -1;
    }
    /* The notification MUST carry the exit code in MR1.  A malformed
     * notification (u < 1) must NOT be treated as exit code 0 -- that
     * would mask a failure as a pass. */
    if (exit_tag.u < 1)
    {
        return -1;
    }

    unsigned exit_code = 0;
    L4_store_mr(1, &exit_code);
    return (int)exit_code;
}

/* fds used by the driver for VFS operations */
enum
{
    DRIVER_ROOT_FD = 3,
    DRIVER_LIBEXEC_FD = 4,
    DRIVER_TESTS_FD = 5,
};

/* Maximum number of test suites the driver can handle. Suite names are
 * stored in a static buffer (no malloc) for the two-pass directory
 * listing: pass 1 collects names, pass 2 spawns each suite. */
#define MAX_SUITES 16
/* romfs filename limit is 15 chars + NUL */
#define MAX_SUITE_NAME_LEN 16

static char suite_names[MAX_SUITES][MAX_SUITE_NAME_LEN];

/* Emit "ITEST-CASES itest_driver <case1> <case2> ..." for the given
 * case names. Must be called exactly once per driver run, before any
 * TEST lines -- the host runner cross-checks announced cases against
 * reported results. */
static void announce_cases(const char *const *cases, int count)
{
    term_puts("\nITEST-CASES itest_driver");
    for (int i = 0; i < count; ++i)
    {
        term_puts(" ");
        term_puts(cases[i]);
    }
    term_puts("\n");
}

/* Emit a single-case ITEST-CASES + FAIL result for an error path.
 * Used when directory navigation fails before any suites are discovered. */
static void report_error(const char *case_name)
{
    const char *cases[] = {case_name};
    announce_cases(cases, 1);
    term_puts("TEST itest_driver.");
    term_puts(case_name);
    term_puts(" FAIL\n");
}

static void driver_main(void)
{
    int total_failed = 0;
    int total_passed = 0;
    int total_run = 0;

    term_service = wait_for_service("term");
    romfs_service = wait_for_service("rom\0");

    /* Navigate to /libexec/tests/. Each error path announces its own
     * case name so the host runner can match ITEST-CASES against TEST
     * results. */
    if (!open_root_fd(romfs_service, DRIVER_ROOT_FD))
    {
        report_error("open_root");
        total_failed = 1;
        goto done;
    }
    static const char libexec[] = "libexec";
    if (!open_at(romfs_service, DRIVER_ROOT_FD, DRIVER_LIBEXEC_FD, libexec,
                 sizeof(libexec) - 1))
    {
        report_error("open_libexec");
        total_failed = 1;
        goto done;
    }
    static const char tests[] = "tests";
    if (!open_at(romfs_service, DRIVER_LIBEXEC_FD, DRIVER_TESTS_FD, tests,
                 sizeof(tests) - 1))
    {
        report_error("open_tests");
        total_failed = 1;
        goto done;
    }
    close(romfs_service, DRIVER_LIBEXEC_FD);
    close(romfs_service, DRIVER_ROOT_FD);

    /* Pass 1: collect all regular file names in /libexec/tests/ */
    int suite_count = 0;
    static char filename_buf[VFS_PATH_MAX];
    size_t offset = 0;
    while (1)
    {
        struct dirent_t dirent =
            readdir(romfs_service, DRIVER_TESTS_FD, offset, filename_buf);
        if (!dirent.success)
        {
            break;
        }
        if (dirent.type != VFS_FT_REGULAR)
        {
            if (dirent.next_offset == 0)
                break;
            offset = dirent.next_offset;
            continue;
        }
        const size_t name_len = strlen(dirent.file_name);
        if (name_len >= MAX_SUITE_NAME_LEN || suite_count >= MAX_SUITES)
        {
            /* Name too long or too many suites: skip */
            if (dirent.next_offset == 0)
                break;
            offset = dirent.next_offset;
            continue;
        }
        memcpy(suite_names[suite_count], dirent.file_name, name_len + 1);
        ++suite_count;

        if (dirent.next_offset == 0)
            break;
        offset = dirent.next_offset;
    }

    if (suite_count == 0)
    {
        report_error("empty");
        total_failed = 1;
        goto done_close;
    }

    /* Announce all spawn_<name> cases before reporting any results.
     * The host runner requires announced cases to match TEST lines. */
    {
        /* Build "spawn_<name>" strings in a static buffer */
        static char case_names[MAX_SUITES][MAX_SUITE_NAME_LEN + 7];
        const char *case_ptrs[MAX_SUITES];
        for (int i = 0; i < suite_count; ++i)
        {
            memcpy(case_names[i], "spawn_", 6);
            memcpy(case_names[i] + 6, suite_names[i],
                   strlen(suite_names[i]) + 1);
            case_ptrs[i] = case_names[i];
        }
        announce_cases(case_ptrs, suite_count);
    }

    /* Pass 2: spawn each suite and report the result.
     *
     * The TEST line is emitted AFTER run_suite() returns, not before.
     * Emitting a prefix before spawning would interleave with the
     * suite's own UART output, producing broken lines that the host
     * runner cannot parse (e.g. "TEST itest_driver.spawn_foo ITEST-CASES
     * bar ..." on one line). Emitting the complete line atomically
     * after the suite finishes keeps the protocol parseable. */
    for (int i = 0; i < suite_count; ++i)
    {
        char path[VFS_PATH_MAX];
        static const char prefix[] = "libexec/tests/";
        const size_t prefix_len = sizeof(prefix) - 1;
        const size_t name_len = strlen(suite_names[i]);
        memcpy(path, prefix, prefix_len);
        memcpy(path + prefix_len, suite_names[i], name_len + 1);
        const size_t path_len = prefix_len + name_len;

        const int code =
            run_suite(path, path_len, suite_needs_privileged(suite_names[i]));
        ++total_run;

        /* Emit the complete TEST line atomically. Leading \n ensures
         * the line starts at a line boundary even if the suite's last
         * output lacked a trailing newline. */
        term_puts("\nTEST itest_driver.spawn_");
        term_puts(suite_names[i]);
        term_puts(" ");
        if (code < 0)
        {
            term_puts("FAIL spawn-error\n");
            ++total_failed;
        }
        else if (code > 0)
        {
            term_puts("FAIL suite-reported-failures\n");
            ++total_failed;
        }
        else
        {
            term_puts("PASS\n");
            ++total_passed;
        }
    }

done_close:
    close(romfs_service, DRIVER_TESTS_FD);

done:
    /* The ITEST-DONE counts MUST match the observed TEST results: the
     * host runner cross-checks passed/failed counts against the TEST
     * lines it saw. Error paths report a single FAIL (0 1); the success
     * path reports the actual per-suite pass/fail counts. */
    term_puts("ITEST-DONE itest_driver ");
    term_put_uint((unsigned)total_passed);
    term_puts(" ");
    term_put_uint((unsigned)total_failed);
    term_puts("\n");

    /* Notify root and let root delete our thread and reclaim our pages
     * (usr/root/root.c handles ROOT_EXIT_NOTIFY).  Blocking send: the
     * exit code must not be silently dropped.  We must not delete
     * ourselves -- root frees our stack pages as part of the reclaim. */
    const L4_thread_id pager = L4_my_utcb()->t_pager;
    if (pager != L4_NILTHREAD)
    {
        L4_set_msg_tag((L4_msg_tag_t){
            .u = 1, .t = 0, .flags = 0, .label = ROOT_EXIT_NOTIFY});
        L4_load_mr(1, (unsigned)(total_failed > 0 ? 1 : 0));
        L4_thread_id from;
        L4_ipc(pager, L4_NILTHREAD, L4_timeouts(L4_never, L4_zero_time), &from);
    }
    /* Park without burning CPU until root deletes us (blocked receive
     * from ourselves; nobody ever sends to us). */
    while (1)
    {
        L4_thread_id park_from;
        L4_ipc(L4_NILTHREAD, L4_my_global_id(), L4_timeouts(L4_never, L4_never),
               &park_from);
    }
}

/* Program entry point, same ABI as bsh and the itest framework: SP
 * points at {utcb, got}. r1 holds the GOT base (kept in r9 by PIE
 * code); r0 holds the UTCB address root chose for this thread -- this
 * binary's __utcb for ordinary spawns, root's UTCB-area block slot for
 * privileged spawns -- and is passed to driver_crt0_start, which
 * captures it so L4_my_utcb() returns the true UTCB address. */
static void driver_crt0_start(unsigned utcb_addr) __attribute__((noreturn));
static void driver_crt0_start(unsigned utcb_addr)
{
    driver_utcb_addr = utcb_addr;
    driver_main();
    __builtin_unreachable();
}

__attribute__((naked)) void _start(void)
{
    asm volatile("pop {r0, r1}\n\t"
                 "movs r9, r1\n\t"
                 "movs r2, #0\n\t"
                 "movs lr, r2\n\t"
                 "bl %c[start]\n\t"
                 :
                 : [start] ""(driver_crt0_start));
}
