#include <errno.h>
#include <l4/ipc.h>
#include <l4/schedule.h>
#include <l4/utcb.h>
#include <block.h>
#include <service.h>
#include <spi.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* SD card block device driver.
 *
 * Talks to an SD card over the "spi0" service (usr/spi/spi.c) using
 * the IPC protocol in include/spi.h, and exposes the card as a block
 * device under the service name "sd0" using the protocol in
 * include/block.h.
 *
 * The card is driven in SPI mode per the SD physical layer
 * simplified specification
 * chapter 7: initialization at 400 kHz (CMD0, CMD8, ACMD41, CMD58,
 * CMD16, CMD9), then data transfers at 25 MHz. Only block reads
 * (CMD17, READ_SINGLE_BLOCK) are implemented. Both CSD v1.0 (SDSC,
 * byte addressed) and CSD v2.0 (SDHC/SDXC, block addressed) cards
 * are supported.
 *
 * Every SPI bus access is an IPC round trip to the SPI driver, so
 * all polling loops below are bounded in iterations; the bounds
 * double as wall-clock timeouts. */

enum
{
    /* Size of the IPC buffer posted as the string-item acceptor for
     * client requests; the kernel rejects string items larger than
     * the posted acceptor length. Matches the SD block size and the
     * SPI driver's IPC buffer size, which also limits every SPI
     * transfer to 512 bytes. */
    IPC_BUFFER_SIZE = 512,

    SD_BLOCK_SIZE = 512,

    /* SPI clock frequencies. The spec mandates 100-400 kHz until the
     * card is initialized; 25 MHz is the mandatory maximum operating
     * frequency afterwards. */
    /* SPI clock frequencies. The spec mandates 100-400 kHz until the
     * card is initialized; 25 MHz is the mandatory maximum operating
     * frequency afterwards.
     *
     * Both rates are deliberately set to 200 kHz, well below the spec
     * maximums. The RP2040 PL022 TX/RX FIFOs are only 8 entries deep
     * (datasheet §4.4). The SPI driver is interrupt-driven: each IRQ
     * delivery (kernel ISR + PendSV + context switch + driver wakeup)
     * has a latency of tens of microseconds. The RX FIFO must not
     * fill within that latency or bytes are irrecoverably lost
     * (overrun). At 200 kHz one byte takes 40us -- 8 bytes take
     * 320us, which init transfers have shown to be sufficient.
     * Higher data rates overflow the FIFO; the rate can be raised
     * once the driver gains DMA support. */
    SD_SPI_INIT_HZ = 200000,
    SD_SPI_DATA_HZ = 200000,

    /* Bounds for the polling loops (each iteration is one IPC round
     * trip to the SPI driver). */
    SD_READY_RETRIES = 4096,   /* wait for MISO high after CS assert */
    SD_R1_RETRIES = 32,        /* command response (NCR is 1-8 bytes) */
    SD_TOKEN_RETRIES = 100000, /* data start token after CMD9/CMD17 */
    SD_CMD0_RETRIES = 16,      /* CMD0 until the card reports idle */
    SD_CMD8_RETRIES = 4,       /* CMD8 echo verification */
    SD_ACMD41_RETRIES = 10000, /* ACMD41 until init completes; spans
                                * well over the 1 s power-up time the
                                * spec allows a card */
    SD_READ_RETRIES = 3,       /* whole-transaction retries for reads */
    SD_INIT_RETRIES = 3,       /* whole-init attempts at startup */

    /* CRC field for commands whose CRC is not checked (everything
     * except CMD0 and CMD8; SPI mode defaults to CRC off). */
    SD_CRC_DONT_CARE = 0x01,
};

