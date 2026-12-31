#include <errno.h>
#include <l4/ipc.h>
#include <l4/irq.h>
#include <l4/schedule.h>
#include <l4/utcb.h>
#include <rp2040/bus_fabric.h>
#include <rp2040/gpio.h>
#include <rp2040/resets.h>
#include <service.h>
#include <spi.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/*
 * RP2040 SPI0 driver (PL022 SSP, 0x4003c000) with perfect idling.
 *
 * The driver thread only ever wakes when
 *   (a) the hardware notifies it via the SPI0 interrupt (external IRQ
 *       18 on the RP2040): the kernel delivers an IRQ message
 *       (include/l4/irq.h) to this thread, which drains the RX FIFO,
 *       refills the TX FIFO, and re-arms the IRQ line, or
 *   (b) a client sends it an IPC request (SPI_TRANSFER / SPI_SET_CS /
 *       SPI_SET_SPEED).
 *
 * Transfers are asynchronous: SPI_TRANSFER saves the client's thread
 * id and buffer state, kicks the TX FIFO, unmasks the interrupt
 * sources, and blocks in L4_ipc without replying. Each IRQ message
 * advances the transfer; when the last RX byte has been drained the
 * driver replies to the saved client. SPI_SET_CS and SPI_SET_SPEED
 * are fast register writes and stay synchronous.
 *
 * There is no busy-polling anywhere in the transfer path: no
 * L4_yield() spin loops, no polling of SSPSR. The only bounded poll
 * is spi_wait_idle() before CS deassert / speed change, which runs
 * only when no transfer is in progress (clients block for the
 * transfer reply before issuing the next request) and covers the
 * few-cycle BSY clearing latency after the last frame.
 *
 * Interrupt configuration (SSPIMSC):
 *   TXIM  (bit 3) -- unmasked only while tx_pos < len (more bytes to
 *                    write). TXIM is level-triggered and stays active
 *                    whenever the TX FIFO is at/below half-empty, so
 *                    leaving it unmasked after the last TX byte would
 *                    storm the IRQ line on real hardware.
 *   RXIM  (bit 2) -- unmasked while rx_pos < len. Fires when the RX
 *                    FIFO reaches the half-full threshold.
 *   RTIM  (bit 1) -- unmasked while rx_pos < len. Fires when the RX
 *                    FIFO is non-empty but below the RXIM threshold
 *                    and no new data arrives for 32 bit-periods.
 *                    Catches the last few bytes of a transfer that
 *                    never fill the FIFO to the RXIM threshold.
 *   RORIM (bit 0) -- unmasked while rx_pos < len. Receive overrun
 *                    (RX FIFO overflow); treated as a transfer error.
 *
 * Init-time reset settling without polling: the SPI0 reset is
 * deasserted up front; the GPIO muxing and SSP configuration that
 * follow perform hundreds of cycles of MMIO work before the first
 * transfer, which covers the few-cycle deassert-to-ready latency of
 * the RP2040 reset controller.
 *
 * Emulator note: the rp2040js SPI model does not implement RTIM (the
 * receive-timeout interrupt is never raised). Transfers whose final
 * RX batch stays below the RXIM half-full threshold rely on RTIM to
 * make progress on real hardware; running those on the unpatched
 * emulator stalls the transfer. The emulator needs an RTIM patch
 * analogous to tests/emulator/rp2040js-uart-ifls-rtim.patch.
 */

enum
{
    /* Size of the IPC buffer and the string-item acceptor posted to
     * clients; the kernel rejects string items larger than the posted
     * acceptor length. 512 bytes matches the SD card sector size, the
     * primary use case for this driver. */
    IPC_BUFFER_SIZE = 512,
};

/* RP2040 external interrupt number of SPI0 (RP2040 datasheet,
 * "Interrupt summary"; matches rp2040js IRQ.SPI0). */
#define SPI0_IRQ 18u

/* RP2040 SPI is an ARM PrimeCell SSP (PL022) peripheral. */
enum ssp_offsets
{
    SSP_CR0 = 0x000,
    SSP_CR1 = 0x004,
    SSP_DR = 0x008,
    SSP_SR = 0x00c,
    SSP_CPSR = 0x010,
    SSP_IMSC = 0x014,
    SSP_RIS = 0x018,
    SSP_MIS = 0x01c,
    SSP_ICR = 0x020,
};

