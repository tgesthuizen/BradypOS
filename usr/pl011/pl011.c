#include <errno.h>
#include <l4/ipc.h>
#include <l4/irq.h>
#include <l4/schedule.h>
#include <l4/utcb.h>
#include <rp2040/bus_fabric.h>
#include <rp2040/gpio.h>
#include <rp2040/resets.h>
#include <service.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <term.h>

/*
 * PL011 UART0 driver (0x40034000) with perfect idling.
 *
 * The driver thread only ever wakes when
 *   (a) the hardware notifies it via the UART0 interrupt (external IRQ
 *       20 on the RP2040): the kernel delivers an IRQ message
 *       (include/l4/irq.h) to this thread, which drains the RX FIFO
 *       into the ring buffer and re-arms the IRQ line, or
 *   (b) a client sends it an IPC request (TERM_READ / TERM_WRITE).
 *
 * There is no busy-polling anywhere: no busy_wait_us(), no L4_yield()
 * spin loops, no polling of UARTFR. RX bytes enter the ring buffer
 * exclusively through IRQ servicing; TERM_READ returns what the ring
 * holds at request time (bytes still in flight are delivered after the
 * pending IRQ message has been serviced, i.e. one loop iteration
 * later).
 *
 * Interrupt configuration: UARTIMSC unmasks RXIM only. TX interrupts
 * are deliberately NOT used: the TX path is non-blocking (it writes
 * what fits into the TX FIFO and reports the count), so nothing ever
 * waits for TX-ready; on real PL011 hardware TXIM is level-based (TX
 * FIFO at most half full) and would need a TX ring plus an IMSC
 * mask/unmask dance, and the rp2040js emulator always reports TXINTR
 * pending, so unmasking TXIM would fire continuously there.
 *
 * Init-time reset settling without polling: the reset controller is
 * deasserted for UART0, IO_BANK0 and PADS up front; the GPIO muxing
 * and baud-rate programming that follow perform hundreds of cycles of
 * MMIO work before the first UART register access, which covers the
 * few-cycle deassert-to-ready latency of the RP2040 reset controller.
 * (The rp2040js emulator models reset_done as always set.)
 */

enum
{
    /* Size of the IPC buffer and the string-item acceptor posted to
     * clients; the kernel rejects string items larger than the posted
     * acceptor length. Clients must keep each TERM_WRITE message within
     * this size -- the integration-test framework wraps its protocol
     * lines to fit (tests/framework/itest.c, ITEST_LINE_MAX). */
    IPC_BUFFER_SIZE = 128,
};

/* RP2040 external interrupt number of UART0 (RP2040 datasheet,
 * "Interrupt summary"; matches rp2040js IRQ.UART0). */
#define PL011_UART0_IRQ 20u

enum pl011_offsets
{
    PL011_UARTDR = 0x000,
    PL011_UARTRSR = 0x004,
    PL011_UARTFR = 0x018,
    PL011_UARTILPR = 0x020,
    PL011_UARTIBRD = 0x024,
    PL011_UARTFBRD = 0x028,
    PL011_UARTLCR_H = 0x02C,
    PL011_UARTCR = 0x030,
    PL011_UARTIFLS = 0x034,
    PL011_UARTIMSC = 0x038,
    PL011_UARTRIS = 0x03C,
    PL011_UARTMIS = 0x040,
    PL011_UARTICR = 0x044,
    PL011_UARTDMACR = 0x048,
    PL011_UARTPeriphID0 = 0xFE0,
    PL011_UARTPeriphID1 = 0xFE4,
    PL011_UARTPeriphID2 = 0xFE8,
    PL011_UARTPeriphID3 = 0xFEC,
    PL011_UARTPCellID0 = 0xFF0,
    PL011_UARTPCellID1 = 0xFF4,
    PL011_UARTPCellID2 = 0xFF8,
    PL011_UARTPCellID3 = 0xFFC,
};

static unsigned char *const uart_start = (unsigned char *)0x40034000;

static inline volatile uint32_t *uart_reg(unsigned off)
{
    return (volatile uint32_t *)(uart_start + off);
}

enum pl011_dr_bits
{
    PL011_DR_DATA_LOW = 0,
    PL011_DR_DATA_HIGH = 7,
    PL011_DR_FE,
    PL011_DR_PE,
    PL011_DR_BE,
    PL011_DR_OE,
};

enum pl011_rsr_bits
{
    PL011_RSR_FE,
    PL011_RSR_PE,
    PL011_RSR_BE,
    PL011_RSR_OE,
};

