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

#define USART_SR_RXNE (1u << 5)
#define USART_SR_RX_ERRORS 0x0Fu

void uart_init(void)
{
    RCC_AHB1ENR |= 1u << 3;
    RCC_APB1ENR |= 1u << 18;
    (void)RCC_AHB1ENR;
    (void)RCC_APB1ENR;

    // ST-LINK 가상 COM 포트는 USART3의 PD8(TX), PD9(RX)를 사용한다.
    GPIOD_AFRH = (GPIOD_AFRH & ~0xFFu) | 0x77u;
    GPIOD_MODER = (GPIOD_MODER & ~(0xFu << 16)) | (0xAu << 16);

    // 리셋 직후 PCLK1은 16 MHz다. 115200 baud, 8N1로 동작한다.
    USART3_BRR = 139u;
    USART3_CR1 = (1u << 13) | (1u << 3) | (1u << 2);
}

int uart_read_byte(void)
{
    uint32_t status;
    do {
        status = USART3_SR;
    } while (!(status & (USART_SR_RXNE | USART_SR_RX_ERRORS)));

    // SR을 읽은 뒤 DR을 읽으면 수신 오류 플래그가 해제된다.
    uint8_t byte = (uint8_t)USART3_DR;
    return (status & USART_SR_RX_ERRORS) ? -1 : byte;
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