static unsigned char *const spi_start = (unsigned char *)0x4003c000;

static inline volatile uint32_t *spi_reg(unsigned off)
{
    return (volatile uint32_t *)(spi_start + off);
}

enum ssp_cr0_bits
{
    SSP_CR0_DSS_LOW = 0,
    SSP_CR0_DSS_HIGH = 3,
    SSP_CR0_FRF_LOW = 4,
    SSP_CR0_FRF_HIGH = 5,
    SSP_CR0_SPO = 6,
    SSP_CR0_SPH = 7,
    SSP_CR0_SCR_LOW = 8,
    SSP_CR0_SCR_HIGH = 15,
};

enum ssp_cr1_bits
{
    SSP_CR1_LBM = 0,
    SSP_CR1_SSE = 1,
    SSP_CR1_MS = 2,
    SSP_CR1_SOD = 3,
};

enum ssp_sr_bits
{
    SSP_SR_TFE = 0,
    SSP_SR_TNF = 1,
    SSP_SR_RNE = 2,
    SSP_SR_RFF = 3,
    SSP_SR_BSY = 4,
};

/* SSPIMSC/SSPRIS/SSPMIS interrupt bits and SSPICR clear bits (PL022
 * manual). TXIM and RXIM are level-sensitive (they track the FIFO
 * fill level and clear themselves when the level changes); RTIM and
 * RORIM are edge-triggered and must be cleared explicitly via
 * SSPICR. */
enum ssp_int_bits
{
    SSP_INT_RORIM = 0, /* receive overrun */
    SSP_INT_RTIM = 1,  /* receive timeout */
    SSP_INT_RXIM = 2,  /* RX FIFO at/above half-full */
    SSP_INT_TXIM = 3,  /* TX FIFO at/below half-empty */
};

/* Reference peripheral clock for SPI (clk_peri on RP2040).
 * Initial speed is 400 kHz per SD card specification (100-400 kHz
 * during card initialization); clients can raise it later via
 * SPI_SET_SPEED (up to 25 MHz for SD cards). */
enum
{
    SPI_CLK_HZ = 125000000,
    SPI_INIT_HZ = 400000,
};

/* GPIO pins for SPI0 (see rp2040.pdf pinout):
 *   GPIO2 = SPI0 SCK  (function 1)
 *   GPIO3 = SPI0 TX   (function 1)
 *   GPIO4 = SPI0 RX   (function 1)
 *   GPIO5 = manual CS (software-controlled via IO_BANK0 overrides) */
enum
{
    SPI_PIN_SCK = 2,
    SPI_PIN_TX = 3,
    SPI_PIN_RX = 4,
    SPI_PIN_CS = 5,
};

/* IO_BANK0 base, used for manual CS pin control via the GPIOx_CTRL
 * OUTOVER/OEOVER override fields. This avoids needing SIO peripheral
 * mappings in the driver's address space. */
enum
{
    IO_BANK0_BASE = 0x40014000,
};

enum gpio_ctrl_bits_cs
{
    GPIO_CTRL_FUNCSEL_LOW = 0,
    GPIO_CTRL_FUNCSEL_HIGH = 4,
    GPIO_CTRL_OUTOVER_LOW = 8,
    GPIO_CTRL_OUTOVER_HIGH = 9,
    GPIO_CTRL_OEOVER_LOW = 12,
    GPIO_CTRL_OEOVER_HIGH = 13,
};

enum gpio_outover_values
{
    GPIO_OUTOVER_NORMAL = 0,
    GPIO_OUTOVER_INVERT = 1,
    GPIO_OUTOVER_FORCE_LOW = 2,
    GPIO_OUTOVER_FORCE_HIGH = 3,
};

enum gpio_oeover_values
{
    GPIO_OEOVER_NORMAL = 0,
    GPIO_OEOVER_INVERT = 1,
    GPIO_OEOVER_DISABLE = 2,
    GPIO_OEOVER_ENABLE = 3,
};

