/*
 * linux/bridge/bridge.c 의 TCP 프로토콜 서버 (include/protocol.h)
 *   요청: 13B 명령 [+ WRITE면 2,048B]   응답: 4B 완료 [+ READ 성공이면 2,048B]
 * 브리지는 nlb = 0 (2 KiB) 만 보내므로 그것만 지원한다.
 * 명령 처리(HIL → FTL → NAND)는 lwIP 콜백이 아니라 main 루프에서 한 번에 하나씩 한다.
 * Jetson과 PC UI가 같이 붙을 수 있게 연결은 CLIENTS개까지 받는다.
 */
#include <stdbool.h>
#include <string.h>

#include "board.h"
#include "ftl_map.h"
#include "hil.h"
#include "lwip/tcp.h"
#include "tcp_server.h"

#define CLIENTS 4u

typedef struct {
    struct tcp_pcb *pcb;
    struct pbuf *rx;
    bool peer_closed;
    uint32_t reply_size, reply_sent;
    uint8_t reply[SSD_CPL_HEADER_SIZE + SSD_LBA_SIZE];
} client_t;

volatile server_stats_t server_stats;
log_entry_t command_log[LOG_SIZE];

static client_t clients[CLIENTS];
static uint8_t page[SSD_LBA_SIZE];       /* HIL 작업 버퍼 */

static void reset_client(client_t *c)
{
    if (c->rx != NULL)
        pbuf_free(c->rx);
    c->pcb = NULL;
    c->rx = NULL;
    c->peer_closed = false;
    c->reply_size = c->reply_sent = 0;
}

static void close_client(client_t *c)
{
    struct tcp_pcb *pcb = c->pcb;
    tcp_arg(pcb, NULL);
    tcp_recv(pcb, NULL);
    tcp_err(pcb, NULL);
    if (tcp_close(pcb) != ERR_OK)
        tcp_abort(pcb);
    reset_client(c);
}

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    client_t *c = arg;
    (void)pcb;
    if (p == NULL || err != ERR_OK) {
        if (p != NULL)
            pbuf_free(p);
        c->peer_closed = true;  /* main 루프에서 닫는다 */
        return ERR_OK;
    }
    if (c->rx == NULL)
        c->rx = p;
    else
        pbuf_cat(c->rx, p);
    return ERR_OK;
}

static void on_error(void *arg, err_t err)
{
    (void)err;
    reset_client(arg);          /* pcb는 lwIP가 이미 해제했다 */
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err)
{
    (void)arg;
    if (err != ERR_OK || pcb == NULL)
        return ERR_VAL;
    for (uint32_t i = 0; i < CLIENTS; ++i) {
        client_t *c = &clients[i];
        if (c->pcb != NULL)
            continue;
        c->pcb = pcb;
        server_stats.connections++;
        tcp_nagle_disable(pcb);
        tcp_arg(pcb, c);
        tcp_recv(pcb, on_recv);
        tcp_err(pcb, on_error);
        return ERR_OK;
    }
    tcp_abort(pcb);             /* 자리가 없다 */
    return ERR_ABRT;
}

static SSD_Status get_write_block(void *context, uint32_t index, uint8_t *out)
{
    (void)index;
    pbuf_copy_partial(((client_t *)context)->rx, out, SSD_LBA_SIZE, SSD_CMD_HEADER_SIZE);
    return SOLID_OK;
}

static SSD_Status put_read_block(void *context, uint32_t index, const uint8_t *in)
{
    (void)index;
    memcpy(((client_t *)context)->reply + SSD_CPL_HEADER_SIZE, in, SSD_LBA_SIZE);
    return SOLID_OK;
}

static void log_command(const client_t *c, const SSD_Command *command, uint16_t status, uint32_t us)
{
    static uint32_t seq;
    ppn_t ppn = INVALID_PPN;
#ifdef BACKEND_NAND
    if (command->slba < FTL_LOGICAL_PAGE_COUNT)
        (void)ftl_map_get((uint16_t)command->slba, &ppn);
#endif
    command_log[seq % LOG_SIZE] = (log_entry_t){
        .seq = seq + 1u, .lpn = (uint32_t)command->slba, .us = us, .ip = ip_2_ip4(&c->pcb->remote_ip)->addr,
        .status = status, .ppn = ppn, .op = command->op };
    seq++;
}

