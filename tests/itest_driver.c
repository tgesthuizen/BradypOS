/*
 * itest_driver.c — sequential integration-test driver.
 *
 * Instead of spawning all test suites at boot (which requires the sum of
 * all suites' threads to fit in THREAD_MAX_COUNT), this driver is the only
 * init entry. It auto-discovers test binaries by listing the libexec/tests
 * directory via the VFS (romfs) service, then spawns each one via the
 * ROOT_SPAWN protocol (usr/root/spawn.c), waits for the suite to finish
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
#include <stddef.h>
#include <string.h>
#include <term.h>
#include <vfs.h>
#include <vfs/client.h>

/* ------------------------------------------------------------------ */
/* Service discovery                                                    */
/* ------------------------------------------------------------------ */

extern L4_utcb_t __utcb;

static L4_thread_id term_service;
static L4_thread_id romfs_service;

static L4_thread_id fetch_service(const char *svc)
{
    const L4_thread_id root_thread = __utcb.t_pager;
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
        if (written == 0 || written > size)
        {
            return false;
        }
        buf += written;
        size -= written;
    }
    return true;
}

static void term_puts(const char *s) { term_write(s, strlen(s)); }

/* ------------------------------------------------------------------ */
/* Driver logic                                                         */
/* ------------------------------------------------------------------ */

/* Spawn a suite by path via ROOT_SPAWN and wait for it to exit.
 * Returns the suite's exit code, or -1 on spawn failure. */
static int run_suite(const char *path, size_t path_len)
{
    const L4_thread_id root = __utcb.t_pager;

    /* Send ROOT_SPAWN with path as untyped words.  The word count must
     * include the NUL terminator: when path_len is a multiple of 4 the
     * terminator would otherwise fall outside the last word and root
     * would read a truncated, non-terminated path. */
    const unsigned num_words =
        (path_len + 1 + sizeof(unsigned) - 1) / sizeof(unsigned);
    L4_msg_tag_t tag = {
        .u = num_words, .t = 0, .flags = 0, .label = ROOT_SPAWN};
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

static void driver_main(void)
{
    int total_failed = 0;
    int total_run = 0;

    term_service = wait_for_service("term");
    romfs_service = wait_for_service("rom\0");

    term_puts("\nITEST-CASES itest_driver sequential_run\n");

    /* Navigate to /libexec/tests/ */
    if (!open_root_fd(romfs_service, DRIVER_ROOT_FD))
    {
        term_puts("TEST itest_driver.open_root FAIL\n");
        ++total_failed;
        goto done;
    }
    static const char libexec[] = "libexec";
    if (!open_at(romfs_service, DRIVER_ROOT_FD, DRIVER_LIBEXEC_FD, libexec,
                 sizeof(libexec) - 1))
    {
        term_puts("TEST itest_driver.open_libexec FAIL\n");
        ++total_failed;
        goto done;
    }
    static const char tests[] = "tests";
    if (!open_at(romfs_service, DRIVER_LIBEXEC_FD, DRIVER_TESTS_FD, tests,
                 sizeof(tests) - 1))
    {
        term_puts("TEST itest_driver.open_tests FAIL\n");
        ++total_failed;
        goto done;
    }
    close(romfs_service, DRIVER_LIBEXEC_FD);
    close(romfs_service, DRIVER_ROOT_FD);

    /* List all regular files in /libexec/tests/ and run each one */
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
            /* Skip directories, hardlinks, etc. */
            if (dirent.next_offset == 0)
                break;
            offset = dirent.next_offset;
            continue;
        }

        /* Build the full path: "libexec/tests/<name>" */
        char path[VFS_PATH_MAX];
        static const char prefix[] = "libexec/tests/";
        const size_t prefix_len = sizeof(prefix) - 1;
        const size_t name_len = strlen(dirent.file_name);
        if (prefix_len + name_len >= VFS_PATH_MAX)
        {
            /* Name too long, skip */
            if (dirent.next_offset == 0)
                break;
            offset = dirent.next_offset;
            continue;
        }
        memcpy(path, prefix, prefix_len);
        memcpy(path + prefix_len, dirent.file_name, name_len + 1);
        const size_t path_len = prefix_len + name_len;

        term_puts("TEST itest_driver.spawn_");
        term_puts(dirent.file_name);
        term_puts(" ");

        const int code = run_suite(path, path_len);
        ++total_run;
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
        }

        if (dirent.next_offset == 0)
            break;
        offset = dirent.next_offset;
    }
    close(romfs_service, DRIVER_TESTS_FD);

done:
    /* A run with zero suites executed is a failure: an empty or
     * missing test directory must never report success. */
    if (total_run == 0 && total_failed == 0)
        total_failed = 1;

    /* The ITEST-DONE line and the exit code MUST agree: the host runner
     * parses the former, root forwards the latter. */
    term_puts("ITEST-DONE itest_driver ");
    if (total_failed == 0)
        term_puts("1 0\n");
    else
        term_puts("0 1\n");

    /* Notify root and delete our thread.  Blocking send: the exit code
     * must not be silently dropped. */
    const L4_thread_id pager = __utcb.t_pager;
    if (pager != L4_NILTHREAD)
    {
        L4_set_msg_tag((L4_msg_tag_t){
            .u = 1, .t = 0, .flags = 0, .label = ROOT_EXIT_NOTIFY});
        L4_load_mr(1, (unsigned)(total_failed > 0 ? 1 : 0));
        L4_thread_id from;
        L4_ipc(pager, L4_NILTHREAD, L4_timeouts(L4_never, L4_zero_time), &from);
    }
    L4_thread_control(L4_my_global_id(), L4_NILTHREAD, (L4_thread_id)-1,
                      (L4_thread_id)-1, (void *)-1);
    while (1)
        ;
}

/* Program entry point, same ABI as bsh: SP points at {utcb, got}. */
__attribute__((naked)) void _start(void)
{
    asm volatile("pop {r0, r1}\n\t"
                 "movs r9, r1\n\t"
                 "movs r2, #0\n\t"
                 "movs lr, r2\n\t"
                 "bl %c[main]\n\t"
                 :
                 : [main] ""(driver_main));
}