/* Bound for the spi_wait_idle() poll, in SSPSR read iterations. Only
 * used on the CS-deassert / speed-change paths when no transfer is
 * in progress; the BSY flag clears within a few clock cycles of the
 * last frame, so this bound is never reached in practice. It exists
 * purely to guarantee the driver cannot spin forever on a hardware
 * fault. */
enum
{
    SPI_IDLE_POLL_BOUND = 100000,
};

/* ----- IPC helper buffer & utcb ----- */
extern L4_utcb_t __utcb;
static unsigned char ipc_buffer[IPC_BUFFER_SIZE];

static void make_ipc_error(int err_no)
{
    L4_load_mr(
        0, (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = SPI_ERROR}.raw);
    L4_load_mr(1, err_no);
}

/* ----- transfer state ----- */

enum spi_xfer_state
{
    SPI_XFER_IDLE,         /* no transfer in progress, all IRQs masked */
    SPI_XFER_TRANSFERRING, /* transfer in progress, IRQs drive it */
};

struct spi_xfer
{
    enum spi_xfer_state state;
    L4_thread_id client; /* thread to reply to when the transfer
                          * completes */
    size_t len;          /* total bytes to exchange */
    size_t tx_pos;       /* bytes written to the TX FIFO so far */
    size_t rx_pos;       /* bytes drained from the RX FIFO so far */
    int error;           /* non-zero if the transfer failed (e.g.
                          * RX overrun); errno value */
};

static struct spi_xfer xfer = {.state = SPI_XFER_IDLE,
                               .client = L4_NILTHREAD,
                               .len = 0,
                               .tx_pos = 0,
                               .rx_pos = 0,
                               .error = 0};

/* The transfer buffer is always ipc_buffer: the kernel has already
 * copied the client's TX bytes into it via the posted acceptor, and
 * the reply string item points back into it. */
static unsigned char *const xfer_buf = ipc_buffer;

/* ----- SPI hardware helpers ----- */

/* Compute the best CPSDVSR and SCR divider values for a target clock
 * frequency. The bit rate is:
 *
 *   F_sspclk / (CPSDVSR * (1 + SCR))
 *
 * CPSDVSR must be an even value in [2, 254]; SCR is in [0, 255].
 * We search all valid combinations and pick the one that produces the
 * highest frequency not exceeding the target. Returns the actual
 * frequency achieved. */
static uint32_t spi_compute_dividers(uint32_t target_hz, uint32_t *cpsdvsr_out,
                                     uint32_t *scr_out)
{
    uint32_t best_freq = 0;
    uint32_t best_cpsdvsr = 2;
    uint32_t best_scr = 0;

    for (uint32_t cpsdvsr = 2; cpsdvsr <= 254; cpsdvsr += 2)
    {
        for (uint32_t scr = 0; scr <= 255; ++scr)
        {
            uint32_t freq = SPI_CLK_HZ / (cpsdvsr * (1 + scr));
            if (freq <= target_hz && freq > best_freq)
            {
                best_freq = freq;
                best_cpsdvsr = cpsdvsr;
                best_scr = scr;
            }
        }
    }

    *cpsdvsr_out = best_cpsdvsr;
    *scr_out = best_scr;
    return best_freq;
}

/* Set the SPI clock speed. Disables the SSP, programs the clock
 * prescale register (CPSDVSR) and the serial clock rate (SCR) field
 * of CR0, then re-enables the SSP. Returns the actual frequency.
 *
 * If the computed dividers match the current register values the
 * rate is unchanged: skip the disable/re-enable cycle entirely.
 * Toggling SSE when nothing changed is not a no-op -- the PL022
 * stops mid-frame on disable and resumes on re-enable, and any
 * bytes sitting in the TX FIFO are clocked out onto the bus. After
 * an aborted transfer those stale bytes would corrupt the card's
 * state. */
