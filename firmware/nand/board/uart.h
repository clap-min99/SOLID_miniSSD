#ifndef SOLID_F429_UART_H
#define SOLID_F429_UART_H

#include <stdint.h>

void uart_init(void);
/* 수신할 때까지 기다린다. 수신 오류가 발생하면 -1을 반환한다. */
int uart_read_byte(void);
void uart_puts(const char *text);
void uart_hex(uint8_t value);

#endif
