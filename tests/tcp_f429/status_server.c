#include <stdbool.h>

#include "address_mapper.h"
#include "board.h"
#include "ftl.h"
#include "ftl_gc.h"
#include "gc.h"
#include "lwip/tcp.h"
#include "status_server.h"
#include "tcp_server.h"

#define SLOTS 4u
typedef struct {
    struct tcp_pcb *pcb;
    uint32_t since;
    char request;
} slot_t;
static slot_t slots[SLOTS], *active;
static char text[4096];
static uint32_t length, sent;
#ifdef BACKEND_NAND
static uint32_t flush_status = 0xFFFFu;   /* 아직 안 함 */
#endif

static void put(const char *s)
{
    while (*s && length < sizeof(text) - 1u)
        text[length++] = *s++;
}

static void num(const char *before, uint32_t value)
{
    char digits[11], *p = digits + 10;
    *p = 0;
    do {
        *--p = (char)('0' + value % 10u);
        value /= 10u;
    } while (value != 0);
    put(before);
    put(p);
}

static void build(void)
{
    length = sent = 0;
    num("{\"ms\":", millis());
    num(",\"commands\":", server_stats.commands);
    num(",\"writes\":", server_stats.writes_ok);
    num(",\"reads\":", server_stats.reads_ok);
    num(",\"errors\":", server_stats.errors);
#ifdef BACKEND_NAND
    gc_stats_t g;
    gc_get_stats(&g);
    num(",\"backend\":\"nand\",\"free\":", ftl_get_free_block_count());
    num(",\"gc_calls\":", g.collect_calls);
    num(",\"gc_reclaimed\":", g.blocks_reclaimed);
    num(",\"gc_moved\":", g.pages_moved);
    num(",\"gc_move_fail\":", g.move_fail);
    num(",\"gc_erase_fail\":", g.erase_fail);
    num(",\"flush\":", flush_status);
    put(",\"blocks\":[");               /* [상태, 쓴 Page, 유효 Page, Erase 횟수] */
    for (uint16_t b = FTL_FIRST_BLOCK; b < FTL_FIRST_BLOCK + FTL_ACTIVE_BLOCKS_PER_CHIP; ++b) {
        ftl_block_info_t info;
        if (ftl_get_block_info(0, b, &info) != SOLID_OK)
            break;
        put(b == FTL_FIRST_BLOCK ? "[\"" : ",[\"");
        put(info.state == FTL_BLK_FREE ? "FREE" : info.state == FTL_BLK_OPEN ? "OPEN" :
            info.state == FTL_BLK_CLOSED ? "CLOSED" : info.state == FTL_BLK_BAD ? "BAD" : "RESERVED");
        num("\",", info.write_pointer);
        num(",", info.valid_pages);
        num(",", info.erase_count);
        put("]");
    }
    put("]");
#else
    put(",\"backend\":\"ram\",\"blocks\":[]");
#endif
    put(",\"log\":[");
    bool first = true;
    for (uint32_t i = 0; i < LOG_SIZE; ++i) {
        const log_entry_t *e = &command_log[i];
        if (e->seq == 0)
            continue;
        num(first ? "{\"seq\":" : ",{\"seq\":", e->seq);
        first = false;
        num(",\"op\":", e->op);
        num(",\"lpn\":", e->lpn);
        num(",\"status\":", e->status);
        num(",\"us\":", e->us);
        num(",\"ip\":", lwip_ntohl(e->ip));
        nand_addr_t a;
        if (e->ppn != INVALID_PPN && ppn_to_addr(e->ppn, &a)) {
            num(",\"block\":", a.block);
            num(",\"page\":", a.page);
        }
        put("}");
    }
    put("]}\n");
}

static void finish(slot_t *c)
{
    struct tcp_pcb *pcb = c->pcb;
    tcp_recv(pcb, NULL);
    tcp_err(pcb, NULL);
    c->pcb = NULL;
    if (active == c)
        active = NULL;
    if (tcp_close(pcb) != ERR_OK)
        tcp_abort(pcb);
}

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    slot_t *c = arg;
    (void)err;
    if (p == NULL) {
        if (active != c)
            c->request = 'X';
        return ERR_OK;
    }
    if (c->request == 0)
        c->request = (char)pbuf_get_at(p, 0);
    tcp_recved(pcb, p->tot_len);
    pbuf_free(p);
    return ERR_OK;
}

static void on_error(void *arg, err_t err)
{
    slot_t *c = arg;
    (void)err;
    c->pcb = NULL;
    if (active == c)
        active = NULL;
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err)
{
    (void)arg;
    if (err != ERR_OK || pcb == NULL)
        return ERR_VAL;
    for (uint32_t i = 0; i < SLOTS; ++i) {
        slot_t *c = &slots[i];
        if (c->pcb != NULL)
            continue;
        *c = (slot_t){ .pcb = pcb, .since = millis() };
        tcp_arg(pcb, c);
        tcp_recv(pcb, on_recv);
        tcp_err(pcb, on_error);
        return ERR_OK;
    }
    tcp_abort(pcb);
    return ERR_ABRT;
}

void status_server_poll(void)
{
    for (uint32_t i = 0; i < SLOTS; ++i) {
        slot_t *c = &slots[i];
        if (c->pcb == NULL)
            continue;
        if (c->request == 'X' || millis() - c->since > 5000u) {     /* 말없이 붙어 있는 연결 정리 */
            finish(c);
        } else if (active == NULL && c->request != 0) {
#ifdef BACKEND_NAND
            if (c->request == 'F')
                flush_status = ftl_flush();
#endif
            build();
            active = c;                 /* text 버퍼는 하나라 한 명씩 보낸다 */
        }
    }
    if (active == NULL)
        return;
    uint32_t size = length - sent;
    if (size > tcp_sndbuf(active->pcb))
        size = tcp_sndbuf(active->pcb);
    if (size != 0 && tcp_write(active->pcb, text + sent, (u16_t)size, TCP_WRITE_FLAG_COPY) == ERR_OK) {
        sent += size;
        tcp_output(active->pcb);
    }
    if (sent == length)
        finish(active);
}

void status_server_start(uint16_t port)
{
    struct tcp_pcb *pcb = tcp_new();
    if (pcb == NULL || tcp_bind(pcb, IP_ADDR_ANY, port) != ERR_OK)
        fatal("status bind");
    pcb = tcp_listen(pcb);
    if (pcb == NULL)
        fatal("status listen");
    tcp_accept(pcb, on_accept);
}
