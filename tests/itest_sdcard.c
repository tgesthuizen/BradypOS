/*
 * itest_sdcard.c — integration test for the SD card block device driver
 * (usr/sdcard), which registers the block device service "sd0" with root
 * after initializing the card over the SPI driver's "spi0" service.
 *
 * Verifies the block-device IPC contract (include/block.h):
 * - service_registered: SERV_GET "sd0" on root returns a non-nil thread
 *                       id (the driver registered its service).
 * - get_info:           BLOCK_GET_INFO returns block_size == 512 and
 *                       block_count > 0, with a non-zero capacity.
 * - read_first_block:   BLOCK_READ of block 0 returns status 0 (success)
 *                       and the transferred buffer carries the MBR boot
 *                       signature 0x55AA at bytes 510..511.
 *
 * IPC notes (kernel string-item semantics, kern/syscall/ipc.c
 * copy_payload): a string item in a message is copied by the kernel from
 * the sender's buffer into a receive buffer the RECEIVER posted in its
 * buffer registers (br[1..]) along with a string-item acceptor in br[0];
 * without a matching posted receive item the IPC fails with
 * message_overflow. BradypOS is single-address-space, but the kernel
 * still rewrites the delivered descriptor's ptr to the receiver's own
 * posted buffer, so block data reaches this test only via a string item
 * in the BLOCK_READ_RET reply, copied into the receive window posted
 * below before the call. The request's string item therefore serves as
 * the buffer-capability handshake: its length field (512) survives
 * delivery and tells the driver how large the client's buffer is.
 *
 * Image requirements: this suite needs the pl011 (term), spi and sdcard
 * drivers in the image -- none of the current tests/dist/ YAML specs
 * ship spi/sdcard together with the sequential test driver, so the suite
 * is compiled everywhere (tests/CMakeLists.txt) but only runs in images
 * that explicitly include the drivers (plus emulator/hardware SPI and SD
 * card support). Without the driver the cases FAIL (bounded wait), they
 * cannot hang the sequential driver.
 */

#include "itest.h"
#include <l4/ipc.h>
#include <l4/schedule.h>
#include <l4/thread.h>
#include <l4/utcb.h>
#include <service.h>
#include <stddef.h>
#include <string.h>

/* ------------------------------------------------------------------------- */
/* Block device protocol (include/block.h)                                   */
/* ------------------------------------------------------------------------- */

/* include/block.h is added together with the sdcard driver. Pick it up
 * automatically once it exists so both sides always share the same label
 * values; until then mirror the documented contract locally so this suite
 * still compiles. The fallback numbering follows the pattern of
 * include/service.h, include/spi.h and include/term.h: request ops
 * enumerate from 0, reply ops start with an error label at 0. */
#if defined(__has_include)
#if __has_include(<block.h>)
#include <block.h>
#define ITEST_SDCARD_HAVE_BLOCK_H 1
#endif
#endif

#ifndef ITEST_SDCARD_HAVE_BLOCK_H
enum block_ops
{
    BLOCK_GET_INFO, /* 0: tag.u=0, tag.t=0 */
    BLOCK_READ,     /* 1: tag.u=1, tag.t=2 */
};

enum block_answer_ops
{
    BLOCK_ERROR,        /* 0 */
    BLOCK_GET_INFO_RET, /* 1: tag.u=4 */
    BLOCK_READ_RET,     /* 2: tag.u=1 (+ string item with the block data) */
};
#endif

/* MR indices of the block protocol. The contract pins these numbers; the
 * local names keep the IPC code below readable regardless of how
 * include/block.h names its argument enums. */
enum
{
    /* BLOCK_GET_INFO_RET reply (tag.u=4) */
    BLOCK_MR_INFO_BLOCK_SIZE = 1,  /* MR1: block size in bytes (512) */
    BLOCK_MR_INFO_BLOCK_COUNT = 2, /* MR2: number of blocks */
    BLOCK_MR_INFO_CAPACITY_HI = 3, /* MR3: capacity in bytes, high word */
    BLOCK_MR_INFO_CAPACITY_LO = 4, /* MR4: capacity in bytes, low word */
    /* BLOCK_READ request (tag.u=1, tag.t=2) */
    BLOCK_MR_READ_BLOCK_NUMBER = 1, /* MR1: block number */
    BLOCK_MR_READ_BUFFER = 2,       /* MR2..3: string item, 512-byte buffer */
    /* BLOCK_READ_RET reply (tag.u=1) */
    BLOCK_MR_READ_RET_STATUS = 1, /* MR1: status, 0 = success */
};