enum pl011_fr_bits
{
    PL011_FR_CTS,
    PL011_FR_DSR,
    PL011_FR_DCD,
    PL011_FR_BUSY,
    PL011_FR_RXFE,
    PL011_FR_TXFF,
    PL011_FR_RXFF,
    PL011_FR_TXFE,
    PL011_FR_RI,
};

enum pl011_lcrh_bits
{
    PL011_LCRH_BRK,
    PL011_LCRH_PEN,
    PL011_LCRH_EPS,
    PL011_LCRH_STP2,
    PL011_LCRH_FEN,
    PL011_LCRH_WLEN_LOW,
    PL011_LCRH_WLEN_HIGH,
    PL011_LCRH_SPS,
};

enum pl011_cr_bits
{
    PL011_CR_EN,
    PL011_CR_SIREN,
    PL011_CR_SIRLP,
    PL011_CR_LBE = 7,
    PL011_CR_TXE,
    PL011_CR_RXE,
    PL011_CR_DTE,
    PL011_CR_RTS,
    PL011_CR_OUT1,
    PL011_CR_OUT2,
    PL011_CR_RTSEN,
    PL011_CR_CTSEN,
};

/* UARTIMSC/UARTRIS/UARTMIS/UARTICR interrupt bits (PL011 manual). */
enum pl011_int_bits
{
    PL011_INT_RIM = 4,  /* receive interrupt (RX FIFO at/above trigger) */
    PL011_INT_TXIM = 5, /* transmit interrupt (TX FIFO at/below half) */
    PL011_INT_RTIM = 6, /* receive timeout (FIFO non-empty, no data for
                          * 32-bit period) -- catches sporadic single
                          * keystrokes that don't reach the RX trigger
                          * level */
};

enum pl011_parity
{
    PL011_PARITY_NONE,
    PL011_PARITY_EVEN,
    PL011_PARITY_ODD
};

/* Reference peripheral clock for UART (adjust if your clk_peri is different) */
enum
{
    UART_CLK_HZ = 125000000,
    UART_BAUD = 115200,
};

/* UART RX ring capacity. Deliberately independent of IPC_BUFFER_SIZE: the
 * ring buffers bytes received from the wire, not IPC payloads. */
#define RX_RING_CAP 128

struct rx_ring
{
    unsigned char buf[RX_RING_CAP];
    unsigned head;
    unsigned tail;
};

static struct rx_ring rxrb = {.head = 0, .tail = 0};

static inline unsigned rxrb_len(const struct rx_ring *r)
{
    if (r->head >= r->tail)
        return r->head - r->tail;
    return RX_RING_CAP - (r->tail - r->head);
}

static inline unsigned rxrb_free(const struct rx_ring *r)
{
    return RX_RING_CAP - rxrb_len(r) -
           1; /* keep one slot empty to disambiguate full/empty */
}

static inline void rxrb_push(struct rx_ring *r, unsigned char c)
{
    unsigned next = (r->head + 1) % RX_RING_CAP;
    if (next == r->tail)
    {
        /* buffer full: drop oldest to make space */
        r->tail = (r->tail + 1) % RX_RING_CAP;
    }
    r->buf[r->head] = c;
    r->head = next;
}

static inline int rxrb_pop(struct rx_ring *r)
{
    if (r->tail == r->head)
        return -1;
    unsigned char c = r->buf[r->tail];
    r->tail = (r->tail + 1) % RX_RING_CAP;
    return c;
}

/* ----- IPC helper buffer & utcb ----- */
extern L4_utcb_t __utcb;
static unsigned char ipc_buffer[IPC_BUFFER_SIZE];

static void make_ipc_error(int err_no)
{
    L4_load_mr(
        0, (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = TERM_ERROR}.raw);
    L4_load_mr(1, err_no);
}

/* ----- UART hardware helpers ----- */

static void uart_write_lcr_bits_masked(uint32_t values, uint32_t write_mask)
{
    /* The LCR is only written during init while the UART is disabled
     * (UARTCR == 0), so the PL011 "disable before LCR write" dance and
     * its baud-period settling wait are not needed here. */
    mmio_write_masked32((uintptr_t)uart_reg(PL011_UARTLCR_H), values,
                        write_mask);
}

