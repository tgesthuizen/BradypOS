#include <errno.h>
#include <l4/ipc.h>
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

enum
{
    /* Size of the IPC buffer and the string-item acceptor posted to
     * clients; the kernel rejects string items larger than the posted
     * acceptor length. 512 bytes matches the SD card sector size, the
     * primary use case for this driver. */
    IPC_BUFFER_SIZE = 512,
};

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

/* ----- IPC helper buffer & utcb ----- */
extern L4_utcb_t __utcb;
static unsigned char ipc_buffer[IPC_BUFFER_SIZE];

static void make_ipc_error(int err_no)
{
    L4_load_mr(
        0, (L4_msg_tag_t){.u = 1, .t = 0, .flags = 0, .label = SPI_ERROR}.raw);
    L4_load_mr(1, err_no);
}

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
 * of CR0, then re-enables the SSP. Returns the actual frequency. */
static uint32_t spi_set_speed(uint32_t target_hz)
{
    uint32_t cpsdvsr, scr;
    uint32_t actual_hz = spi_compute_dividers(target_hz, &cpsdvsr, &scr);

    /* Disable SSP while changing clock configuration */
    mmio_clear32((uintptr_t)spi_reg(SSP_CR1), 1 << SSP_CR1_SSE);

    /* Program the clock prescale register */
    mmio_write32((uintptr_t)spi_reg(SSP_CPSR), cpsdvsr);

    /* Program SCR (bits 15:8 of CR0), preserving all other fields */
    mmio_write_masked32((uintptr_t)spi_reg(SSP_CR0),
                        scr << SSP_CR0_SCR_LOW, 0xffu << SSP_CR0_SCR_LOW);

    /* Re-enable SSP */
    mmio_set32((uintptr_t)spi_reg(SSP_CR1), 1 << SSP_CR1_SSE);

    return actual_hz;
}

/* Full-duplex SPI transfer of len bytes, done in-place on buf: each
 * byte written to the TX FIFO is simultaneously received from the RX
 * FIFO and stored back over the transmitted byte. Polling only. */
static void spi_transfer_inplace(uint8_t *buf, size_t len)
{
    for (size_t i = 0; i < len; ++i)
    {
        /* Wait for TX FIFO not full */
        while ((mmio_read32((uintptr_t)spi_reg(SSP_SR)) &
                (1 << SSP_SR_TNF)) == 0)
            L4_yield();

        /* Write TX byte; the read below must happen after this write
         * so that buf[i] still holds the byte to transmit. */
        uint8_t tx = buf[i];
        mmio_write32((uintptr_t)spi_reg(SSP_DR), tx);

        /* Wait for RX FIFO not empty */
        while ((mmio_read32((uintptr_t)spi_reg(SSP_SR)) &
                (1 << SSP_SR_RNE)) == 0)
            L4_yield();

        /* Read RX byte back over the TX byte */
        buf[i] = mmio_read32((uintptr_t)spi_reg(SSP_DR)) & 0xff;
    }
}

/* Wait for any ongoing SPI transfer to finish (BSY flag clear).
 * Must be called before deasserting CS to avoid truncating the last
 * frame. */
static void spi_wait_idle(void)
{
    while (mmio_read32((uintptr_t)spi_reg(SSP_SR)) & (1 << SSP_SR_BSY))
        L4_yield();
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
 * -> set initial 400 kHz clock -> enable. CS is left deasserted. */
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

    /* Mask all interrupt sources: this driver is polling-only */
    mmio_write32((uintptr_t)spi_reg(SSP_IMSC), 0);

    /* Clear any pending interrupt status */
    mmio_write32((uintptr_t)spi_reg(SSP_ICR), 0b11u);

    /* Program initial clock speed (400 kHz for SD card init) */
    spi_set_speed(SPI_INIT_HZ);

    /* Enable SSP in master mode (MS=0, SSE=1) */
    mmio_write32((uintptr_t)spi_reg(SSP_CR1), 1 << SSP_CR1_SSE);
}

/* ----- IPC-facing implementations ----- */

/* SPI_TRANSFER: the client sent a single string item carrying the TX
 * bytes; the kernel has already copied them into ipc_buffer via the
 * posted acceptor. We read the string item descriptor back from the
 * MR to learn the transfer length, perform the full-duplex transfer
 * in-place on ipc_buffer (TX bytes are overwritten by RX bytes), wait
 * for the bus to go idle, and reply with a string item carrying the
 * received bytes. */
static void spi_handle_transfer(L4_msg_tag_t tag, L4_thread_id from)
{
    (void)from;
    if (tag.u != 0 || tag.t != 2)
    {
        make_ipc_error(EINVAL);
        return;
    }

    struct L4_simple_string_item string_item;
    L4_store_string_item(SPI_TRANSFER_TX_BUF, &string_item);

    /* Clamp length to the IPC buffer size to avoid overflowing
     * ipc_buffer. The kernel already rejected anything larger than
     * the posted acceptor, so this is purely defensive. */
    size_t len = string_item.length;
    if (len > IPC_BUFFER_SIZE)
        len = IPC_BUFFER_SIZE;

    if (len > 0)
    {
        spi_transfer_inplace(ipc_buffer, len);
        spi_wait_idle();
    }

    const struct L4_simple_string_item item = {.c = 0,
                                               .type =
                                                   L4_data_type_string_item,
                                               .compound = 0,
                                               .length = len,
                                               .ptr = (unsigned)&ipc_buffer};
    L4_load_mr(SPI_TRANSFER_RET_OP,
               (L4_msg_tag_t){.u = 0,
                              .t = 2,
                              .flags = 0,
                              .label = SPI_TRANSFER_RET}
                   .raw);
    L4_load_string_item(SPI_TRANSFER_RET_STR, &item);
}

/* SPI_SET_CS: client sent one untyped word with the desired CS state
 * (0=deasserted/high, 1=asserted/low). Drive the CS GPIO accordingly
 * and reply with an empty acknowledgement. */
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

    L4_load_mr(SPI_SET_CS_RET_OP,
               (L4_msg_tag_t){.u = 0,
                              .t = 0,
                              .flags = 0,
                              .label = SPI_SET_CS_RET}
                   .raw);
}

/* SPI_SET_SPEED: client sent one untyped word with the target clock
 * in Hz. Recompute the clock dividers, reprogram the peripheral, and
 * reply with the actual frequency achieved (which is always <= the
 * requested target). */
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

    L4_load_mr(SPI_SET_SPEED_RET_OP,
               (L4_msg_tag_t){.u = 1,
                              .t = 0,
                              .flags = 0,
                              .label = SPI_SET_SPEED_RET}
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

/* ----- main loop: block for IPC, dispatch, reply ----- */
int main()
{
    spi_init();
    spi_gpio_init();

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
        case SPI_TRANSFER:
            spi_handle_transfer(tag, from);
            break;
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
