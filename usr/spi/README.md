# SPI driver

This is a driver for the ARM PrimeCell SSP (PL022) SPI peripheral,
which is the SPI controller in the RP2040 microcontroller.
The driver currently serves SPI0 and registers as the service "spi0".

## Current implementation state

The driver is in a very early state and transfers data byte by byte
in polling mode, waiting on the TX FIFO not-full and RX FIFO not-empty
status flags for each byte. Interrupts are not used yet.
Chip select is controlled manually through a GPIO pin (GPIO5) using
the IO_BANK0 OUTOVER/OEOVER override fields, so no SIO peripheral
mapping is required in the driver's address space.

## Configuration

Right now the driver hardcodes SPI mode 0 (CPOL=0, CPHA=0), 8-bit data
words, and the Motorola SPI frame format, which is what SD cards
require. The initial clock speed is 400 kHz (per the SD card
specification's 100-400 kHz initialization range); clients can raise
it later with the SPI_SET_SPEED operation (SD cards support up to
25 MHz). The peripheral clock is assumed to be 125 MHz (clk_peri).

GPIO pin assignment for SPI0:
- GPIO2: SCK  (function 1)
- GPIO3: TX   (function 1)
- GPIO4: RX   (function 1)
- GPIO5: CS   (manual output, active low)

## IPC interface

See include/spi.h for the protocol definition. Three operations are
supported:
- SPI_TRANSFER: full-duplex transfer; the client sends a string item
  with the TX bytes and receives a string item with the RX bytes.
- SPI_SET_CS: drive the chip-select GPIO high (0) or low (1).
- SPI_SET_SPEED: set the clock frequency in Hz; the reply carries the
  actual frequency achieved (never above the requested target).
