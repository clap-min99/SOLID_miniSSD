#include "board.h"
#include "stm32f429xx.h"

#define SYSCLK_HZ 168000000u

/* NUCLEO-F429ZI: ST-LINK MCO 8 MHz가 HSE로 들어온다 (bypass).
 * Ethernet은 HCLK 25 MHz 이상이 필요해서 리셋 클럭(16 MHz)으로는 쓸 수 없다. */
void clock_init(void)
{
    RCC->APB1ENR |= RCC_APB1ENR_PWREN;
    (void)RCC->APB1ENR;
    PWR->CR |= PWR_CR_VOS;                           /* Scale 1: 168 MHz */

    RCC->CR |= RCC_CR_HSEBYP;
    RCC->CR |= RCC_CR_HSEON;
    while (!(RCC->CR & RCC_CR_HSERDY)) { }

    RCC->PLLCFGR = (4u << RCC_PLLCFGR_PLLM_Pos) | (168u << RCC_PLLCFGR_PLLN_Pos) |
                   (0u << RCC_PLLCFGR_PLLP_Pos) | RCC_PLLCFGR_PLLSRC_HSE |
                   (7u << RCC_PLLCFGR_PLLQ_Pos);     /* 8/4*168/2 = 168 MHz */
    RCC->CR |= RCC_CR_PLLON;
    while (!(RCC->CR & RCC_CR_PLLRDY)) { }

    FLASH->ACR = FLASH_ACR_ICEN | FLASH_ACR_DCEN | FLASH_ACR_PRFTEN | FLASH_ACR_LATENCY_5WS;
    while ((FLASH->ACR & FLASH_ACR_LATENCY) != FLASH_ACR_LATENCY_5WS) { }

    RCC->CFGR = RCC_CFGR_HPRE_DIV1 | RCC_CFGR_PPRE1_DIV4 | RCC_CFGR_PPRE2_DIV2;
    RCC->CFGR |= RCC_CFGR_SW_PLL;
    while ((RCC->CFGR & RCC_CFGR_SWS) != RCC_CFGR_SWS_PLL) { }

    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CYCCNT = 0;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
}

uint32_t cycles(void)
{
    return DWT->CYCCNT;
}

uint32_t millis(void)
{
    static uint32_t last, rest, ms;
    uint32_t now = DWT->CYCCNT;
    uint32_t elapsed = now - last;
    last = now;
    ms += elapsed / (SYSCLK_HZ / 1000u);
    rest += elapsed % (SYSCLK_HZ / 1000u);
    if (rest >= SYSCLK_HZ / 1000u) {
        rest -= SYSCLK_HZ / 1000u;
        ms++;
    }
    return ms;
}

/* uart_init()은 PCLK1 16 MHz 기준이라 클럭을 올린 뒤 다시 맞춘다 */
void uart_set_pclk1_42mhz(void)
{
    USART3->BRR = 365u;   /* 42 MHz / 115200 */
}
