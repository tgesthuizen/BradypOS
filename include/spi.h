#ifndef BRADYPOS_SPI_H
#define BRADYPOS_SPI_H

enum spi_ops
{
    SPI_TRANSFER,   /* Full-duplex transfer */
    SPI_SET_CS,     /* Set chip select (GPIO-based) */
    SPI_SET_SPEED,  /* Set clock speed */
};

enum spi_transfer_args
{
    SPI_TRANSFER_OP,
    SPI_TRANSFER_TX_BUF,  /* string item: TX data */
    SPI_TRANSFER_RX_BUF,  /* string item: RX buffer (same length) */
};

enum spi_set_cs_args
{
    SPI_SET_CS_OP,
    SPI_SET_CS_STATE,     /* 0=deasserted(high), 1=asserted(low) */
};

enum spi_set_speed_args
{
    SPI_SET_SPEED_OP,
    SPI_SET_SPEED_HZ,     /* Target clock in Hz */
};

enum spi_answer_ops
{
    SPI_ERROR,
    SPI_TRANSFER_RET,
    SPI_SET_CS_RET,
    SPI_SET_SPEED_RET,
};

enum spi_transfer_ret_args
{
    SPI_TRANSFER_RET_OP,
    SPI_TRANSFER_RET_STR,
};

enum spi_set_cs_ret_args
{
    SPI_SET_CS_RET_OP,
};

enum spi_set_speed_ret_args
{
    SPI_SET_SPEED_RET_OP,
    SPI_SET_SPEED_RET_HZ,  /* Actual clock achieved */
};

enum spi_error_args
{
    SPI_ERROR_OP,
    SPI_ERROR_ERRNO,
};

#endif