static uint32_t spi_set_speed(uint32_t target_hz)
{
    uint32_t cpsdvsr, scr;
    uint32_t actual_hz = spi_compute_dividers(target_hz, &cpsdvsr, &scr);

    /* SSPCPSR is an 8-bit register; mask the read to avoid comparing
     * garbage in the reserved upper 24 bits against the computed
     * divider, which would defeat the unchanged-rate skip below. */
    const uint32_t cur_cpsdvsr =
        mmio_read32((uintptr_t)spi_reg(SSP_CPSR)) & 0xffu;
    const uint32_t cur_scr =
        (mmio_read32((uintptr_t)spi_reg(SSP_CR0)) >> SSP_CR0_SCR_LOW) & 0xffu;
    if (cur_cpsdvsr == cpsdvsr && cur_scr == scr)
        return actual_hz; /* rate unchanged -- leave the SSP alone */

    /* Disable SSP while changing clock configuration */
    mmio_clear32((uintptr_t)spi_reg(SSP_CR1), 1 << SSP_CR1_SSE);

    /* Program the clock prescale register */
    mmio_write32((uintptr_t)spi_reg(SSP_CPSR), cpsdvsr);

    /* Program SCR (bits 15:8 of CR0), preserving all other fields */
    mmio_write_masked32((uintptr_t)spi_reg(SSP_CR0), scr << SSP_CR0_SCR_LOW,
                        0xffu << SSP_CR0_SCR_LOW);

    /* Re-enable SSP */
    mmio_set32((uintptr_t)spi_reg(SSP_CR1), 1 << SSP_CR1_SSE);

    return actual_hz;
}

/* Write as many pending TX bytes as fit into the TX FIFO. Called
 * from the transfer-start path and from the IRQ handler; never
 * blocks -- it stops as soon as the FIFO reports not-full false
 * (TNF clear). Advances xfer.tx_pos. */
static void spi_fill_tx_fifo(void)
{
    while (xfer.tx_pos < xfer.len)
    {
        if ((mmio_read32((uintptr_t)spi_reg(SSP_SR)) & (1 << SSP_SR_TNF)) == 0)
            break; /* TX FIFO full */
        mmio_write32((uintptr_t)spi_reg(SSP_DR), xfer_buf[xfer.tx_pos]);
        ++xfer.tx_pos;
    }
}

/* Drain the RX FIFO into xfer_buf, up to the number of bytes that
 * have been transmitted (full-duplex SPI produces exactly one RX
 * byte per TX byte, so rx_pos can never legitimately exceed
 * tx_pos). Never blocks -- stops as soon as the FIFO reports empty
 * (RNE clear). Advances xfer.rx_pos. */
static void spi_drain_rx_fifo(void)
{
    while (xfer.rx_pos < xfer.tx_pos)
    {
        if ((mmio_read32((uintptr_t)spi_reg(SSP_SR)) & (1 << SSP_SR_RNE)) == 0)
            break; /* RX FIFO empty */
        xfer_buf[xfer.rx_pos] = mmio_read32((uintptr_t)spi_reg(SSP_DR)) & 0xff;
        ++xfer.rx_pos;
    }
}

/* Recompute SSPIMSC from the transfer state. TXIM is unmasked only
 * while there are still TX bytes to write (see the file header for
 * why it must be masked once tx_pos reaches len); RXIM, RTIM and
 * RORIM stay unmasked until every RX byte has been drained. Called
 * after each FIFO service and at transfer start. */
static void spi_update_interrupt_mask(void)
{
    uint32_t mask = 0;

    if (xfer.tx_pos < xfer.len)
        mask |= 1u << SSP_INT_TXIM;
    if (xfer.rx_pos < xfer.len)
        mask |=
            (1u << SSP_INT_RXIM) | (1u << SSP_INT_RTIM) | (1u << SSP_INT_RORIM);

    mmio_write32((uintptr_t)spi_reg(SSP_IMSC), mask);
}

/* Service the SPI interrupt: drain the RX FIFO, refill the TX FIFO,
 * check for receive overrun, clear the receive-timeout interrupt,
 * and recompute the interrupt mask. When the last RX byte has been
 * drained the transfer is complete: all interrupt sources are masked
 * and the state returns to SPI_XFER_IDLE so the main loop sends the
 * reply.
 *
 * Overrun detection race (the bug that caused silent byte loss and
 * deadlock): RORIS in SSPRIS is STICKY -- once an overrun occurs it
 * stays set until explicitly cleared via SSPICR. The old code read
 * SSPMIS, drained, then cleared RORIM. An overrun firing between the
 * status read and the clear was silently discarded: error stayed 0
 * and the driver waited forever for bytes that would never arrive.
 *
 * The fix: NEVER clear RORIM here. Check the sticky RORIS bit after
 * draining; if set, the transfer is aborted with EIO and all
 * interrupts are masked, so the still-asserted RORIS cannot storm
 * the IRQ line. RORIM is cleared only at the next transfer start
 * (spi_start_transfer), by which time the driver is idle and no
 * race is possible. RTIM is still cleared here -- it is also sticky
 * and would storm the IRQ line if left set with RTIM unmasked.
 *
 * Runs only in thread mode (called from the main loop upon receiving
 * an IRQ message), never in interrupt context -- the kernel delivers
 * IRQs as IPC messages. */