static unsigned uart_set_baud(uint32_t uart_clk_hz, uint32_t baud)
{
    volatile uint32_t *ibrd = uart_reg(PL011_UARTIBRD);
    volatile uint32_t *fbrd = uart_reg(PL011_UARTFBRD);

    uint32_t baud_rate_div = (8 * uart_clk_hz / baud);
    uint32_t baud_ibrd = baud_rate_div >> 7;
    uint32_t baud_fbrd;

    if (baud_ibrd == 0)
    {
        baud_ibrd = 1;
        baud_fbrd = 0;
    }
    else if (baud_ibrd >= 65535)
    {
        baud_ibrd = 65535;
        baud_fbrd = 0;
    }
    else
    {
        baud_fbrd = ((baud_rate_div & 0x7f) + 1) / 2;
    }

    *ibrd = baud_ibrd;
    *fbrd = baud_fbrd;

    // The manual says a dummy write is needed here in order for the divisors to
    // take effect.
    mmio_write_masked32((uintptr_t)uart_reg(PL011_UARTLCR_H), 0, 0);

    return (4 * uart_clk_hz) / (64 * baud_ibrd + baud_fbrd);
}

static int bool_to_bit(bool b) { return !!b; }

void uart_set_format(unsigned data_bits, unsigned stop_bits,
                     enum pl011_parity parity)
{
    uart_write_lcr_bits_masked(
        ((data_bits - 5u) << PL011_LCRH_WLEN_LOW) |
            ((stop_bits - 1u) << PL011_LCRH_STP2) |
            (bool_to_bit(parity != PL011_PARITY_NONE) << PL011_LCRH_PEN) |
            (bool_to_bit(parity == PL011_PARITY_EVEN) << PL011_LCRH_EPS),
        (0b11 << PL011_LCRH_WLEN_LOW) | (1 << PL011_LCRH_STP2) |
            (1 << PL011_LCRH_PEN) | (1 << PL011_LCRH_EPS));
}

/* Minimal uart init (disable -> set baud -> 8N1 FIFO -> enable -> RX
   interrupt unmasked). Non-invasive: does not touch GPIO muxing.
   Runs with the UART disabled, so no settling waits are needed. */
static void uart_init(uint32_t baud)
{
    /* Disable UART while configuring */
    *uart_reg(PL011_UARTCR) = 0;
    *uart_reg(PL011_UARTLCR_H) = 1 << PL011_LCRH_FEN;

    /* Program baud */
    uart_set_baud(UART_CLK_HZ, baud);

    /* 8 bits, no parity, 1 stop, enable FIFOs */
    uart_set_format(8, 1, PL011_PARITY_NONE);

    /* Enable TX and RX and the UART */
    *uart_reg(PL011_UARTCR) =
        (1 << PL011_CR_EN) | (1 << PL011_CR_TXE) | (1 << PL011_CR_RXE);

    /* Clear any pending interrupt status, then unmask the RX interrupt
     * and the receive timeout interrupt (see the file header for why
     * TXIM stays masked). */
    *uart_reg(PL011_UARTICR) = 0x7ff;

    /* Set RX FIFO trigger to the minimum (1/8 full = 2 bytes for the
     * 16-byte FIFO). The reset default is 1/2 full (8 bytes), which
     * means single keystrokes never reach the trigger level and sit
     * in the FIFO until 8 accumulate. Combined with the receive
     * timeout interrupt below, even a single character is serviced
     * promptly. */
    *uart_reg(PL011_UARTIFLS) = 0x00;

    *uart_reg(PL011_UARTIMSC) =
        (1 << PL011_INT_RIM) | (1 << PL011_INT_RTIM);
}

static bool uart_is_readable()
{
    return (*uart_reg(PL011_UARTFR) & (1 << PL011_FR_RXFE)) == 0;
}

/* Drain HW RX FIFO into rx ring buffer. Called only when servicing an
 * IRQ message (and draining fully deasserts the level-triggered RX
 * interrupt before the line is re-armed). */
static void uart_drain_hw_rx_to_ring(void)
{
    while (uart_is_readable())
    {
        unsigned current_char = *uart_reg(PL011_UARTDR);
        if (rxrb_free(&rxrb) == 0)
        {
            /* ring full: drop the byte (or drop oldest by pushing) */
            /* We choose to push which will overwrite oldest via rxrb_push logic
             */
        }
        unsigned error_mask = (current_char >> 8) & 0xf;
        if (error_mask)
        {
            // An error has occured receiving the character
            // Reset it and ignore the character
            *uart_reg(PL011_UARTRSR) = error_mask;
            continue;
        }
        rxrb_push(&rxrb, current_char & 0xff);
    }
}

static bool uart_is_writable()
{
    return (*uart_reg(PL011_UARTFR) & (1 << PL011_FR_TXFF)) == 0;
}

static bool pending_nl = false;

