/* SELFTEST=1: LAN선 없이 PHY 루프백으로 보드가 자기 서버에 접속해 쓰기·읽기를 비교한다.
 * 프레임은 MAC DMA → RMII → LAN8742 → RMII → MAC DMA 를 실제로 지나간다. 브리지처럼 명령마다 새 연결 */
#include <stdbool.h>
#include <string.h>

#include "board.h"
#include "lwip/tcp.h"
#include "protocol.h"
#include "selftest.h"

#define PAGES  16u
#define ROUNDS 20u
#define TIMEOUT_MS 3000u

volatile selftest_t selftest;

static ip_addr_t server_ip;
static uint16_t server_port;
static struct tcp_pcb *pcb;
static uint8_t tx[SSD_CMD_HEADER_SIZE + SSD_LBA_SIZE], rx[SSD_CPL_HEADER_SIZE + SSD_LBA_SIZE];
static uint32_t tx_size, rx_size, rx_expected, started, first_start;
static bool running;
static uint32_t step;      /* round * (쓰기 PAGES + 읽기 PAGES) */

static uint8_t pattern(uint32_t lba, uint32_t round, uint32_t i)
{
    return (uint8_t)(lba * 7u + round * 13u + (i ^ (i >> 8)) + 0x5Au);
}

static void drop(void)
{
    if (pcb != NULL) {
        tcp_arg(pcb, NULL); tcp_recv(pcb, NULL); tcp_err(pcb, NULL);
        if (tcp_close(pcb) != ERR_OK)
            tcp_abort(pcb);
        pcb = NULL;
    }
}

static void fail(uint32_t code)
{
    selftest.fail_code = code;
    selftest.fail_step = step;
    selftest.done = 2;
    running = false;
}

static void on_err(void *arg, err_t err)
{
    (void)arg; (void)err;
    pcb = NULL;
    if (running) fail(1);
}

static err_t on_recv(void *arg, struct tcp_pcb *p_pcb, struct pbuf *p, err_t err)
{
    (void)arg; (void)err;
    if (p == NULL)
        return ERR_OK;
    if (rx_size + p->tot_len <= sizeof(rx))
        pbuf_copy_partial(p, rx + rx_size, p->tot_len, 0);
    rx_size += p->tot_len;
    tcp_recved(p_pcb, p->tot_len);
    pbuf_free(p);
    return ERR_OK;
}

static err_t on_connected(void *arg, struct tcp_pcb *p, err_t err)
{
    (void)arg; (void)err;
    if (tcp_write(p, tx, (u16_t)tx_size, TCP_WRITE_FLAG_COPY) != ERR_OK) {
        fail(2);
        return ERR_OK;
    }
    return tcp_output(p);
}

static void start_step(void)
{
    const uint32_t round = step / (2u * PAGES), lba = step % PAGES;
    const bool write = (step / PAGES) % 2u == 0;
    memset(tx, 0, SSD_CMD_HEADER_SIZE);
    tx[0] = write ? SSD_OP_WRITE : SSD_OP_READ;
    tx[1] = (uint8_t)step; tx[2] = (uint8_t)(step >> 8);
    tx[3] = (uint8_t)lba;
    for (uint32_t i = 0; write && i < SSD_LBA_SIZE; ++i)
        tx[SSD_CMD_HEADER_SIZE + i] = pattern(lba, round, i);
    tx_size = SSD_CMD_HEADER_SIZE + (write ? SSD_LBA_SIZE : 0u);
    rx_expected = SSD_CPL_HEADER_SIZE + (write ? 0u : SSD_LBA_SIZE);
    rx_size = 0;
    started = millis();
    pcb = tcp_new();
    if (pcb == NULL) { fail(3); return; }
    tcp_nagle_disable(pcb);
    tcp_recv(pcb, on_recv);
    tcp_err(pcb, on_err);
    if (tcp_connect(pcb, &server_ip, server_port, on_connected) != ERR_OK)
        fail(4);
}

void selftest_start(const ip4_addr_t *ip, uint16_t port)
{
    ip_addr_copy_from_ip4(server_ip, *ip);
    server_port = port;
    running = true;
    first_start = millis();
    start_step();
}

void selftest_poll(void)
{
    if (!running)
        return;
    if (rx_size < rx_expected) {
        if (millis() - started > TIMEOUT_MS) { drop(); fail(5); }
        return;
    }
    const uint32_t round = step / (2u * PAGES), lba = step % PAGES;
    const bool read = rx_expected > SSD_CPL_HEADER_SIZE;
    if (rx_size != rx_expected || rx[0] != (uint8_t)step || rx[1] != (uint8_t)(step >> 8) || rx[2] || rx[3]) {
        drop(); fail(6);
        return;
    }
    for (uint32_t i = 0; read && i < SSD_LBA_SIZE; ++i) {
        if (rx[SSD_CPL_HEADER_SIZE + i] != pattern(lba, round, i)) { drop(); fail(7); return; }
    }
    drop();
    selftest.commands = ++step;
    if (step == 2u * PAGES * ROUNDS) {
        selftest.elapsed_ms = millis() - first_start;
        selftest.done = 1;
        running = false;
        return;
    }
    start_step();
}