#define SD_BLOCK_SIZE 512u
/* MBR boot signature at bytes 510..511 of block 0. */
#define MBR_SIGNATURE_BYTE_510 0x55u
#define MBR_SIGNATURE_BYTE_511 0xAAu

/* ------------------------------------------------------------------------- */
/* Service discovery                                                         */
/* ------------------------------------------------------------------------- */

/* Root's well-known thread id -- the same constant the itest framework
 * uses for its own SERV_GET (framework/itest.c). */
#define SD_ROOT_THREAD L4_global_id(L4_USER_THREAD_START, 1)

/* Bounded wait for the "sd0" service, in systick ticks (the systick
 * fires every 10 ms, kern/systick.c: ~100 ticks/s). SD card
 * initialization over SPI can take a second or more on real hardware
 * (ACMD41 polling loop), so 500 ticks ~= 5 s is generous; the bound
 * guarantees a missing/broken driver FAILs the cases instead of hanging
 * the sequential test driver forever. */
#define SD_SERVICE_WAIT_TICKS 500ul

static L4_thread_id sd0_tid;
static bool sd0_gave_up;

/* Single SERV_GET roundtrip for a 4-character service name; returns
 * L4_NILTHREAD if the service is not registered (yet). */
static L4_thread_id fetch_service(const char name[4])
{
    union
    {
        char c[4];
        unsigned u;
    } v;
    memcpy(&v.c, name, sizeof(v.c));
    L4_load_mr(
        SERV_GET_OP,
        (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = SERV_GET}.raw);
    L4_load_mr(SERV_GET_NAME, v.u);
    L4_thread_id from;
    const L4_msg_tag_t tag = L4_ipc(SD_ROOT_THREAD, SD_ROOT_THREAD,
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

/* Returns the "sd0" thread id, polling root until the service shows up
 * or the bounded wait elapses. The result is cached: after a success all
 * later calls return immediately, after a timeout all later calls fail
 * fast (a driver that did not register within the bound is not going to
 * appear mid-suite). */
static L4_thread_id wait_for_sd0(void)
{
    static const char name[4] = {'s', 'd', '0', '\0'};
    if (sd0_tid != L4_NILTHREAD || sd0_gave_up)
    {
        return sd0_tid;
    }
    const unsigned long deadline = itest_clock() + SD_SERVICE_WAIT_TICKS;
    while ((long)(deadline - itest_clock()) > 0)
    {
        sd0_tid = fetch_service(name);
        if (sd0_tid != L4_NILTHREAD)
        {
            return sd0_tid;
        }
        /* Yield so the sdcard driver gets scheduled (the scheduler is
         * cooperative) and the systick interrupt can advance the clock. */
        L4_yield();
    }
    sd0_gave_up = true;
    return L4_NILTHREAD;
}

/* ------------------------------------------------------------------------- */
/* Test cases                                                                */
/* ------------------------------------------------------------------------- */

static void case_service_registered(void)
{
    const L4_thread_id tid = wait_for_sd0();
    ITEST_CHECK_MSG(tid != L4_NILTHREAD,
                    "SERV_GET \"sd0\" returned nil (driver not registered)");
}

static void case_get_info(void)
{
    const L4_thread_id sd0 = wait_for_sd0();
    ITEST_CHECK_MSG(sd0 != L4_NILTHREAD, "sd0 service not available");
    if (sd0 == L4_NILTHREAD)
    {
        return;
    }

    /* BLOCK_GET_INFO: no payload words (tag.u=0, tag.t=0). */
    L4_load_mr(
        0, (L4_msg_tag_t){.u = 0, .t = 0, .flags = 0, .label = BLOCK_GET_INFO}
               .raw);
    L4_thread_id from;
    const L4_msg_tag_t tag =
        L4_ipc(sd0, sd0, L4_timeouts(L4_never, L4_never), &from);
    ITEST_CHECK_MSG(!L4_ipc_failed(tag), "BLOCK_GET_INFO ipc failed");
    if (L4_ipc_failed(tag))
    {
        return;
    }
    ITEST_CHECK_MSG(tag.label == BLOCK_GET_INFO_RET,
                    "wrong reply label for BLOCK_GET_INFO");
    /* The contract pins tag.u=4 (block_size, block_count, capacity_hi,
     * capacity_lo); accept more words but never fewer. */
    ITEST_CHECK_MSG(tag.u >= 4, "BLOCK_GET_INFO_RET too few untyped words");
    if (tag.label != BLOCK_GET_INFO_RET || tag.u < 4)
    {
        return;
    }

    unsigned block_size, block_count, capacity_hi, capacity_lo;
    L4_store_mr(BLOCK_MR_INFO_BLOCK_SIZE, &block_size);
    L4_store_mr(BLOCK_MR_INFO_BLOCK_COUNT, &block_count);
    L4_store_mr(BLOCK_MR_INFO_CAPACITY_HI, &capacity_hi);
    L4_store_mr(BLOCK_MR_INFO_CAPACITY_LO, &capacity_lo);

    ITEST_CHECK_MSG(block_size == SD_BLOCK_SIZE, "block size is not 512");
    ITEST_CHECK_MSG(block_count > 0, "block count is zero");
    ITEST_CHECK_MSG(capacity_hi != 0 || capacity_lo != 0, "capacity is zero");
}

/* Receive buffer for the block data of case_read_first_block. Static
 * (no malloc in this userspace); the kernel copies the replied string
 * item into it via the posted receive window. */
static unsigned char block_buf[SD_BLOCK_SIZE];

static void case_read_first_block(void)
{
    const L4_thread_id sd0 = wait_for_sd0();
    ITEST_CHECK_MSG(sd0 != L4_NILTHREAD, "sd0 service not available");
    if (sd0 == L4_NILTHREAD)
    {
        return;
    }

    /* Start from a known state: if the driver reported success but
     * delivered no data, the signature check below must fail on zeros
     * rather than pass on stale buffer contents. */
    memset(block_buf, 0, sizeof(block_buf));

    /* Post a string-item acceptor plus a 512-byte receive window so the
     * kernel can copy the block data into block_buf when the driver
     * replies with a string item (see the header comment). Harmless if
     * the reply carries no string item. */
    L4_load_br(0, L4_string_items_acceptor.raw);
    const struct L4_simple_string_item rcv_item = {.c = 0,
                                                   .type =
                                                       L4_data_type_string_item,
                                                   .compound = 0,
                                                   .length = sizeof(block_buf),
                                                   .ptr = (unsigned)block_buf};
    L4_load_br_string_item(1, &rcv_item);

    /* BLOCK_READ request: MR1 = block number, MR2..3 = string item
     * describing the 512-byte buffer (tag.u=1, tag.t=2). The driver
     * needs a matching posted receive window of its own, otherwise the
     * kernel rejects this send with message_overflow. */
    L4_load_mr(
        0, (L4_msg_tag_t){.u = 1, .t = 2, .flags = 0, .label = BLOCK_READ}.raw);
    L4_load_mr(BLOCK_MR_READ_BLOCK_NUMBER, 0u); /* block 0: MBR */
    const struct L4_simple_string_item snd_item = {.c = 0,
                                                   .type =
                                                       L4_data_type_string_item,
                                                   .compound = 0,
                                                   .length = sizeof(block_buf),
                                                   .ptr = (unsigned)block_buf};
    L4_load_string_item(BLOCK_MR_READ_BUFFER, &snd_item);

    L4_thread_id from;
    const L4_msg_tag_t tag =
        L4_ipc(sd0, sd0, L4_timeouts(L4_never, L4_never), &from);
    ITEST_CHECK_MSG(!L4_ipc_failed(tag), "BLOCK_READ ipc failed");
    if (L4_ipc_failed(tag))
    {
        return;
    }
    ITEST_CHECK_MSG(tag.label == BLOCK_READ_RET,
                    "wrong reply label for BLOCK_READ");
    ITEST_CHECK_MSG(tag.u >= 1, "BLOCK_READ_RET missing status word");
    if (tag.label != BLOCK_READ_RET || tag.u < 1)
    {
        return;
    }

    unsigned status;
    L4_store_mr(BLOCK_MR_READ_RET_STATUS, &status);
    ITEST_CHECK_MSG(status == 0, "BLOCK_READ returned non-zero status");

    /* MBR boot signature 0x55AA at bytes 510..511 of block 0. */
    ITEST_CHECK_MSG(block_buf[510] == MBR_SIGNATURE_BYTE_510 &&
                        block_buf[511] == MBR_SIGNATURE_BYTE_511,
                    "MBR signature 0x55AA not found at bytes 510..511");
}

/* ------------------------------------------------------------------------- */
/* Suite entry point                                                         */
/* ------------------------------------------------------------------------- */

void itest_suite_main(void)
{
    static const struct itest_case cases[] = {
        {"service_registered", case_service_registered},
        {"get_info", case_get_info},
        {"read_first_block", case_read_first_block},
    };
    itest_run("itest_sdcard", cases, sizeof(cases) / sizeof(cases[0]));
}
