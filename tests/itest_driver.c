/*
 * itest_driver.c — sequential integration-test driver.
 *
 * Instead of spawning all test suites at boot (which requires the sum of
 * all suites' threads to fit in THREAD_MAX_COUNT), this driver is the only
 * init entry. It spawns each suite binary one at a time via the ROOT_SPAWN
 * protocol (usr/root/spawn.c), waits for the suite to finish (ROOT_EXIT_NOTIFY
 * forwarded by root), then spawns the next suite.
 *
 * Thread budget becomes: system threads + driver (1) + max suite threads,
 * instead of system threads + sum of all suites' threads. This allows many
 * more tests to be packed into a single distribution image.
 *
 * The driver reports progress via UART using the same protocol as the
 * itest framework, so the host runner (tests/emulator/run-integration-tests.ts)
 * can parse the output.
 *
 * Suite list is hardcoded below. Suites must be present in the romfs at
 * /bin/<name> and must have been built with the itest framework (which
 * sends ROOT_EXIT_NOTIFY after ITEST-DONE).
 */

#include <l4/ipc.h>
#include <l4/thread.h>
#include <l4/utcb.h>
#include <root.h>
#include <stddef.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Minimal UART output (same registers as the itest framework)         */
/* ------------------------------------------------------------------ */

#define UART0_BASE 0x40034000u
#define UART_DR 0x00u
#define UART_FR 0x18u
#define UART_FR_TXFF (1u << 5)

static void uart_putc(char c)
{
    volatile unsigned int *const fr =
        (volatile unsigned int *)(UART0_BASE + UART_FR);
    volatile unsigned int *const dr =
        (volatile unsigned int *)(UART0_BASE + UART_DR);
    while (*fr & UART_FR_TXFF)
        ;
    *dr = (unsigned int)c;
}

static void uart_puts(const char *s)
{
    while (*s)
        uart_putc(*s++);
}

/* ------------------------------------------------------------------ */
/* Driver logic                                                        */
/* ------------------------------------------------------------------ */

/* Suites to run, in order. Each must exist at /bin/<name> in the romfs. */
static const char *const suites[] = {
    "itest_thread", "itest_ipc",    "itest_alarm", "itest_payctl",
    "itest_pshint", "itest_pgrant", "itest_pctrl", "itest_presvd",
    "itest_pcomp",  "itest_libc",
};

#define NUM_SUITES (sizeof(suites) / sizeof(suites[0]))

extern L4_utcb_t __utcb;

/* Spawn a suite by name via ROOT_SPAWN and wait for it to exit.
 * Returns the suite's exit code, or -1 on spawn failure. */
static int run_suite(const char *name)
{
    const L4_thread_id root = __utcb.t_pager;

    /* Build path: "bin/<name>" */
    char path[64];
    memcpy(path, "bin/", 4);
    const size_t name_len = strlen(name);
    memcpy(path + 4, name, name_len + 1); /* include NUL */
    const size_t path_len = 4 + name_len;

    /* Send ROOT_SPAWN with path as untyped words */
    const unsigned num_words =
        (path_len + sizeof(unsigned) - 1) / sizeof(unsigned);
    L4_msg_tag_t tag = {
        .u = num_words, .t = 0, .flags = 0, .label = ROOT_SPAWN};
    L4_load_mr(0, tag.raw);

    char path_buf[64];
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

    unsigned exit_code = 0;
    if (exit_tag.u >= 1)
    {
        L4_store_mr(1, &exit_code);
    }
    return (int)exit_code;
}

static void driver_main(void)
{
    uart_puts("\nITEST-CASES itest_driver sequential_run\n");

    int total_failed = 0;
    for (unsigned i = 0; i < NUM_SUITES; ++i)
    {
        uart_puts("TEST itest_driver.spawn_");
        uart_puts(suites[i]);
        uart_puts(" ");

        const int code = run_suite(suites[i]);
        if (code < 0)
        {
            uart_puts("FAIL spawn-error\n");
            ++total_failed;
        }
        else if (code > 0)
        {
            uart_puts("FAIL suite-reported-failures\n");
            ++total_failed;
        }
        else
        {
            uart_puts("PASS\n");
        }
    }

    uart_puts("ITEST-DONE itest_driver ");
    if (total_failed == 0)
        uart_puts("1 0\n");
    else
        uart_puts("0 1\n");

    /* Notify root and delete our thread */
    const L4_thread_id pager = __utcb.t_pager;
    if (pager != L4_NILTHREAD)
    {
        L4_set_msg_tag((L4_msg_tag_t){
            .u = 1, .t = 0, .flags = 0, .label = ROOT_EXIT_NOTIFY});
        L4_load_mr(1, (unsigned)(total_failed > 0 ? 1 : 0));
        L4_thread_id from;
        L4_ipc(pager, L4_NILTHREAD, L4_timeouts(L4_zero_time, L4_zero_time),
               &from);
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