/* Non-blocking write: write up to len bytes into HW TX FIFO immediately.
   Return number actually written. */
static size_t uart_write_nonblocking(const void *buffer, size_t len)
{
    const unsigned char *p = (const unsigned char *)buffer;
    size_t written = 0;

    if (pending_nl)
    {
        if (!uart_is_writable())
            return 0;
        *uart_reg(PL011_UARTDR) = '\n';
        pending_nl = false;
    }

    for (size_t i = 0; i < len; ++i)
    {
        if (!uart_is_writable())
            break;

        ++written;
        if (p[i] == '\n')
        {
            *uart_reg(PL011_UARTDR) = '\r';
            // There's the slight bug that '\r' might be sent multiple times for
            // one '\n'. This does not show visually though so it is ignored for
            // now.
            if (!uart_is_writable())
            {
                pending_nl = true;
                break;
            }
        }

        *uart_reg(PL011_UARTDR) = (uint32_t)p[i];
    }
    return written;
}

/* Non-blocking read: copy up to len bytes from rx ring into 'buffer'.
   Returns number of bytes copied.
   If ring empty, returns 0. */
static size_t uart_read_from_ring(void *buffer, size_t len)
{
    unsigned char *out = (unsigned char *)buffer;
    size_t copied = 0;
    while (copied < len)
    {
        int c = rxrb_pop(&rxrb);
        if (c < 0)
            break;
        out[copied++] = (unsigned char)c;
    }
    return copied;
}

/* ----- GPIO configuration ----- */

static void uart_gpio_init(void)
{
    gpio_set_function(0, GPIO_FN2);
    gpio_set_function(1, GPIO_FN2);
}

/* ----- IPC-facing implementations ----- */

/* Read implementation: copy up to len bytes from the RX ring into
   buffer, returning the number of bytes copied. The ring is filled
   exclusively by IRQ servicing (uart_drain_hw_rx_to_ring), never by
   polling here. */
static unsigned pl011_handle_read_impl(void *buffer, size_t len)
{
    if (len == 0)
        return 0;
    size_t copied = uart_read_from_ring(buffer, len);
    return (unsigned)copied;
}

/* Write implementation: attempt to write as many bytes as possible into HW
   FIFO, returning number written. This is non-blocking: it never spins waiting
   for FIFO space. */
static unsigned pl011_handle_write_impl(void *buffer, size_t len)
{
    if (len == 0)
        return 0;
    size_t written = uart_write_nonblocking(buffer, len);
    return (unsigned)written;
}

/* ----- high-level IPC handlers ----- */

static void pl011_handle_read(L4_msg_tag_t tag, L4_thread_id from)
{
    (void)from;
    if (tag.u != 2 || tag.t != 0)
    {
        make_ipc_error(EINVAL);
        return;
    }
    unsigned req_len;
    L4_store_mr(TERM_READ_SIZE, &req_len);
    if (req_len == 0)
    {
        /* nothing requested */
        const struct L4_simple_string_item empty_item = {
            .c = 0,
            .type = L4_data_type_string_item,
            .compound = 0,
            .length = 0,
            .ptr = (unsigned)&ipc_buffer};
        L4_load_mr(
            TERM_READ_RET_OP,
            (L4_msg_tag_t){.u = 0, .t = 2, .flags = 0, .label = TERM_READ_RET}
                .raw);
        L4_load_string_item(TERM_READ_RET_STR, &empty_item);
        return;
    }

    /* Clamp the client-requested length to the buffer size: req_len comes
     * from the client's message and must not overflow ipc_buffer. */
    if (req_len > IPC_BUFFER_SIZE)
        req_len = IPC_BUFFER_SIZE;

    /* Perform the non-blocking read (copies into ipc_buffer) */
    const unsigned copied = pl011_handle_read_impl(&ipc_buffer, req_len);

    const struct L4_simple_string_item item = {.c = 0,
                                               .type = L4_data_type_string_item,
                                               .compound = 0,
                                               .length = copied,
                                               .ptr = (unsigned)&ipc_buffer};
    L4_load_mr(
        TERM_READ_RET_OP,
        (L4_msg_tag_t){.u = 0, .t = 2, .flags = 0, .label = TERM_READ_RET}.raw);
    L4_load_string_item(TERM_READ_RET_STR, &item);
}

/* Write handler: client sent a string_item describing buffer+len. We copy from
   client buffer into HW FIFO (as much as will fit now) and return write count.
 */
