#ifndef BRADYPOS_BLOCK_H
#define BRADYPOS_BLOCK_H

/* Block device IPC protocol, served by the SD card driver
 * (usr/sdcard/sdcard.c) under the service name "sd0".
 *
 * All messages are synchronous request/reply IPC. The tag's label
 * field selects the operation (enum block_ops) and the reply (enum
 * block_answer_ops); tag.u counts the untyped words and tag.t the
 * typed (string item) words that follow MR0.
 *
 * BLOCK_GET_INFO: tag.u=0, tag.t=0, no further MRs.
 * Reply: BLOCK_GET_INFO_RET, tag.u=4, tag.t=0
 *   MR1: block_size    (bytes per block, always 512)
 *   MR2: block_count   (number of blocks; 0 when no card is present)
 *   MR3: capacity_hi   (high 32 bits of the byte capacity)
 *   MR4: capacity_lo   (low 32 bits of the byte capacity)
 *
 * BLOCK_READ: tag.u=1, tag.t=2
 *   MR1: block_number  (0-based, must be < block_count)
 *   MR2-3: string item describing the client's data buffer. Its
 *          length field must be at least one block (512 bytes);
 *          smaller buffers are rejected with EINVAL. The bytes it
 *          points at are ignored. The client must have posted a
 *          matching string-item acceptor (BR0/BR1-2) so the reply
 *          data is copied into its buffer. Buffers larger than one
 *          block (512 bytes) are rejected by the kernel.
 * Reply: BLOCK_READ_RET, tag.u=1
 *   MR1: status (0=success, otherwise an errno value)
 *   On success only, tag.t=2 and MR2-3 hold a string item with the
 *   512 bytes of block data, copied into the client's posted
 *   acceptor buffer. On error tag.t=0 and no data is transferred.
 *
 * Any malformed request is answered with BLOCK_ERROR, tag.u=1,
 * MR1: errno.
 */

enum block_ops
{
    BLOCK_GET_INFO, /* Get block size and card capacity */
    BLOCK_READ,     /* Read one block */
};

enum block_get_info_args
{
    BLOCK_GET_INFO_OP,
};

enum block_read_args
{
    BLOCK_READ_OP,
    BLOCK_READ_BLOCK, /* MR1: block number */
    BLOCK_READ_BUF,   /* MR2-3: string item, client data buffer */
};

enum block_answer_ops
{
    BLOCK_ERROR,
    BLOCK_GET_INFO_RET,
    BLOCK_READ_RET,
};

enum block_get_info_ret_args
{
    BLOCK_GET_INFO_RET_OP,
    BLOCK_GET_INFO_RET_BLOCK_SIZE,  /* MR1: bytes per block */
    BLOCK_GET_INFO_RET_BLOCK_COUNT, /* MR2: number of blocks */
    BLOCK_GET_INFO_RET_CAPACITY_HI, /* MR3: byte capacity, high word */
    BLOCK_GET_INFO_RET_CAPACITY_LO, /* MR4: byte capacity, low word */
};

enum block_read_ret_args
{
    BLOCK_READ_RET_OP,
    BLOCK_READ_RET_STATUS, /* MR1: 0=success, else errno */
    BLOCK_READ_RET_STR,    /* MR2-3: string item, block data (success only) */
};

enum block_error_args
{
    BLOCK_ERROR_OP,
    BLOCK_ERROR_ERRNO,
};

#endif