static void spi_service_irq(void)
{
    /* Drain whatever the RX FIFO holds, then refill the TX FIFO.
     * Both loops are bounded by the FIFO status flags and never
     * spin. */
    spi_drain_rx_fifo();
    if (xfer.tx_pos < xfer.len)
        spi_fill_tx_fifo();

    /* Check the STICKY raw overrun status AFTER draining. Any
     * overrun since the last transfer start (or since the last
     * check, if the transfer was not aborted) is caught here --
     * there is no read-clear race because RORIS is never cleared
     * in this function. */
    if (mmio_read32((uintptr_t)spi_reg(SSP_RIS)) & (1u << SSP_INT_RORIM))
        xfer.error = EIO;

    /* Clear ONLY the receive-timeout interrupt. RORIM is deliberately
     * left set (see the comment above); it is cleared at the next
     * transfer start. TXIM and RXIM are level-sensitive and deassert
     * on their own once the FIFO levels move out of the trigger
     * band. */
    mmio_write32((uintptr_t)spi_reg(SSP_ICR), 1u << SSP_INT_RTIM);

    /* Complete or abort the transfer.
     *
     * On a receive overrun (xfer.error != 0) bytes were irrecoverably
     * lost: the RP2040 PL022 FIFOs are only 8 entries deep (RP2040
     * datasheet §4.4), and if IRQ delivery latency ever exceeds the
     * time to fill the RX FIFO, the tail of the transfer is dropped.
     * Waiting for the lost bytes would deadlock forever -- the TX
     * FIFO is already empty so no more clock edges (and no more RX
     * bytes) will ever come. Abort immediately and reply with the
     * error so the client can retry. */
    if (xfer.error != 0 ||
        (xfer.rx_pos >= xfer.len && xfer.tx_pos >= xfer.len))
    {
        /* Transfer complete (or aborted by an overrun): mask all
         * sources and return to idle. The main loop detects the
         * state change and replies to the client. */
        mmio_write32((uintptr_t)spi_reg(SSP_IMSC), 0);
        xfer.state = SPI_XFER_IDLE;
        return;
    }

    spi_update_interrupt_mask();
}

/* Defined below; forward-declared for spi_start_transfer()'s stale-RX
 * flush. */
static void spi_wait_idle(void);

/* Kick off an asynchronous full-duplex transfer of the len bytes
 * the kernel has already copied into ipc_buffer. Saves the client
 * thread id for the completion reply, primes the TX FIFO, and
 * unmasks the interrupt sources. Returns without replying -- the
 * reply is sent from the main loop when the transfer completes. */
static void spi_start_transfer(L4_thread_id client, size_t len)
{
    /* Flush any stale data left in the RX FIFO by a previous aborted
     * transfer. When a transfer is aborted due to a receive overrun,
     * the SSP may still have been clocking when interrupts were
     * masked, leaving unread bytes in the RX FIFO. If not flushed,
     * the next transfer would read this stale data as its response.
     * Wait for the SSP to go idle first so no new bytes arrive
     * mid-flush. The RX FIFO is at most 8 entries (RP2040 datasheet
     * §4.4), so the drain loop is inherently bounded. */
    spi_wait_idle();
    while (mmio_read32((uintptr_t)spi_reg(SSP_SR)) & (1 << SSP_SR_RNE))
        (void)mmio_read32((uintptr_t)spi_reg(SSP_DR));

    xfer.state = SPI_XFER_TRANSFERRING;
    xfer.client = client;
    xfer.len = len;
    xfer.tx_pos = 0;
    xfer.rx_pos = 0;
    xfer.error = 0;

    /* Clear any stale pending interrupt status from earlier
     * activity, then prime the TX FIFO and unmask the sources. */
    mmio_write32((uintptr_t)spi_reg(SSP_ICR),
                 (1u << SSP_INT_RTIM) | (1u << SSP_INT_RORIM));

    spi_fill_tx_fifo();
    spi_update_interrupt_mask();
}

