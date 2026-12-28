#ifndef BRADYPOS_TERM_H
#define BRADYPOS_TERM_H

#include <l4/schedule.h>
#include <stdbool.h>

enum term_ops
{
    TERM_READ,
    TERM_WRITE,
};

enum term_io_flags
{
    TERM_BLOCK,
};

enum term_read_args
{
    TERM_READ_OP,
    TERM_READ_FLAGS,
    TERM_READ_SIZE,
};

enum term_write_args
{
    TERM_WRITE_OP,
    TERM_WRITE_FLAGS,
    TERM_WRITE_BUF,
};

enum term_answer_ops
{
    TERM_ERROR,
    TERM_READ_RET,
    TERM_WRITE_RET,
};

enum term_read_ret_args
{
    TERM_READ_RET_OP,
    TERM_READ_RET_STR,
};

enum term_write_ret_args
{
    TERM_WRITE_RET_OP,
    TERM_WRITE_RET_SIZE,
};

/* Client-side retry budget for TERM_WRITE (policy, not wire protocol).
 *
 * The term server's TX path is deliberately non-blocking: it fills the HW
 * TX FIFO once and replies with the count actually written, which is 0
 * while the FIFO is still full -- i.e. whenever a client emits bytes
 * faster than the baud rate drains them. A 0-byte reply is therefore
 * transient, not an error: clients must L4_yield() (letting the UART
 * drain and other threads run) and retry instead of giving up, because
 * giving up silently drops output.
 *
 * The retry budget is TIME-based, not count-based: L4_yield() only
 * round-robins the scheduler (it does not sleep -- there is no pause
 * state in L4 X.2), so a pure count bound could expire within a single
 * TX-FIFO drain window on a merely busy server and drop output falsely.
 * Clients record L4_system_clock() at the first 0-byte reply and fail
 * loudly once TERM_WRITE_RETRY_WINDOW_TICKS elapse without progress;
 * the count cap remains as a livelock guard (e.g. if the clock itself
 * stops advancing). The counter resets on any progress.
 *
 * The window is deliberately generous against the drain time: the
 * 16-entry pl011 TX FIFO drains in ~1.4ms at 115200 baud, so 32 ticks
 * (~0.3s) is ~200x that -- a busy server makes progress well inside the
 * window, while a wedged server is reported after ~0.3s instead of
 * stalling for seconds. */
#define TERM_WRITE_ZERO_RETRY_LIMIT 32u
#define TERM_WRITE_RETRY_WINDOW_TICKS 32u

/* Helper for client retry loops: returns true when the retry budget is
 * exhausted. `zero_replies` counts consecutive 0-byte replies (reset on
 * progress); `start_ticks` is L4_system_clock().raw sampled at the first
 * 0-byte reply of the current stall. */
static inline bool term_write_retry_exhausted(unsigned zero_replies,
                                              unsigned long start_ticks)
{
    if (zero_replies > TERM_WRITE_ZERO_RETRY_LIMIT)
        return true;
    return (unsigned long)(L4_system_clock().raw - start_ticks) >
           TERM_WRITE_RETRY_WINDOW_TICKS;
}

#endif
