#ifndef BRADYPOS_TERM_H
#define BRADYPOS_TERM_H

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

/* Client-side retry bound for TERM_WRITE (policy, not wire protocol).
 *
 * The term server's TX path is deliberately non-blocking: it fills the HW
 * TX FIFO once and replies with the count actually written, which is 0
 * while the FIFO is still full -- i.e. whenever a client emits bytes
 * faster than the baud rate drains them. A 0-byte reply is therefore
 * transient, not an error: clients must L4_yield() (letting the UART
 * drain and other threads run) and retry instead of giving up, because
 * giving up silently drops output. This constant bounds how many
 * consecutive 0-byte replies a client tolerates before failing loudly;
 * the counter resets on any progress.
 *
 * The bound is deliberately small: one L4_yield() pauses the caller
 * until the next systick tick (kern/systick.c fires every 10ms), and one
 * tick at 115200 baud drains ~115 bytes -- far more than the pl011 TX
 * FIFO -- so a single retry virtually always makes progress. 32
 * consecutive 0-byte replies without any progress mean the server is
 * wedged, not merely busy, and the client fails loudly after at most
 * ~32 ticks (~0.3s) instead of stalling for seconds. */
#define TERM_WRITE_ZERO_RETRY_LIMIT 32u

#endif