/* Prepare the SPI_TRANSFER_RET reply message in the UTCB: a string
 * item carrying the received bytes (which overwrote the TX bytes in
 * ipc_buffer in place). On transfer error an SPI_ERROR reply is
 * prepared instead. Called from the main loop when the IRQ handler
 * has returned the state to SPI_XFER_IDLE. */
static void spi_prepare_transfer_reply(void)
{
    if (xfer.error != 0)
    {
        make_ipc_error(xfer.error);
        return;
    }

    const struct L4_simple_string_item item = {.c = 0,
                                               .type = L4_data_type_string_item,
                                               .compound = 0,
                                               .length = xfer.len,
                                               .ptr = (unsigned)&ipc_buffer};
    L4_load_mr(
        SPI_TRANSFER_RET_OP,
        (L4_msg_tag_t){.u = 0, .t = 2, .flags = 0, .label = SPI_TRANSFER_RET}
            .raw);
    L4_load_string_item(SPI_TRANSFER_RET_STR, &item);
}

/* Wait for any ongoing SPI transfer to finish (BSY flag clear).
 * Must be called before deasserting CS to avoid truncating the last
 * frame.
 *
 * In this interrupt-driven driver the call sites (CS deassert,
 * speed change) are only reached when no transfer is in progress --
 * clients block for the transfer reply before issuing the next
 * request, and requests that arrive mid-transfer are rejected with
 * EBUSY -- so the BSY flag is already clear or clears within a few
 * clock cycles. The poll is bounded to guarantee the driver cannot
 * spin forever on a hardware fault; it is not part of the transfer
 * path. */
static void spi_wait_idle(void)
{
    for (unsigned i = 0; i < SPI_IDLE_POLL_BOUND; ++i)
    {
        if ((mmio_read32((uintptr_t)spi_reg(SSP_SR)) & (1 << SSP_SR_BSY)) == 0)
            return;
    }
}

/* ----- GPIO configuration ----- */

/* GPIOx_CTRL register for the CS pin. Each GPIO has an 8-byte stride
 * in IO_BANK0: status register at +0, ctrl register at +4. */
static inline volatile uint32_t *cs_ctrl_reg(void)
{
    return (volatile uint32_t *)(IO_BANK0_BASE + SPI_PIN_CS * 8 + 4);
}

/* Drive the CS pin. asserted=1 drives low (CS active), asserted=0
 * drives high (CS inactive). Uses the IO_BANK0 OUTOVER override so
 * no SIO peripheral access is needed. */
static void spi_cs_set(int asserted)
{
    uint32_t outover =
        asserted ? GPIO_OUTOVER_FORCE_LOW : GPIO_OUTOVER_FORCE_HIGH;
    mmio_write_masked32((uintptr_t)cs_ctrl_reg(),
                        outover << GPIO_CTRL_OUTOVER_LOW,
                        0b11u << GPIO_CTRL_OUTOVER_LOW);
}

static void spi_gpio_init(void)
{
    /* Do NOT reset io_bank_0/pads_bank0 here: those peripherals are
     * shared with the pl011 UART driver (GPIO0/1), which may already
     * have configured its pins. Resetting them would wipe the UART
     * pin mux and kill serial output. The GPIO subsystem is already
     * out of reset at boot; each driver only configures its own
     * pins. */

    /* SCK, TX, RX -> SPI0 peripheral function (FN1) */
    gpio_set_function(SPI_PIN_SCK, GPIO_FN1);
    gpio_set_function(SPI_PIN_TX, GPIO_FN1);
    gpio_set_function(SPI_PIN_RX, GPIO_FN1);

    /* CS -> SIO function (FN5) so the pad is under software control,
     * then force output-enable and drive high (deasserted) via the
     * OUTOVER/OEOVER override fields. */
    gpio_set_function(SPI_PIN_CS, GPIO_FN5);
    mmio_write_masked32((uintptr_t)cs_ctrl_reg(),
                        GPIO_OEOVER_ENABLE << GPIO_CTRL_OEOVER_LOW,
                        0b11u << GPIO_CTRL_OEOVER_LOW);
    spi_cs_set(0);
}

