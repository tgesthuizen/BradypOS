# SD card block device driver

Userspace driver that exposes an SD card as a block device. It talks
to the card in SPI mode through the `spi0` service
(`usr/spi/spi.c`, protocol in `include/spi.h`) and serves client
requests under the service name **`sd0`** (protocol in
`include/block.h`).

Only block **reads** are implemented (CMD17, `READ_SINGLE_BLOCK`).
Both standard capacity (SDSC, CSD v1.0, byte addressed) and high
capacity (SDHC/SDXC, CSD v2.0, block addressed) cards are supported.

## Hardware

The SPI driver owns the bus and the chip select:

| Signal | GPIO | Function |
|--------|------|----------|
| SCK    | 2    | SPI0 SCK |
| MOSI   | 3    | SPI0 TX  |
| MISO   | 4    | SPI0 RX  |
| CS     | 5    | manual CS (driven by the SPI driver) |

The card must be powered with 2.7–3.6 V (the driver verifies the
card's OCR voltage range during initialization and refuses cards
outside that range).

## Startup and initialization

`main()` waits for the `spi0` service to register (the distribution
spawns `spi` before `sdcard`, see `dist/default.yaml`), then runs the
SPI-mode initialization sequence of the SD physical layer simplified
specification (chapter 7.2.1):

1. Set the SPI clock to 400 kHz (spec mandates 100–400 kHz during
   initialization).
2. With CS deasserted, clock out 128 cycles (16 × 0xFF) so the card
   synchronizes its SPI logic.
3. CMD0 with CS asserted (CRC 0x95 — the only command whose CRC is
   checked besides CMD8), retried until the card answers R1 = 0x01
   (idle). This is what switches the card into SPI mode.
4. CMD8 (CRC 0x87) with VHS = 1 (2.7–3.6 V) and check pattern 0xAA;
   the echoed R7 response is verified. Cards answering "illegal
   command" are legacy v1.x cards and continue without HCS/CCS.
5. ACMD41 (CMD55 + CMD41) polled until the card leaves the idle
   state; HCS (argument bit 30) is set for cards that accepted CMD8.
6. CMD58 reads the OCR: the voltage range is validated and CCS
   (bit 30) determines whether the card is block addressed.
7. CMD16 sets the block length to 512 bytes on standard capacity
   cards (high capacity cards are fixed at 512 bytes).
8. CMD9 reads the CSD register, which is parsed for the capacity:
   - CSD v1.0: `capacity = (C_SIZE + 1) · 2^(C_SIZE_MULT + 2) · 2^READ_BL_LEN`
   - CSD v2.0: `capacity = (C_SIZE + 1) · 512 KiB`
9. The SPI clock is raised to 25 MHz for data transfers.

If initialization fails at boot (e.g. no card inserted), the driver
still registers `sd0`; every request then retries initialization once
(so a card inserted later is picked up) and fails with `ENODEV`
until a card answers. A block read that fails repeatedly also marks
the card as not present, so card removal is handled gracefully.

All polling loops (command response, card ready, data token, ACMD41)
are bounded in iterations; since every bus access is an IPC round
trip to the SPI driver, the bounds double as wall-clock timeouts.
Busy states are handled by polling: 0x00 bytes on MISO mean "card
busy" and are waited through before commands and data tokens.

## Block device protocol (`include/block.h`)

### `BLOCK_GET_INFO` — tag.u=0, tag.t=0

Reply `BLOCK_GET_INFO_RET`, tag.u=4:

| MR | Content |
|----|---------|
| 1  | block size in bytes (always 512) |
| 2  | block count (0 when no card is present) |
| 3  | byte capacity, high 32 bits |
| 4  | byte capacity, low 32 bits |

### `BLOCK_READ` — tag.u=1, tag.t=2

Request: MR1 = block number (0-based), MR2–3 = string item
describing the client's data buffer. Only the string item's length
field is interpreted (it must be at least 512; the bytes it points
at are ignored — they are copied into the driver's IPC buffer and
discarded).

Before sending the request the client **must post a string-item
acceptor** (`BR0 = L4_string_items_acceptor`, `BR1–2` = string item
with `length = 512`, `ptr =` its data buffer); the kernel copies the
reply data into that buffer.

Reply `BLOCK_READ_RET`, tag.u=1, MR1 = status (0 = success, otherwise
an errno value: `ENODEV` no card, `EINVAL` bad block number or buffer
too small, `EIO` read failure). On success only, tag.t=2 and MR2–3
hold a string item with the 512 bytes of block data.

Malformed requests are answered with `BLOCK_ERROR` (tag.u=1, MR1 =
errno).

### Client sketch

```c
/* fd = thread id of the "sd0" service, buf = 512-byte buffer */
const L4_acceptor_t acc = L4_string_items_acceptor;
L4_load_br(0, acc.raw);
const struct L4_simple_string_item rcv = {
    .c = 0, .type = L4_data_type_string_item, .compound = 0,
    .length = 512, .ptr = (unsigned)buf };
L4_load_br_string_item(1, &rcv);

L4_load_mr(BLOCK_READ_OP,
           (L4_msg_tag_t){.u = 1, .t = 2, .flags = 0,
                          .label = BLOCK_READ}.raw);
L4_load_mr(BLOCK_READ_BLOCK, block_number);
L4_load_string_item(BLOCK_READ_BUF, &rcv); /* describes buf */

L4_thread_id from;
L4_msg_tag_t tag = L4_ipc(fd, fd, L4_timeouts(L4_never, L4_never), &from);
/* tag.label == BLOCK_READ_RET; MR1 == 0 on success, buf now holds
 * the block data. */
```

## Implementation notes and limitations

- Every SPI bus access is an IPC round trip to the SPI driver, and
  the SPI driver's IPC buffer limits each transfer to 512 bytes.
  Command frames, response bytes and data tokens are therefore
  transferred byte by byte; a block read is one 512-byte transfer
  plus a separate 2-byte transfer for the (unverified) CRC.
  Throughput is adequate for configuration/data loading but far from
  the bus maximum; batching the token wait or adding a
  multi-byte-transfer IPC would be the first optimizations.
- CRC checking is off (SPI mode default); only CMD0 (0x95) and CMD8
  (0x87) carry valid CRCs, all other commands use 0x01.
- CS is deasserted after every command sequence, with one trailing
  0xFF byte clocked out while CS is high so the card releases MISO.
- MMC cards are not supported (CMD55/ACMD41 failing with "illegal
  command" aborts initialization); there is no CMD1 fallback.
- Write support (CMD24/CMD25), multi-block reads (CMD18) and CRC
  verification are not implemented yet.