/* SD commands used by this driver (SPI mode command index). */
enum sd_cmd_index
{
    SD_CMD0 = 0,   /* GO_IDLE_STATE: reset, enter SPI mode */
    SD_CMD8 = 8,   /* SEND_IF_COND: verify voltage, check pattern */
    SD_CMD9 = 9,   /* SEND_CSD: read card specific data */
    SD_CMD16 = 16, /* SET_BLOCKLEN (SDSC cards only) */
    SD_CMD17 = 17, /* READ_SINGLE_BLOCK */
    SD_CMD41 = 41, /* SD_SEND_OP_COND (application specific) */
    SD_CMD55 = 55, /* APP_CMD: prefix for application specific commands */
    SD_CMD58 = 58, /* READ_OCR */
};

/* R1 response bits. */
enum sd_r1_bits
{
    SD_R1_IDLE = 0x01,         /* card is in idle state */
    SD_R1_ILLEGAL_CMD = 0x04,  /* illegal command detected */
};

/* Data tokens on the MISO line during a read data phase. */
enum sd_data_tokens
{
    SD_TOKEN_START_BLOCK = 0xFE, /* start of a data block */
};

/* ----- driver state ----- */

extern L4_utcb_t __utcb;

static L4_thread_id spi_service;

static bool sd_card_present;   /* card initialized successfully */
static bool sd_high_capacity;  /* CCS: block addressed (SDHC/SDXC) */
static uint32_t sd_block_count; /* capacity in 512-byte blocks */
static uint64_t sd_capacity;    /* capacity in bytes */

/* IPC buffer: receive window for the string items of client
 * requests. The received bytes are never interpreted; the buffer
 * only exists so the kernel can copy them somewhere. */
static unsigned char ipc_buffer[IPC_BUFFER_SIZE];

/* Scratch buffers for the SD protocol. All static: the task stack
 * is only 512 bytes (see data.s). */
static uint8_t sd_byte_buf;            /* single-byte transfers */
static uint8_t sd_init_buf[16];        /* initial 128 clock cycles */
static uint8_t sd_crc_buf[2];          /* discarded block CRC */
static uint8_t sd_csd_buf[18];         /* 16 CSD bytes + 2 CRC bytes */
static uint8_t sd_data[SD_BLOCK_SIZE]; /* block read data */

static void make_ipc_error(int err_no)
{
    L4_load_mr(
        0, (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = BLOCK_ERROR}.raw);
    L4_load_mr(1, err_no);
}

/* ----- SPI service client ----- */

/* Look up the thread id of the service registered under the given
 * 4-character name via the SERV_GET protocol (include/service.h),
 * asking the pager thread (root). Returns L4_NILTHREAD if the
 * service is not registered yet. */
