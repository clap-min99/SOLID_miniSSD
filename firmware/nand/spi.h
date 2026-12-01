#ifndef SPI_H
#define SPI_H

#include <stdint.h>

/* SPI1_CR1.BR: 1 selects PCLK2 / 4, or 4 MHz with the reset clock. */
#ifndef NAND_SPI_BR
#define NAND_SPI_BR 1U
#endif

/* SPI1, PA5/PA6/PB5 AF5, Mode 0, 8-bit, MSB first.
 * Call before starting a transfer; CS is controlled by the caller. */
void spi_init(void);
/* Exchange one byte: returns 0..255, or -1 on timeout. */
int spi_transfer(uint8_t tx);

#endif