/* ----- SPI peripheral initialization ----- */

/* Minimal SPI init: reset -> configure mode 0, 8-bit, Motorola frame
 * -> set initial 400 kHz clock -> enable. CS is left deasserted.
 * All interrupt sources stay masked (SSPIMSC = 0) until a transfer
 * unmasks them; the IRQ line itself is enabled by L4_irq_attach()
 * in main(). */
static void spi_init(void)
{
    disable_component(reset_component_spi0);
    enable_component(reset_component_spi0);
    while (!component_ready(reset_component_spi0))
    {
        L4_yield();
    }

    /* Disable SSP while configuring */
    mmio_write32((uintptr_t)spi_reg(SSP_CR1), 0);

    /* CR0: DSS=0111 (8-bit data), FRF=00 (Motorola SPI), SPO=0
     * (CPOL=0), SPH=0 (CPHA=0) -- SPI mode 0 as required by SD
     * cards. SCR stays 0 here; spi_set_speed programs it. */
    mmio_write32((uintptr_t)spi_reg(SSP_CR0), 0b0111u << SSP_CR0_DSS_LOW);

    /* Keep all interrupt sources masked; spi_start_transfer()
     * unmasks them per transfer and spi_service_irq() masks them
     * again on completion. */
    mmio_write32((uintptr_t)spi_reg(SSP_IMSC), 0);

    /* Clear any pending interrupt status */
    mmio_write32((uintptr_t)spi_reg(SSP_ICR),
                 (1u << SSP_INT_RTIM) | (1u << SSP_INT_RORIM));

    /* Program initial clock speed (400 kHz for SD card init) */
    spi_set_speed(SPI_INIT_HZ);

    /* Enable SSP in master mode (MS=0, SSE=1) */
    mmio_write32((uintptr_t)spi_reg(SSP_CR1), 1 << SSP_CR1_SSE);
}

/* ----- IPC-facing implementations ----- */

/* SPI_SET_CS: client sent one untyped word with the desired CS state
 * (0=deasserted/high, 1=asserted/low). Drive the CS GPIO accordingly
 * and reply with an empty acknowledgement. Synchronous: rejected
 * with EBUSY while a transfer is in progress (the main loop checks
 * that before dispatching here). */
static void spi_handle_set_cs(L4_msg_tag_t tag, L4_thread_id from)
{
    (void)from;
    if (tag.u != 1 || tag.t != 0)
    {
        make_ipc_error(EINVAL);
        return;
    }

    unsigned state;
    L4_store_mr(SPI_SET_CS_STATE, &state);

    /* Before deasserting CS, make sure no transfer is still in
     * flight so the last clock edge is not truncated. */
    if (!state)
        spi_wait_idle();

    spi_cs_set(state ? 1 : 0);

    L4_load_mr(
        SPI_SET_CS_RET_OP,
        (L4_msg_tag_t){.u = 0, .t = 0, .flags = 0, .label = SPI_SET_CS_RET}
            .raw);
}

/* SPI_SET_SPEED: client sent one untyped word with the target clock
 * in Hz. Recompute the clock dividers, reprogram the peripheral, and
 * reply with the actual frequency achieved (which is always <= the
 * requested target). Synchronous: rejected with EBUSY while a
 * transfer is in progress (the main loop checks that before
 * dispatching here). */
