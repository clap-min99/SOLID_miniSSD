#include "uart.h"

#define REG32(addr) (*(volatile uint32_t *)(addr))
#define RCC_AHB1ENR REG32(0x40023830)
#define RCC_APB1ENR REG32(0x40023840)
#define GPIOD_MODER REG32(0x40020C00)
#define GPIOD_AFRH REG32(0x40020C24)
#define USART3_SR REG32(0x40004800)
#define USART3_DR REG32(0x40004804)
#define USART3_BRR REG32(0x40004808)
#define USART3_CR1 REG32(0x4000480C)

void uart_init(void)
{
    RCC_AHB1ENR |= 1u << 3;
    RCC_APB1ENR |= 1u << 18;
    (void)RCC_AHB1ENR;
    (void)RCC_APB1ENR;

    // NUCLEO-F429ZI ST-LINK VCP uses USART3 TX on PD8 (AF7).
    GPIOD_AFRH = (GPIOD_AFRH & ~0xFu) | 7u;
    GPIOD_MODER = (GPIOD_MODER & ~(3u << 16)) | (2u << 16);

    // The standalone test keeps the reset clock: PCLK1 = HSI = 16 MHz.
    USART3_BRR = 139u;
    USART3_CR1 = (1u << 13) | (1u << 3);
}

void uart_puts(const char *text)
{
    while (*text)
    {
        unsigned int timeout = 1000000;
        while (!(USART3_SR & (1u << 7)))
        {
            if (--timeout == 0)
                return;
        }
        USART3_DR = (uint8_t)*text++;
    }
}

void uart_hex(uint8_t value)
{
    const char hex[] = "0123456789ABCDEF";
    const char text[] = {hex[value >> 4], hex[value & 15u], '\0'};
    uart_puts(text);
}
