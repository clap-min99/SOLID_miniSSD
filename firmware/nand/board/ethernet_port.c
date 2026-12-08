#include "ethernet_port.h"

#include "eth_f429.h"
#include "uart.h"
#include "../stm32f429_regs.h"
#include "lwip/init.h"
#include "lwip/timeouts.h"
#include "netif/ethernet.h"

#define RCC_CR         REG32(0x40023800u)
#define RCC_PLLCFGR    REG32(0x40023804u)
#define RCC_CFGR       REG32(0x40023808u)
#define FLASH_ACR      REG32(0x40023C00u)
#define SYST_CSR       REG32(0xE000E010u)
#define SYST_RVR       REG32(0xE000E014u)
#define SYST_CVR       REG32(0xE000E018u)
#define SCB_VTOR       REG32(0xE000ED08u)
#define USART3_SR      REG32(0x40004800u)
#define USART3_BRR     REG32(0x40004808u)
#define RCC_APB1ENR    REG32(0x40023840u)
#define PWR_CR         REG32(0x40007000u)
#ifndef SOLID_SYSCLK_MHZ
#define SOLID_SYSCLK_MHZ 168u
#endif
#define SYSCLK_HZ      (SOLID_SYSCLK_MHZ * 1000000u)
#define PCLK1_HZ       (SYSCLK_HZ / 4u)   /* USART3 */
#define UART_BAUD      115200u

#if SOLID_SYSCLK_MHZ == 168u
/* HSI 16 / M16 × N336 / P2 = 168 MHz, Q7. APB1 /4 = 42 MHz, APB2 /2 = 84 MHz. 5 WS.
 * 주의: 배선이 길고 SPI가 두 갈래로 갈라져 있으면 SCK 글리치로 1비트 밀림 읽기 오류가 난다. */
#define PLL_N    336u
#define PLL_P    0u      /* /2 */
#define PLL_Q    7u
#define FLASH_WS 5u
#define APB2_DIV 4u      /* /2 */
#elif SOLID_SYSCLK_MHZ == 64u
/* HSI 16 / M16 × N256 / P4 = 64 MHz. APB1/2 /4 = 16 MHz. 2 WS. (develop 원래 설정) */
#define PLL_N    256u
#define PLL_P    1u      /* /4 */
#define PLL_Q    4u
#define FLASH_WS 2u
#define APB2_DIV 5u      /* /4 */
#else
#error "SOLID_SYSCLK_MHZ must be 64 or 168"
#endif

static volatile uint32_t ticks_ms;
static struct netif netif;

_Noreturn void ethernet_port_fatal(const char *message)
{
    uart_puts("FAIL ETH ");
    uart_puts(message);
    uart_puts("\r\n");
    for (;;) {
    }
}

static void wait_bits(const volatile uint32_t *reg, uint32_t mask, uint32_t expected,
                      const char *error)
{
    for (uint32_t attempt = 0; attempt < 1000000u; ++attempt) {
        if ((*reg & mask) == expected)
            return;
    }
    ethernet_port_fatal(error);
}

void ethernet_port_init_clock(void)
{
    SCB_VTOR = 0x08000000u;

    /* 전압 Scale 1 (168 MHz 동작 조건). PLL이 꺼져 있을 때만 바꿀 수 있다. */
    RCC_APB1ENR |= 1u << 28;
    (void)RCC_APB1ENR;
    PWR_CR |= 3u << 14;

    const uint32_t pll_fields = 0x3Fu | (0x1FFu << 6) | (3u << 16) |
                                (1u << 22) | (0xFu << 24);
    RCC_PLLCFGR = (RCC_PLLCFGR & ~pll_fields) |
                  16u | (PLL_N << 6) | (PLL_P << 16) | (PLL_Q << 24);
    RCC_CR |= 1u << 24;
    wait_bits(&RCC_CR, 1u << 25, 1u << 25, "PLL");

    /* flash wait state, prefetch, I/D 캐시 */
    FLASH_ACR = (FLASH_ACR & ~0xFu) | FLASH_WS | (1u << 8) | (1u << 9) | (1u << 10);
    wait_bits(&FLASH_ACR, 0xFu, FLASH_WS, "FLASH LATENCY");
    RCC_CFGR = (RCC_CFGR & ~((0xFu << 4) | (7u << 10) | (7u << 13) | 3u)) |
               (5u << 10) | (APB2_DIV << 13) | 2u;
    wait_bits(&RCC_CFGR, 3u << 2, 2u << 2, "CLOCK SWITCH");

    /* uart_init()은 리셋 클럭(PCLK1 16 MHz) 기준이라 다시 맞춘다. */
    USART3_BRR = (PCLK1_HZ + UART_BAUD / 2u) / UART_BAUD;

    SYST_RVR = SYSCLK_HZ / 1000u - 1u;
    SYST_CVR = 0u;
    SYST_CSR = 7u;
}

void SysTick_Handler(void)
{
    ++ticks_ms;
}

u32_t sys_now(void)
{
    return ticks_ms;
}

unsigned int lwip_rand(void)
{
    static uint32_t state = 0x01234567u;
    state = (state ^ SYST_CVR) * 1664525u + 1013904223u;
    return state;
}

void ethernet_port_start(void)
{
    ip4_addr_t ip, mask, gateway;
    IP4_ADDR(&ip, 192, 168, 50, 2);
    IP4_ADDR(&mask, 255, 255, 255, 0);
    IP4_ADDR(&gateway, 0, 0, 0, 0);

    lwip_init();
    if (netif_add(&netif, &ip, &mask, &gateway, NULL, ethif_init, ethernet_input) == NULL)
        ethernet_port_fatal("MAC/PHY INIT");

    netif_set_default(&netif);
    netif_set_up(&netif);
    uart_puts("ETH IP 192.168.50.2/24 PHY ID 0x");
    for (int shift = 24; shift >= 0; shift -= 8)
        uart_hex((uint8_t)(eth_state.phy_id >> shift));
    uart_puts("\r\n");
}

void ethernet_port_poll(void)
{
    static bool link_up;
    ethif_poll(&netif);
    sys_check_timeouts();
    if (link_up != (eth_state.link_up != 0u)) {
        link_up = eth_state.link_up != 0u;
        if (!link_up)
            uart_puts("LINK DOWN\r\n");
        else
            uart_puts(eth_state.speed100 ? "LINK UP 100M\r\n" : "LINK UP 10M\r\n");
    }
}

bool ethernet_port_uart_pending(void)
{
    const uint32_t receive_flags = (1u << 5) | 0x0Fu;
    return (USART3_SR & receive_flags) != 0u;
}