static void spi_handle_set_speed(L4_msg_tag_t tag, L4_thread_id from)
{
    (void)from;
    if (tag.u != 1 || tag.t != 0)
    {
        make_ipc_error(EINVAL);
        return;
    }

    unsigned target_hz;
    L4_store_mr(SPI_SET_SPEED_HZ, &target_hz);

    if (target_hz == 0)
    {
        make_ipc_error(EINVAL);
        return;
    }

    /* Wait for any in-flight transfer before changing the clock */
    spi_wait_idle();

    uint32_t actual_hz = spi_set_speed(target_hz);

    L4_load_mr(
        SPI_SET_SPEED_RET_OP,
        (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = SPI_SET_SPEED_RET}
            .raw);
    L4_load_mr(SPI_SET_SPEED_RET_HZ, actual_hz);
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
        memcpy(&serv_name, "spi0", sizeof(unsigned));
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
    spi_init();
    spi_gpio_init();

    register_service();

    /* Register this thread as the SPI0 interrupt handler; this also
     * enables IRQ 18 at the NVIC. The SSP interrupt sources stay
     * masked in SSPIMSC until a transfer unmasks them, so no IRQ can
     * fire before the first SPI_TRANSFER. */
    if (L4_irq_attach(SPI0_IRQ) != L4_IRQ_OK)
    {
        /* Fatal: without the IRQ registration transfers cannot make
         * progress and there is no polling fallback. There is no
         * console this driver owns to report the failure on (the
         * pl011 driver owns UART0); park the thread. */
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

        /* Block waiting for a message from any thread: a client
         * request or a kernel-delivered IRQ message. This is the only
         * wait in the driver -- it consumes no CPU while idle, and
         * during a transfer the CPU sleeps between IRQ messages. */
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
             * MR1 holds the IRQ number. Service the hardware (drain
             * RX, refill TX, update the interrupt mask), then re-arm
             * the IRQ line. No reply is sent for the IRQ message
             * itself: the kernel is the sender. If the service
             * completed the transfer, the reply to the client (whose
             * thread id was saved at SPI_TRANSFER time) is sent
             * here. */
            unsigned irq;
            L4_store_mr(1, &irq);
            if (irq == SPI0_IRQ)
            {
                const bool was_transferring =
                    (xfer.state == SPI_XFER_TRANSFERRING);
                if (was_transferring)
                    spi_service_irq();
                /* Always re-arm the line, even for a spurious IRQ
                 * received while idle: the kernel masks the line on
                 * delivery and it stays masked until re-armed. With
                 * all SSP sources masked (SSPIMSC = 0 while idle) a
                 * re-armed line cannot re-fire. */
                L4_irq_unmask(SPI0_IRQ);

                if (was_transferring && xfer.state == SPI_XFER_IDLE)
                {
                    /* The transfer just completed (or failed):
                     * prepare the reply and send it to the client
                     * saved at transfer start. */
                    const L4_thread_id client = xfer.client;
                    xfer.client = L4_NILTHREAD;
                    spi_prepare_transfer_reply();
                    L4_ipc(client, L4_NILTHREAD,
                           L4_timeouts(L4_never, L4_never), &from);
                }
            }
            continue;
        }

        /* Client request. While a transfer is in progress every
         * request is rejected with EBUSY: clients block for the
         * transfer reply before issuing the next request, so this
         * only triggers on misbehaving clients, and letting a
         * CS/speed change or a second transfer interleave with an
         * active transfer would corrupt it. */
        if (xfer.state != SPI_XFER_IDLE)
        {
            make_ipc_error(EBUSY);
        }
        else
        {
            switch (tag.label)
            {
            case SPI_TRANSFER:
            {
                if (tag.u != 0 || tag.t != 2)
                {
                    make_ipc_error(EINVAL);
                    break;
                }

                struct L4_simple_string_item string_item;
                L4_store_string_item(SPI_TRANSFER_TX_BUF, &string_item);

                /* Clamp length to the IPC buffer size to avoid
                 * overflowing ipc_buffer. The kernel already rejected
                 * anything larger than the posted acceptor, so this
                 * is purely defensive. */
                size_t len = string_item.length;
                if (len > IPC_BUFFER_SIZE)
                    len = IPC_BUFFER_SIZE;

                if (len == 0)
                {
                    /* Empty transfer: reply immediately with an empty
                     * string item, no hardware activity needed. */
                    xfer.len = 0;
                    xfer.error = 0;
                    spi_prepare_transfer_reply();
                    break;
                }

                /* Start the asynchronous transfer. No reply is sent
                 * now: the main loop blocks for IRQ messages and
                 * replies to `from` when the transfer completes. */
                spi_start_transfer(from, len);
                continue;
            }
            case SPI_SET_CS:
                spi_handle_set_cs(tag, from);
                break;
            case SPI_SET_SPEED:
                spi_handle_set_speed(tag, from);
                break;
            default:
                make_ipc_error(EINVAL);
                break;
            }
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
