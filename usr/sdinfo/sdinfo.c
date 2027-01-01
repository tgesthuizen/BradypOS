/*
 * sdinfo — dump SD card information to the terminal.
 *
 * Spawned from bsh via `exec /bin/sdinfo`. Finds the "sd0" block
 * device service (usr/sdcard/sdcard.c) and the "term" service
 * (usr/pl011/pl011.c), then:
 *
 *   1. BLOCK_GET_INFO — prints block size, block count, capacity.
 *   2. BLOCK_READ block 0 — prints the MBR boot signature (0x55AA at
 *      bytes 510..511) and a hex dump of the first 32 bytes.
 *
 * All output goes through the term service via TERM_WRITE IPC; this
 * program never touches UART hardware directly.
 *
 * Exit code: 0 on success, 1 on any failure. The exit code is
 * forwarded to the spawning shell via ROOT_EXIT_NOTIFY.
 */

#include <block.h>
#include <l4/ipc.h>
#include <l4/schedule.h>
#include <l4/thread.h>
#include <l4/utcb.h>
#include <root.h>
#include <service.h>
#include <stddef.h>
#include <string.h>
#include <term.h>

#define SD_BLOCK_SIZE 512u
#define SD_ROOT_THREAD L4_global_id(L4_USER_THREAD_START, 1)

/* Bounded wait for services, in yield iterations. SD card init over
 * SPI can take a second or more on real hardware. */
#define SERVICE_WAIT_YIELDS 100000u

static L4_thread_id term_service;
static L4_thread_id sd0_service;

static unsigned char ipc_buffer[SD_BLOCK_SIZE];

/* ------------------------------------------------------------------ */
/* Small term-output helpers                                           */
/* ------------------------------------------------------------------ */

static void term_write_str(const char *s)
{
    size_t len = strlen(s);
    while (len)
    {
        L4_load_mr(
            TERM_WRITE_OP,
            (L4_msg_tag_t){.u = 1, .t = 2, .flags = 0, .label = TERM_WRITE}
                .raw);
        L4_load_mr(TERM_WRITE_FLAGS, 0);
        struct L4_simple_string_item item = {.c = 0,
                                             .type = L4_data_type_string_item,
                                             .compound = 0,
                                             .length = len,
                                             .ptr = (unsigned)s};
        L4_load_string_item(TERM_WRITE_BUF, &item);
        L4_thread_id from;
        L4_msg_tag_t tag = L4_ipc(term_service, term_service,
                                  L4_timeouts(L4_never, L4_never), &from);
        if (L4_ipc_failed(tag) || tag.label != TERM_WRITE_RET)
            return;
        unsigned written;
        L4_store_mr(TERM_WRITE_RET_SIZE, &written);
        if (written == 0 || written > len)
            return;
        s += written;
        len -= written;
    }
}

static void term_put_hex(unsigned value, int digits)
{
    char buf[11];
    buf[digits] = '\0';
    for (int i = digits - 1; i >= 0; --i)
    {
        const unsigned nibble = value & 0xF;
        buf[i] = (char)(nibble < 10 ? '0' + nibble : 'A' + nibble - 10);
        value >>= 4;
    }
    term_write_str(buf);
}

static void term_put_dec(unsigned value)
{
    char buf[11];
    int i = 10;
    buf[i] = '\0';
    if (value == 0)
    {
        term_write_str("0");
        return;
    }
    while (value > 0 && i > 0)
    {
        buf[--i] = (char)('0' + value % 10);
        value /= 10;
    }
    term_write_str(&buf[i]);
}

/* ------------------------------------------------------------------ */
/* Service discovery                                                   */
/* ------------------------------------------------------------------ */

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

static L4_thread_id wait_for_service(const char name[4])
{
    for (unsigned i = 0; i < SERVICE_WAIT_YIELDS; ++i)
    {
        const L4_thread_id tid = fetch_service(name);
        if (tid != L4_NILTHREAD)
            return tid;
        L4_yield();
    }
    return L4_NILTHREAD;
}

/* ------------------------------------------------------------------ */
/* Block device queries                                                */
/* ------------------------------------------------------------------ */

