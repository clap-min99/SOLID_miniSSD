/* F429ZI TCP 시험 펌웨어: Jetson 브리지(--tcp) ↔ HIL ↔ RAM 또는 FTL+GC+NAND */
#include "board.h"
#include "eth_f429.h"
#include "ftl.h"
#include "nand.h"
#include "lwip/init.h"
#include "lwip/timeouts.h"
#include "netif/ethernet.h"
#include "selftest.h"
#include "status_server.h"
#include "tcp_server.h"
#include "uart.h"

#ifndef IP_LAST
#define IP_LAST 2
#endif
#ifndef TCP_PORT
#define TCP_PORT 5000
#endif

static struct netif netif;

uint32_t sys_now(void)
{
    return millis();
}

unsigned int lwip_rand(void)
{
    static uint32_t state = 0x1234567u;
    state = (state ^ cycles()) * 1664525u + 1013904223u;
    return state;
}

void fatal(const char *message)
{
    uart_puts("FATAL ");
    uart_puts(message);
    uart_puts("\r\n");
    for (;;) { }
}

#ifdef BACKEND_NAND
static void storage_init(void)
{
    /* 칩 1개. 새 칩은 먼저 firmware/nand main의 format 명령으로 포맷해야 한다 (여기서는 지우지 않음) */
    if (nand_init() != NAND_OK || nand_probe(0) != NAND_OK || nand_unlock_blocks(0) != NAND_OK)
        fatal("NAND init/probe/unlock");
    solid_err_t e = ftl_init(1);
    uart_puts("FTL BOOT status=0x");
    uart_hex((uint8_t)e);
    uart_puts(e == SOLID_OK ? " READY\r\n" : " (format needed)\r\n");
}
#endif

int main(void)
{
    clock_init();
    uart_init();
    uart_set_pclk1_42mhz();
    uart_puts("\r\nSOLID TCP TEST 192.168.50.2 port 5000 backend=");
#ifdef BACKEND_NAND
    uart_puts("NAND\r\n");
    storage_init();
#else
    uart_puts("RAM\r\n");
#endif

    ip4_addr_t ip, mask, gateway;
    IP4_ADDR(&ip, 192, 168, 50, IP_LAST);
    IP4_ADDR(&mask, 255, 255, 255, 0);
    IP4_ADDR(&gateway, 0, 0, 0, 0);
    lwip_init();
    netif_add(&netif, &ip, &mask, &gateway, NULL, ethif_init, ethernet_input);
    netif_set_default(&netif);
    netif_set_up(&netif);
    uart_puts("PHY ID 0x");
    for (int shift = 24; shift >= 0; shift -= 8)
        uart_hex((uint8_t)(eth_state.phy_id >> shift));
    uart_puts("\r\n");
    tcp_server_start(TCP_PORT);
    status_server_start(TCP_PORT + 1);

    uint32_t link = 0, reported = 0;
    for (;;) {
        ethif_poll(&netif);
        sys_check_timeouts();
        tcp_server_poll();
        status_server_poll();
        if (eth_state.link_up != link) {
            link = eth_state.link_up;
#ifdef SELFTEST
            if (link)
                selftest_start(&ip, TCP_PORT);
#endif
            uart_puts(!link ? "LINK DOWN\r\n" : eth_state.speed100 ? "LINK UP 100M\r\n" : "LINK UP 10M\r\n");
        }
#ifdef SELFTEST
        selftest_poll();
        if (selftest.done != 0 && reported < 2) {
            reported = 2;
            uart_puts(selftest.done == 1 ? "SELFTEST PASS\r\n" : "SELFTEST FAIL\r\n");
        }
#endif
        if (server_stats.commands != 0 && reported == 0) {
            reported = 1;
            uart_puts("FIRST COMMAND DONE\r\n");
        }
    }
}
