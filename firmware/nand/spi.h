#ifndef SPI_H
#define SPI_H

#include <stdint.h>

/* SPI1_CR1.BR: 1 selects PCLK2 / 4, or 4 MHz with the reset clock. */
#ifndef NAND_SPI_BR
#define NAND_SPI_BR 1U
#endif

/* PCLK2 in MHz: 16 with the reset clock, 84 in the 168 MHz TCP firmware. */
/* SCK/MOSI GPIO output speed: 0 Low (reset value), 1 Medium, 2 High, 3 Very high. */
#ifndef NAND_SPI_OSPEED
#define NAND_SPI_OSPEED 0U
#endif

#ifndef NAND_PCLK2_MHZ
#define NAND_PCLK2_MHZ 16U
#endif

/* SPI1, PA5/PA6/PB5 AF5, Mode 0, 8-bit, MSB first.
 * Call before starting a transfer; CS is controlled by the caller. */
void spi_init(void);
/* Exchange one byte: returns 0..255, or -1 on timeout. */
int spi_transfer(uint8_t tx);

#endif