static int sd_get_info(unsigned *block_size, unsigned *block_count,
                       unsigned *capacity_hi, unsigned *capacity_lo)
{
    L4_load_mr(
        0, (L4_msg_tag_t){.u = 0, .t = 0, .flags = 0, .label = BLOCK_GET_INFO}
               .raw);
    L4_thread_id from;
    const L4_msg_tag_t tag = L4_ipc(sd0_service, sd0_service,
                                    L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(tag) || tag.label != BLOCK_GET_INFO_RET || tag.u < 4)
        return -1;
    L4_store_mr(1, block_size);
    L4_store_mr(2, block_count);
    L4_store_mr(3, capacity_hi);
    L4_store_mr(4, capacity_lo);
    return 0;
}

static int sd_read_block(unsigned block, unsigned char *buf)
{
    memset(buf, 0, SD_BLOCK_SIZE);

    /* Post a receive window so the kernel can copy the reply's string
     * item (the block data) into buf. */
    L4_load_br(0, L4_string_items_acceptor.raw);
    const struct L4_simple_string_item rcv_item = {.c = 0,
                                                   .type =
                                                       L4_data_type_string_item,
                                                   .compound = 0,
                                                   .length = SD_BLOCK_SIZE,
                                                   .ptr = (unsigned)buf};
    L4_load_br_string_item(1, &rcv_item);

    L4_load_mr(
        0, (L4_msg_tag_t){.u = 1, .t = 2, .flags = 0, .label = BLOCK_READ}.raw);
    L4_load_mr(1, block);
    const struct L4_simple_string_item snd_item = {.c = 0,
                                                   .type =
                                                       L4_data_type_string_item,
                                                   .compound = 0,
                                                   .length = SD_BLOCK_SIZE,
                                                   .ptr = (unsigned)buf};
    L4_load_string_item(2, &snd_item);

    L4_thread_id from;
    const L4_msg_tag_t tag = L4_ipc(sd0_service, sd0_service,
                                    L4_timeouts(L4_never, L4_never), &from);
    if (L4_ipc_failed(tag) || tag.label != BLOCK_READ_RET || tag.u < 1)
        return -1;
    unsigned status;
    L4_store_mr(1, &status);
    return (int)status;
}

/* ------------------------------------------------------------------ */
/* Main                                                                */
/* ------------------------------------------------------------------ */

