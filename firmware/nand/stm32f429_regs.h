#ifndef STM32F429_REGS_H
#define STM32F429_REGS_H

#include <stdint.h>

#define REG32(addr) (*(volatile uint32_t *)(addr))

#define RCC_AHB1ENR REG32(0x40023830)
#define RCC_APB2ENR REG32(0x40023844)
#define RCC_APB2RSTR REG32(0x40023824)

#define GPIO_MODER(port)  REG32(0x40020000u + 0x400u * (port))
#define GPIO_OTYPER(port) REG32(0x40020004u + 0x400u * (port))
#define GPIO_BSRR(port)   REG32(0x40020018u + 0x400u * (port))

#define GPIOA_MODER REG32(0x40020000)
#define GPIOA_AFRL REG32(0x40020020)
#define GPIOB_MODER REG32(0x40020400)
#define GPIOB_AFRL REG32(0x40020420)
#define GPIOA_OSPEEDR REG32(0x40020008)
#define GPIOB_OSPEEDR REG32(0x40020408)

#define SPI1_CR1 REG32(0x40013000)
#define SPI1_SR REG32(0x40013008)
#define SPI1_DR (*(volatile uint8_t *)0x4001300C)

#endif
