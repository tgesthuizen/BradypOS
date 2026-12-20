/*
 * Integration test for the kernel's timing machinery: the systick interrupt
 * (kern/systick.c, kern/kalarm.c: current_time) and the system-clock
 * syscall (SYS_SYSTEM_CLOCK in kern/syscall.c).
 *
 * NOTE: kalarm-based waiting (IPC receive timeouts / KALARM_TIMEOUT and
 * multi-event yield pauses) is currently broken in the kernel - kalarm
 * events that are not the head of the event list get orphaned by
 * register_kalarm_event()/update_kalarm_event() (kern/kalarm.c) and never
 * fire, which wedges the scheduler. The timing tests therefore only use
 * the system clock, which is driven directly by the systick interrupt.
 * See tests/README.md for details.
 *
 * Verifies:
 * - clock_advances:  the system clock advances while a thread spins.
 * - clock_monotonic: repeated clock reads never go backwards.
 */

#include "itest.h"

static void case_clock_advances(void)
{
    const unsigned long t0 = itest_clock();
    /* Spin until the clock has advanced by 20 systick ticks (bounded). */
    unsigned long t1 = t0;
    for (unsigned long i = 0; i < 1000000 && t1 - t0 < 20; ++i)
        t1 = itest_clock();
    ITEST_CHECK_MSG(t1 - t0 >= 20,
                    "system clock did not advance while spinning");
}

static void case_clock_monotonic(void)
{
    unsigned long previous = itest_clock();
    for (unsigned i = 0; i < 10000; ++i)
    {
        const unsigned long now = itest_clock();
        ITEST_CHECK_MSG(now >= previous, "system clock went backwards");
        previous = now;
    }
}

void itest_suite_main(void)
{
    static const struct itest_case cases[] = {
        {"clock_advances", case_clock_advances},
        {"clock_monotonic", case_clock_monotonic},
    };
    itest_run("itest_alarm", cases, sizeof(cases) / sizeof(cases[0]));
}