static L4_thread_id fetch_service(const char *name)
{
    const L4_thread_id root_thread = __utcb.t_pager;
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
    const L4_msg_tag_t tag = L4_ipc(root_thread, root_thread,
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

/* Like fetch_service, but yields and retries until the service
 * registers (services are registered asynchronously by their
 * providers). */
static L4_thread_id wait_for_service(const char *name)
{
    L4_thread_id tid = fetch_service(name);
    while (L4_is_nil_thread(tid))
    {
        L4_yield();
        tid = fetch_service(name);
    }
    return tid;
}

/* Full-duplex transfer through the SPI service: buf holds the TX
 * bytes on entry and is overwritten with the RX bytes. The reply
 * string item is accepted into buf itself (the SPI driver answers
 * with exactly the length it was sent), so the transfer is in-place
 * from this driver's point of view as well. len must not exceed
 * IPC_BUFFER_SIZE (the SPI driver clamps larger requests). Returns
 * 0 on success, -1 on IPC error. */
static int spi_transfer(uint8_t *buf, size_t len)
{
    const struct L4_simple_string_item item = {.c = 0,
                                               .type =
                                                   L4_data_type_string_item,
                                               .compound = 0,
                                               .length = len,
                                               .ptr = (unsigned)buf};

    /* Post the acceptor for the reply string item before sending. */
    const L4_acceptor_t acceptor = L4_string_items_acceptor;
    L4_load_br(0, acceptor.raw);
    L4_load_br_string_item(1, &item);

    L4_load_mr(SPI_TRANSFER_OP,
               (L4_msg_tag_t){.u = 0,
                              .t = 2,
                              .flags = 0,
                              .label = SPI_TRANSFER}
                   .raw);
    L4_load_string_item(SPI_TRANSFER_TX_BUF, &item);

    L4_thread_id from;
    const L4_msg_tag_t tag = L4_ipc(spi_service, spi_service,
                                    L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(tag) || tag.label != SPI_TRANSFER_RET)
        return -1;
    return 0;
}

/* Drive the card's chip select through the SPI service:
 * asserted=1 drives CS low (card selected), asserted=0 drives it
 * high (card deselected). Returns 0 on success, -1 on IPC error. */
static int spi_set_cs(int asserted)
{
    /* The reply carries no string items; reset the acceptor so a
     * stale string acceptor from spi_transfer() stays harmless. */
    const L4_acceptor_t acceptor = L4_untyped_words_acceptor;
    L4_load_br(0, acceptor.raw);

    L4_load_mr(SPI_SET_CS_OP,
               (L4_msg_tag_t){.u = 1,
                              .t = 0,
                              .flags = 0,
                              .label = SPI_SET_CS}
                   .raw);
    L4_load_mr(SPI_SET_CS_STATE, asserted ? 1 : 0);

    L4_thread_id from;
    const L4_msg_tag_t tag = L4_ipc(spi_service, spi_service,
                                    L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(tag) || tag.label != SPI_SET_CS_RET)
        return -1;
    return 0;
}

/* Set the SPI clock frequency in Hz. If actual is not NULL it
 * receives the frequency the SPI driver actually achieved (always
 * <= the requested target). Returns 0 on success, -1 on IPC error. */
static int spi_set_speed(uint32_t hz, uint32_t *actual)
{
    const L4_acceptor_t acceptor = L4_untyped_words_acceptor;
    L4_load_br(0, acceptor.raw);

    L4_load_mr(SPI_SET_SPEED_OP,
               (L4_msg_tag_t){.u = 1,
                              .t = 0,
                              .flags = 0,
                              .label = SPI_SET_SPEED}
                   .raw);
    L4_load_mr(SPI_SET_SPEED_HZ, hz);

    L4_thread_id from;
    const L4_msg_tag_t tag = L4_ipc(spi_service, spi_service,
                                    L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(tag) || tag.label != SPI_SET_SPEED_RET)
        return -1;
    if (actual != NULL)
    {
        unsigned achieved;
        L4_store_mr(SPI_SET_SPEED_RET_HZ, &achieved);
        *actual = achieved;
    }
    return 0;
}

/* ----- SD card protocol (SPI mode) ----- */

/* Clock a single byte through the SPI service: tx is shifted out on
 * MOSI and the simultaneously received MISO byte is stored in *rx. */
static int sd_xfer_byte(uint8_t tx, uint8_t *rx)
{
    sd_byte_buf = tx;
    if (spi_transfer(&sd_byte_buf, 1) != 0)
        return -1;
    *rx = sd_byte_buf;
    return 0;
}

/* Clock 0xFF bytes until the card drives MISO high (reads 0xFF),
 * i.e. it is ready for the next command. Returns 0 when the card
 * became ready, -1 on timeout or transport error. */
static int sd_wait_ready(void)
{
    for (int i = 0; i < SD_READY_RETRIES; ++i)
    {
        uint8_t b;
        if (sd_xfer_byte(0xFF, &b) != 0)
            return -1;
        if (b == 0xFF)
            return 0;
    }
    return -1;
}

/* Deassert CS and clock one trailing 0xFF byte with CS high, so the
 * card releases MISO and sees a clean CS rising edge. */
static void sd_deselect(void)
{
    (void)spi_set_cs(0);
    uint8_t b;
    (void)sd_xfer_byte(0xFF, &b);
}

/* Assert CS and send a 6-byte command frame, then poll for the R1
 * response byte (a byte with the MSB clear; the card may take up to
 * NCR = 8 byte times to answer). On success CS is left asserted so
 * the caller can clock out additional response bytes (R3/R7) or a
 * data phase; the caller must always finish the transaction with
 * sd_deselect(). Returns the R1 byte or -1 on transport error or
 * response timeout (CS is left asserted in that case too). */
static int sd_cmd_begin(uint8_t cmd, uint32_t arg, uint8_t crc)
{
    if (spi_set_cs(1) != 0)
        return -1;

    /* Best-effort wait for the card to release MISO. Deliberately
     * not fatal: before the first CMD0 the card is still in SD mode
     * and may not drive MISO at all, and busy states are handled by
     * the bounded response/token polls. */
    (void)sd_wait_ready();

    uint8_t frame[6] = {(uint8_t)(0x40 | cmd), (uint8_t)(arg >> 24),
                        (uint8_t)(arg >> 16), (uint8_t)(arg >> 8),
                        (uint8_t)arg,          crc};
    if (spi_transfer(frame, sizeof frame) != 0)
        return -1;

    for (int i = 0; i < SD_R1_RETRIES; ++i)
    {
        uint8_t b;
        if (sd_xfer_byte(0xFF, &b) != 0)
            return -1;
        if ((b & 0x80) == 0)
            return b;
    }
    return -1;
}

/* Send a command that has no data phase and read its response. For
 * R3/R7 responses (CMD58, CMD8) resp4 receives the 4 bytes following
 * R1; pass NULL for plain R1 responses. CS is deasserted before
 * returning. Returns the R1 byte or -1 on error. */
static int sd_command(uint8_t cmd, uint32_t arg, uint8_t crc,
                      uint8_t resp4[4])
{
    int r1 = sd_cmd_begin(cmd, arg, crc);
    if (r1 >= 0 && resp4 != NULL)
    {
        for (int i = 0; i < 4; ++i)
        {
            if (sd_xfer_byte(0xFF, &resp4[i]) != 0)
            {
                r1 = -1;
                break;
            }
        }
    }
    sd_deselect();
    return r1;
}

/* Wait for the data start token (0xFE) that follows the R1 response
 * of a read command (CMD9, CMD17). 0xFF bytes mean the card needs
 * more time, 0x00 bytes mean it is busy; both are polled through.
 * Any other byte is a data error token (its low bits carry the R2
 * error bits) or line garbage and is treated as an error. CS must be
 * asserted. Returns 0 when the token was seen, -1 on timeout or
 * transport error, -2 on a data error token. */
static int sd_wait_token(void)
{
    for (int i = 0; i < SD_TOKEN_RETRIES; ++i)
    {
        uint8_t b;
        if (sd_xfer_byte(0xFF, &b) != 0)
            return -1;
        if (b == SD_TOKEN_START_BLOCK)
            return 0;
        if (b == 0xFF || b == 0x00)
            continue;
        return -2;
    }
    return -1;
}

/* Read the 16-byte CSD register into sd_csd_buf (the 2 trailing CRC
 * bytes are discarded; CRC checking is off in SPI mode). Returns 0
 * on success, -1 on error. */
static int sd_read_csd(void)
{
    const int r1 = sd_cmd_begin(SD_CMD9, 0, SD_CRC_DONT_CARE);
    if (r1 != 0)
    {
        sd_deselect();
        return -1;
    }

    int ret = -1;
    if (sd_wait_token() == 0)
    {
        memset(sd_csd_buf, 0xFF, sizeof sd_csd_buf);
        if (spi_transfer(sd_csd_buf, sizeof sd_csd_buf) == 0)
            ret = 0;
    }
    sd_deselect();
    return ret;
}

/* Parse the CSD in sd_csd_buf and set sd_capacity (bytes) and
 * sd_block_count (512-byte blocks). Handles CSD v1.0 (SDSC) and
 * v2.0 (SDHC/SDXC); returns 0 on success, -1 on a reserved CSD
 * structure version or a zero capacity. */
static int sd_parse_csd(void)
{
    const uint8_t *csd = sd_csd_buf;
    const unsigned structure = csd[0] >> 6; /* CSD_STRUCTURE [127:126] */
    uint64_t capacity;

    if (structure == 0)
    {
        /* CSD v1.0 (standard capacity):
         *   BLOCKNR   = (C_SIZE + 1) * 2^(C_SIZE_MULT + 2)
         *   BLOCK_LEN = 2^READ_BL_LEN
         *   capacity  = BLOCKNR * BLOCK_LEN */
        const unsigned read_bl_len = 1u << (csd[5] & 0x0f); /* [83:80] */
        const uint32_t c_size = ((uint32_t)(csd[6] & 0x03) << 10) |
                                ((uint32_t)csd[7] << 2) |
                                ((uint32_t)csd[8] >> 6); /* [73:62] */
        const unsigned c_size_mult =
            ((csd[9] & 0x03) << 1) | ((csd[10] & 0x80) >> 7); /* [49:47] */
        const uint32_t blocknr = (c_size + 1) << (c_size_mult + 2);
        capacity = (uint64_t)blocknr * read_bl_len;
    }
    else if (structure == 1)
    {
        /* CSD v2.0 (high capacity): the card is addressed in
         * 512-byte blocks and
         *   capacity = (C_SIZE + 1) * 512 KB, C_SIZE is [69:48]. */
        const uint32_t c_size = ((uint32_t)(csd[7] & 0x3f) << 16) |
                                ((uint32_t)csd[8] << 8) |
                                (uint32_t)csd[9];
        capacity = ((uint64_t)c_size + 1) * 512u * 1024u;
    }
    else
    {
        return -1; /* reserved CSD structure version */
    }

    if (capacity == 0)
        return -1;

    sd_capacity = capacity;
    const uint64_t blocks = capacity / SD_BLOCK_SIZE;
    /* A 2 TB SDXC card has exactly 2^32 blocks, which does not fit
     * in the 32-bit block_count word; clamp and let clients use the
     * 64-bit byte capacity instead. */
    sd_block_count =
        blocks > 0xffffffffu ? 0xffffffffu : (uint32_t)blocks;
    return 0;
}

/* Run the SPI-mode initialization sequence (spec chapter 7.2.1) and
 * read the card capacity from the CSD. On success sd_high_capacity,
 * sd_block_count and sd_capacity are set and 0 is returned; -1 is
 * returned on any failure. */
static int sd_init_card(void)
{
    uint8_t resp4[4];
    int r1;

    /* 1. Initialization must run at 100-400 kHz. */
    if (spi_set_speed(SD_SPI_INIT_HZ, NULL) != 0)
        return -1;

    /* 2. With CS deasserted, send at least 74 clock cycles (16 bytes
     * = 128 cycles here) so the card synchronizes its SPI logic. */
    (void)spi_set_cs(0);
    memset(sd_init_buf, 0xFF, sizeof sd_init_buf);
    if (spi_transfer(sd_init_buf, sizeof sd_init_buf) != 0)
        return -1;

    /* 3. CMD0 (GO_IDLE_STATE) with CS asserted puts the card into
     * SPI mode and into the idle state; retry until it answers with
     * R1 = 0x01. CMD0 is received while the card is still in SD
     * mode, so its CRC is checked: 0x95. */
    r1 = -1;
    for (int i = 0; i < SD_CMD0_RETRIES; ++i)
    {
        r1 = sd_command(SD_CMD0, 0, 0x95, NULL);
        if (r1 == SD_R1_IDLE)
            break;
    }
    if (r1 != SD_R1_IDLE)
        return -1;

    /* 4. CMD8 (SEND_IF_COND): verify that the card supports our
     * voltage range (VHS=1: 2.7-3.6 V) and check the echoed check
     * pattern. Cards answering with the illegal-command bit are
     * legacy v1.x cards that do not know CMD8; every other failure
     * is retried as recommended by the spec. CMD8's CRC is always
     * checked: 0x87. */
    bool v2_card = false;
    bool cmd8_done = false;
    for (int i = 0; i < SD_CMD8_RETRIES && !cmd8_done; ++i)
    {
        r1 = sd_command(SD_CMD8, 0x000001AA, 0x87, resp4);
        if (r1 < 0)
            continue; /* transport error: retry */
        if (r1 & SD_R1_ILLEGAL_CMD)
        {
            cmd8_done = true; /* legacy card: no CMD8, no HCS/CCS */
        }
        else if (r1 == SD_R1_IDLE && resp4[2] == 0x01 &&
                 resp4[3] == 0xAA)
        {
            v2_card = true;
            cmd8_done = true;
        }
        /* Otherwise (echo mismatch or unexpected R1 bits): retry. */
    }
    if (!cmd8_done)
        return -1;

    /* 5. ACMD41 (SD_SEND_OP_COND): poll until the card leaves the
     * idle state. HCS (argument bit 30) tells v2 cards that the host
     * supports high capacity; legacy cards ignore it. Every ACMD41
     * must be prefixed with CMD55 (APP_CMD). */
    const uint32_t acmd41_arg = v2_card ? 0x40000000u : 0;
    bool initialized = false;
    for (int i = 0; i < SD_ACMD41_RETRIES; ++i)
    {
        r1 = sd_command(SD_CMD55, 0, SD_CRC_DONT_CARE, NULL);
        if (r1 < 0)
            continue;
        if (r1 & SD_R1_ILLEGAL_CMD)
            return -1; /* not an SD memory card (e.g. MMC) */
        r1 = sd_command(SD_CMD41, acmd41_arg, SD_CRC_DONT_CARE, NULL);
        if (r1 == 0)
        {
            initialized = true;
            break;
        }
        if (r1 < 0)
            continue;
        if (r1 & SD_R1_ILLEGAL_CMD)
            return -1;
        /* Still idle: keep polling. */
    }
    if (!initialized)
        return -1;

    /* 6. CMD58 (READ_OCR): check the voltage range and read CCS.
     * resp4 holds OCR[31:24], [23:16], [15:8], [7:0]. The card must
     * support at least one voltage in the 2.7-3.6 V range (OCR bits
     * 15-23) for us to proceed. CCS (OCR bit 30) is only valid on
     * cards that accepted CMD8. */
    r1 = sd_command(SD_CMD58, 0, SD_CRC_DONT_CARE, resp4);
    if (r1 != 0)
        return -1;
    if (resp4[1] == 0 && (resp4[2] & 0x80) == 0)
        return -1;
    sd_high_capacity = v2_card && (resp4[0] & 0x40) != 0;

    /* 7. Standard capacity cards are byte addressed and need their
     * block length set to 512 bytes; high capacity cards are block
     * addressed with a fixed 512-byte block length. */
    if (!sd_high_capacity)
    {
        r1 = sd_command(SD_CMD16, SD_BLOCK_SIZE, SD_CRC_DONT_CARE, NULL);
        if (r1 != 0)
            return -1;
    }

    /* 8. CMD9 (SEND_CSD): read the card specific data register and
     * compute the capacity from it. */
    if (sd_read_csd() != 0 || sd_parse_csd() != 0)
        return -1;

    /* 9. Initialization is complete: raise the clock to 25 MHz for
     * data transfers. */
    if (spi_set_speed(SD_SPI_DATA_HZ, NULL) != 0)
        return -1;

    return 0;
}

/* Make sure the card is initialized. If a previous initialization
 * failed, retry once so that a card inserted after boot is picked
 * up; this makes a request take longer when no card is present. */
static void sd_ensure_card(void)
{
    if (!sd_card_present && sd_init_card() == 0)
        sd_card_present = true;
}

/* Read one 512-byte block into sd_data. High capacity cards are
 * addressed by block number, standard capacity cards by byte
 * address. The whole transaction is retried a few times to ride out
 * transient errors. Returns 0 on success, -1 on failure. */
static int sd_read_block(uint32_t block)
{
    const uint32_t arg =
        sd_high_capacity ? block : block * (uint32_t)SD_BLOCK_SIZE;

    for (int attempt = 0; attempt < SD_READ_RETRIES; ++attempt)
    {
        const int r1 = sd_cmd_begin(SD_CMD17, arg, SD_CRC_DONT_CARE);
        if (r1 != 0)
        {
            sd_deselect();
            continue;
        }

        int ret = -1;
        if (sd_wait_token() == 0)
        {
            /* Clock out the data block: 512 bytes in a single
             * transfer (the SPI driver's IPC buffer limits each
             * transfer to 512 bytes), then the trailing 16-bit CRC
             * in a second transfer. The CRC is not verified (CRC
             * checking is off in SPI mode by default). */
            memset(sd_data, 0xFF, SD_BLOCK_SIZE);
            if (spi_transfer(sd_data, SD_BLOCK_SIZE) == 0)
            {
                sd_crc_buf[0] = 0xFF;
                sd_crc_buf[1] = 0xFF;
                if (spi_transfer(sd_crc_buf, sizeof sd_crc_buf) == 0)
                    ret = 0;
            }
        }
        sd_deselect();
        if (ret == 0)
            return 0;
    }
    return -1;
}

/* ----- IPC-facing implementations ----- */

static void sd_handle_get_info(L4_msg_tag_t tag, L4_thread_id from)
{
    (void)from;
    if (tag.u != 0 || tag.t != 0)
    {
        make_ipc_error(EINVAL);
        return;
    }

    sd_ensure_card();

    const uint64_t capacity = sd_card_present ? sd_capacity : 0;
    L4_load_mr(BLOCK_GET_INFO_RET_OP,
               (L4_msg_tag_t){.u = 4,
                              .t = 0,
                              .flags = 0,
                              .label = BLOCK_GET_INFO_RET}
                   .raw);
    L4_load_mr(BLOCK_GET_INFO_RET_BLOCK_SIZE, SD_BLOCK_SIZE);
    L4_load_mr(BLOCK_GET_INFO_RET_BLOCK_COUNT,
               sd_card_present ? sd_block_count : 0);
    L4_load_mr(BLOCK_GET_INFO_RET_CAPACITY_HI, (unsigned)(capacity >> 32));
    L4_load_mr(BLOCK_GET_INFO_RET_CAPACITY_LO,
               (unsigned)(capacity & 0xffffffffu));
}

static void sd_handle_read(L4_msg_tag_t tag, L4_thread_id from)
{
    (void)from;
    if (tag.u != 1 || tag.t != 2)
    {
        make_ipc_error(EINVAL);
        return;
    }

    unsigned block;
    L4_store_mr(BLOCK_READ_BLOCK, &block);

    /* The client's string item describes its data buffer; only the
     * length field is interpreted (the received bytes themselves
     * land in ipc_buffer and are ignored). */
    struct L4_simple_string_item client_buf;
    L4_store_string_item(BLOCK_READ_BUF, &client_buf);

    unsigned status = 0;
    sd_ensure_card();
    if (!sd_card_present)
    {
        status = ENODEV;
    }
    else if (block >= sd_block_count || client_buf.length < SD_BLOCK_SIZE)
    {
        status = EINVAL;
    }
    else if (sd_read_block(block) != 0)
    {
        /* The transaction failed repeatedly: either a media error or
         * the card was removed. Mark the card as not present so the
         * next request re-runs initialization. */
        sd_card_present = false;
        status = EIO;
    }

    if (status != 0)
    {
        L4_load_mr(BLOCK_READ_RET_OP,
                   (L4_msg_tag_t){.u = 1,
                                  .t = 0,
                                  .flags = 0,
                                  .label = BLOCK_READ_RET}
                       .raw);
        L4_load_mr(BLOCK_READ_RET_STATUS, status);
        return;
    }

    /* Success: hand the block data to the client through a string
     * item; the kernel copies it into the acceptor buffer the client
     * posted before sending the request. */
    const struct L4_simple_string_item item = {.c = 0,
                                               .type =
                                                   L4_data_type_string_item,
                                               .compound = 0,
                                               .length = SD_BLOCK_SIZE,
                                               .ptr = (unsigned)&sd_data};
    L4_load_mr(BLOCK_READ_RET_OP,
               (L4_msg_tag_t){.u = 1,
                              .t = 2,
                              .flags = 0,
                              .label = BLOCK_READ_RET}
                   .raw);
    L4_load_mr(BLOCK_READ_RET_STATUS, 0);
    L4_load_string_item(BLOCK_READ_RET_STR, &item);
}

/* ----- service registration (same pattern as the other drivers) ----- */
static void register_service()
{
    while (1)
    {
        /* The reply carries no string items; start from a clean
         * acceptor state. */
        const L4_acceptor_t acceptor = L4_untyped_words_acceptor;
        L4_load_br(0, acceptor.raw);

        L4_load_mr(SERV_REGISTER_OP,
                   (L4_msg_tag_t){.u = 1,
                                  .t = 0,
                                  .flags = 0,
                                  .label = SERV_REGISTER}
                       .raw);
        unsigned serv_name;
        memcpy(&serv_name, "sd0", sizeof(unsigned));
        L4_load_mr(SERV_REGISTER_NAME, serv_name);
        const L4_thread_id root_id = L4_global_id(L4_USER_THREAD_START, 1);
        L4_thread_id from;
        const L4_msg_tag_t tag =
            L4_ipc(root_id, root_id, L4_timeouts(L4_never, L4_never), &from);
        if (!L4_ipc_failed(tag) && tag.u == 0 && tag.t == 0 &&
            tag.label == SERV_REGISTER_RET)
        {
            break;
        }
    }
}

/* ----- main loop: block for IPC, dispatch, reply ----- */
int main()
{
    /* The SPI driver is spawned before this driver (see
     * dist/default.yaml) and registers "spi0" after its hardware is
     * ready. */
    spi_service = wait_for_service("spi0");

    /* Bring up the card. If initialization fails (e.g. no card
     * inserted), register the service anyway: requests retry
     * initialization lazily and report ENODEV until a card appears. */
    for (int i = 0; i < SD_INIT_RETRIES && !sd_card_present; ++i)
    {
        if (sd_init_card() == 0)
            sd_card_present = true;
    }

    register_service();

    const L4_acceptor_t acceptor = L4_string_items_acceptor;
    const struct L4_simple_string_item string_acceptor = {
        .c = 0,
        .type = L4_data_type_string_item,
        .compound = 0,
        .length = IPC_BUFFER_SIZE,
        .ptr = (unsigned)&ipc_buffer};

    while (1)
    {
        /* Prepare to accept string items from clients */
        L4_load_br(0, acceptor.raw);
        L4_load_br_string_item(1, &string_acceptor);

        /* Block waiting for a message from any thread */
        L4_thread_id from;
        L4_msg_tag_t tag = L4_ipc(L4_NILTHREAD, L4_ANYTHREAD,
                                  L4_timeouts(L4_never, L4_never), &from);
        if (L4_ipc_failed(tag))
        {
            continue;
        }

        switch (tag.label)
        {
        case BLOCK_GET_INFO:
            sd_handle_get_info(tag, from);
            break;
        case BLOCK_READ:
            sd_handle_read(tag, from);
            break;
        default:
            make_ipc_error(EINVAL);
            break;
        }

        /* Send reply to the client (previously prepared by handlers) */
        tag =
            L4_ipc(from, L4_NILTHREAD, L4_timeouts(L4_never, L4_never), &from);
        if (L4_ipc_failed(tag))
        {
            continue;
        }
    }
}

/* minimal _start wrapper to call main like in your original code */
__attribute__((naked)) void _start()
{
    asm("pop {r0, r1}\n\t"
        "movs r9, r1\n\t"
        "movs r2, #0\n\t"
        "movs lr, r2\n\t"
        "bl %c[main]\n\t" ::[main] ""(main));
}