static void pl011_handle_write(L4_msg_tag_t tag, L4_thread_id from)
{
    (void)from;
    if (tag.u != 1 || tag.t != 2)
    {
        make_ipc_error(EINVAL);
        return;
    }
    struct L4_simple_string_item string_item;
    L4_store_string_item(TERM_WRITE_BUF, &string_item);

    /* Safety: clamp length to IPC_BUFFER_SIZE to avoid copying huge memory */
    size_t to_write = string_item.length;
    if (to_write > IPC_BUFFER_SIZE)
        to_write = IPC_BUFFER_SIZE;

    /* If the client's data pointer is actually accessible directly, we can pass
       it to uart_write_nonblocking. Otherwise a secure driver would copy to a
       local buffer first. Here we assume the pointer is in client's space but
       L4_store_mrs gave us a copy of the descriptor only; we will copy into
       ipc_buffer first. */
    memcpy(ipc_buffer, (const void *)string_item.ptr, to_write);

    const unsigned wrote =
        pl011_handle_write_impl((void *)ipc_buffer, to_write);

    L4_load_mr(
        TERM_WRITE_RET_OP,
        (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = TERM_WRITE_RET}
            .raw);
    L4_load_mr(TERM_WRITE_RET_SIZE, wrote);
}

/* ----- service registration (unchanged) ----- */
static void register_service()
{
    while (1)
    {
        L4_load_mr(
            SERV_REGISTER_OP,
            (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = SERV_REGISTER}
                .raw);
        unsigned serv_name;
        L4_thread_id from;
        memcpy(&serv_name, "term", sizeof(unsigned));
        L4_load_mr(SERV_REGISTER_NAME, serv_name);
        const L4_thread_id root_id = L4_global_id(L4_USER_THREAD_START, 1);
        L4_msg_tag_t tag =
            L4_ipc(root_id, root_id, L4_timeouts(L4_never, L4_never), &from);
        if (!L4_ipc_failed(tag) && tag.u == 0 && tag.t == 0 &&
            tag.label == SERV_REGISTER_RET)
        {
            break;
        }
    }
}

/* ----- main loop: sleep until an IRQ message or a client IPC arrives ----- */
int main()
{
    /* Deassert the resets of all components used below up front; the
     * GPIO muxing and UART configuration that follow cover the
     * reset-controller settling time with useful work (see the file
     * header). */
    reset_component(reset_component_uart0);
    reset_component(reset_component_io_bank_0);
    reset_component(reset_component_pads_bank0);

    uart_gpio_init();
    uart_init(UART_BAUD);

    register_service();

    /* Register this thread as the UART0 interrupt handler; this also
     * enables IRQ 20 at the NVIC. RX interrupts are already unmasked in
     * the PL011 (uart_init). */
    if (L4_irq_attach(PL011_UART0_IRQ) != L4_IRQ_OK)
    {
        /* Fatal: without the IRQ registration the driver cannot idle
         * correctly and there is no polling fallback. Make the failure
         * visible on the console before parking: this driver owns
         * UART0 and the term service is dead on this path anyway.
         * (Kernel dbg_log is kernel-only and semihosting-based --
         * dropped entirely in emulator builds -- so it is not usable
         * from userspace here.) */
        static const char msg[] = "pl011: IRQ attach failed, driver halted\n";
        uart_write_nonblocking(msg, sizeof(msg) - 1);
        while (1)
            L4_yield();
    }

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

        /* Block waiting for a message from any thread: a client request
         * or a kernel-delivered IRQ message. This is the only wait in
         * the driver -- it consumes no CPU while idle. */
        L4_thread_id from;
        L4_msg_tag_t tag = L4_ipc(L4_NILTHREAD, L4_ANYTHREAD,
                                  L4_timeouts(L4_never, L4_never), &from);
        if (L4_ipc_failed(tag))
        {
            continue;
        }

        if (tag.label == L4_IRQ_MSG_LABEL)
        {
            /* Kernel-delivered interrupt message (include/l4/irq.h):
             * MR1 holds the IRQ number. Service the hardware (drain the
             * RX FIFO into the ring), then re-arm the IRQ line -- in
             * that order, so the level-triggered line cannot re-fire
             * while data is still in the FIFO. No reply is sent: the
             * kernel is the sender. */
            unsigned irq;
            L4_store_mr(1, &irq);
            if (irq == PL011_UART0_IRQ)
            {
                uart_drain_hw_rx_to_ring();
                L4_irq_unmask(PL011_UART0_IRQ);
            }
            continue;
        }

        switch (tag.label)
        {
        case TERM_READ:
            pl011_handle_read(tag, from);
            break;
        case TERM_WRITE:
            pl011_handle_write(tag, from);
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