int main(void)
{
    static const char term_name[4] = {'t', 'e', 'r', 'm'};
    static const char sd0_name[4] = {'s', 'd', '0', '\0'};

    term_service = wait_for_service(term_name);
    if (term_service == L4_NILTHREAD)
        return 1;

    term_write_str("\nsdinfo: looking for SD card service \"sd0\"...\n");

    sd0_service = wait_for_service(sd0_name);
    if (sd0_service == L4_NILTHREAD)
    {
        term_write_str("sdinfo: FAIL - \"sd0\" service not found\n");
        term_write_str("sdinfo: is the sdcard driver running?\n");
        return 1;
    }
    term_write_str("sdinfo: found \"sd0\" service\n");

    /* --- Card geometry --- */
    unsigned block_size, block_count, capacity_hi, capacity_lo;
    if (sd_get_info(&block_size, &block_count, &capacity_hi, &capacity_lo) != 0)
    {
        term_write_str("sdinfo: FAIL - BLOCK_GET_INFO IPC error\n");
        return 1;
    }

    term_write_str("sdinfo: block size   = ");
    term_put_dec(block_size);
    term_write_str(" bytes\n");
    term_write_str("sdinfo: block count  = ");
    term_put_dec(block_count);
    term_write_str("\n");
    term_write_str("sdinfo: capacity     = ");
    term_put_hex(capacity_hi, 8);
    term_put_hex(capacity_lo, 8);
    term_write_str(" bytes (");
    /* Print capacity in MiB using the full 64-bit value:
     * (hi << 32 | lo) / 1048576 = (hi << 12) + (lo >> 20).
     * hi is at most 20 bits for any realistic card size, so
     * hi << 12 fits in 32 bits. */
    term_put_dec((capacity_hi << 12) | (capacity_lo >> 20));
    term_write_str(" MiB)\n");

    if (block_count == 0)
    {
        term_write_str("sdinfo: FAIL - card reports zero blocks "
                       "(not initialized?)\n");
        return 1;
    }

    /* --- Read block 0 (MBR) --- */
    term_write_str("sdinfo: reading block 0 (MBR)...\n");
    const int status = sd_read_block(0, ipc_buffer);
    if (status != 0)
    {
        term_write_str("sdinfo: FAIL - BLOCK_READ status=");
        term_put_dec((unsigned)status);
        term_write_str("\n");
        return 1;
    }

    /* MBR boot signature at bytes 510..511. */
    term_write_str("sdinfo: MBR signature = 0x");
    term_put_hex(ipc_buffer[511], 2);
    term_put_hex(ipc_buffer[510], 2);
    term_write_str((ipc_buffer[510] == 0x55 && ipc_buffer[511] == 0xAA)
                       ? " (valid boot signature)\n"
                       : " (WARNING: expected 0xAA55)\n");

    /* Hex dump of the first 32 bytes. */
    term_write_str("sdinfo: first 32 bytes of block 0:\n");
    for (int row = 0; row < 2; ++row)
    {
        term_write_str("  ");
        term_put_hex((unsigned)(row * 16), 4);
        term_write_str(": ");
        for (int col = 0; col < 16; ++col)
        {
            term_put_hex(ipc_buffer[row * 16 + col], 2);
            term_write_str(" ");
        }
        term_write_str("\n");
    }

    /* Dump the first partition entry (offset 446, 16 bytes) if the
     * signature is valid. */
    if (ipc_buffer[510] == 0x55 && ipc_buffer[511] == 0xAA)
    {
        term_write_str("sdinfo: partition entry 1 (offset 446):\n  ");
        for (int i = 0; i < 16; ++i)
        {
            term_put_hex(ipc_buffer[446 + i], 2);
            term_write_str(" ");
        }
        term_write_str("\n");
        /* Partition type is at offset 446+4, LBA start at 446+8,
         * sector count at 446+12 (all little-endian). */
        const unsigned ptype = ipc_buffer[446 + 4];
        const unsigned lba_start = (unsigned)ipc_buffer[446 + 8] |
                                   ((unsigned)ipc_buffer[446 + 9] << 8) |
                                   ((unsigned)ipc_buffer[446 + 10] << 16) |
                                   ((unsigned)ipc_buffer[446 + 11] << 24);
        const unsigned sect_count = (unsigned)ipc_buffer[446 + 12] |
                                    ((unsigned)ipc_buffer[446 + 13] << 8) |
                                    ((unsigned)ipc_buffer[446 + 14] << 16) |
                                    ((unsigned)ipc_buffer[446 + 15] << 24);
        term_write_str("sdinfo:   type=0x");
        term_put_hex(ptype, 2);
        term_write_str(" lba_start=");
        term_put_dec(lba_start);
        term_write_str(" sectors=");
        term_put_dec(sect_count);
        term_write_str("\n");
    }

    term_write_str("sdinfo: OK\n");
    return 0;
}

/* Exit path: notify root (which forwards the exit code to the spawning
 * shell via ROOT_EXIT_NOTIFY and reclaims our pages), then park
 * forever. We must NOT delete ourselves -- root frees our stack pages
 * as part of the reclaim (same pattern as tests/itest_driver.c). */
static void program_exit(int code)
{
    const L4_thread_id pager = L4_my_utcb()->t_pager;
    if (pager != L4_NILTHREAD)
    {
        L4_set_msg_tag((L4_msg_tag_t){
            .u = 1, .t = 0, .flags = 0, .label = ROOT_EXIT_NOTIFY});
        L4_load_mr(1, (unsigned)code);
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

/* Program entry point, same ABI as bsh: SP points at {utcb, got}. */
__attribute__((naked)) void _start(void)
{
    asm volatile("pop {r0, r1}\n\t"
                 "movs r9, r1\n\t"
                 "bl %c[main]\n\t"
                 /* main's return value is in r0 — pass it to exit. */
                 "bl %c[program_exit]\n\t"
                 :
                 : [main] ""(main), [program_exit] ""(program_exit));
}
