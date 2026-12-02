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
#define SYSCLK_HZ      64000000u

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

    /* 리셋 클럭 HSI 16 MHz / 16 × 256 / 4 = 64 MHz. APB1/2는 16 MHz로 유지한다. */
    const uint32_t pll_fields = 0x3Fu | (0x1FFu << 6) | (3u << 16) |
                                (1u << 22) | (0xFu << 24);
    RCC_PLLCFGR = (RCC_PLLCFGR & ~pll_fields) |
                  16u | (256u << 6) | (1u << 16) | (4u << 24);
    RCC_CR |= 1u << 24;
    wait_bits(&RCC_CR, 1u << 25, 1u << 25, "PLL");

    FLASH_ACR = (FLASH_ACR & ~0xFu) | 2u;
    wait_bits(&FLASH_ACR, 0xFu, 2u, "FLASH LATENCY");
    RCC_CFGR = (RCC_CFGR & ~((7u << 10) | (7u << 13) | 3u)) |
               (5u << 10) | (5u << 13) | 2u;
    wait_bits(&RCC_CFGR, 3u << 2, 2u << 2, "CLOCK SWITCH");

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
