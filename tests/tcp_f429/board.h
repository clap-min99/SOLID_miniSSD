#ifndef TCP_F429_BOARD_H
#define TCP_F429_BOARD_H

#include <stdint.h>

void clock_init(void);          /* HSE 8 MHz → SYSCLK 168, PCLK1 42, PCLK2 84 MHz */
uint32_t millis(void);          /* 25초 안에 한 번은 불러야 한다 (DWT 32비트) */
uint32_t cycles(void);
void uart_set_pclk1_42mhz(void);

#endif