static void run_command(client_t *c)
{
    uint8_t h[SSD_CMD_HEADER_SIZE];
    if (c->rx == NULL || pbuf_copy_partial(c->rx, h, sizeof(h), 0) != sizeof(h))
        return;

    SSD_Command command = { .op = h[0], .cid = (uint16_t)(h[1] | h[2] << 8),
                            .nlb = (uint16_t)(h[11] | h[12] << 8) };
    for (unsigned i = 0; i < 8; ++i)
        command.slba |= (uint64_t)h[3 + i] << (8u * i);

    const bool write = command.op == SSD_OP_WRITE;
    SSD_Completion completion = { .cid = command.cid };
    const uint32_t start = cycles();
    if (command.nlb != 0) {
        completion.status = ERR_HIL_BAD_FIELD;
        pbuf_free(c->rx);       /* 뒤따르는 길이를 믿을 수 없으니 응답 뒤 연결을 닫는다 */
        c->rx = NULL;
        c->peer_closed = true;
    } else {
        const uint32_t size = sizeof(h) + (write ? SSD_LBA_SIZE : 0u);
        if (c->rx->tot_len < size)
            return;             /* 데이터를 더 기다린다 */
        const hil_block_io_t io = { .context = c, .get_write_block = get_write_block,
                                    .put_read_block = put_read_block };
        completion = hil_handle_command(command, write ? SSD_LBA_SIZE : 0u, page, &io);
        c->rx = pbuf_free_header(c->rx, (u16_t)size);
        tcp_recved(c->pcb, (u16_t)size);
    }
    log_command(c, &command, completion.status, (cycles() - start) / 168u);

    c->reply[0] = (uint8_t)completion.cid;
    c->reply[1] = (uint8_t)(completion.cid >> 8);
    c->reply[2] = (uint8_t)completion.status;
    c->reply[3] = (uint8_t)(completion.status >> 8);
    const bool read_ok = completion.status == SOLID_OK && command.op == SSD_OP_READ;
    c->reply_size = SSD_CPL_HEADER_SIZE + (read_ok ? SSD_LBA_SIZE : 0u);
    c->reply_sent = 0;

    server_stats.commands++;
    server_stats.last_status = completion.status;
    if (completion.status != SOLID_OK)
        server_stats.errors++;
    else if (write)
        server_stats.writes_ok++;
    else
        server_stats.reads_ok++;
}

static void send_reply(client_t *c)
{
    uint32_t size = c->reply_size - c->reply_sent;
    if (size > tcp_sndbuf(c->pcb))
        size = tcp_sndbuf(c->pcb);
    if (size != 0 && tcp_write(c->pcb, c->reply + c->reply_sent, (u16_t)size, TCP_WRITE_FLAG_COPY) == ERR_OK) {
        c->reply_sent += size;
        tcp_output(c->pcb);
    }
    if (c->reply_sent == c->reply_size)
        c->reply_size = c->reply_sent = 0;
}

void tcp_server_poll(void)
{
    for (uint32_t i = 0; i < CLIENTS; ++i) {
        client_t *c = &clients[i];
        if (c->pcb == NULL)
            continue;
        if (c->reply_size == 0)
            run_command(c);
        if (c->reply_size != 0)
            send_reply(c);
        if (c->peer_closed && c->reply_size == 0)
            close_client(c);
    }
}

void tcp_server_start(uint16_t port)
{
    struct tcp_pcb *pcb = tcp_new();
    if (pcb == NULL || tcp_bind(pcb, IP_ADDR_ANY, port) != ERR_OK)
        fatal("tcp bind");
    pcb = tcp_listen(pcb);
    if (pcb == NULL)
        fatal("tcp listen");
    tcp_accept(pcb, on_accept);
}
