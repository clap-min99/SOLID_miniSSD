#include "tcp_hil.h"

#include "../host/hil.h"
#include "board/uart.h"
#include "lwip/tcp.h"
#include "lwip/sys.h"

#include <stdbool.h>
#include <string.h>

#define TCP_HIL_PORT 5000U
#define TCP_HIL_IDLE_POLLS 10U
#define TCP_READ_RESPONSE_SIZE (SSD_CPL_HEADER_SIZE + SSD_TCP_READ_MAX_BLOCKS * SSD_LBA_SIZE)
#define TCP_WRITE_REQUEST_SIZE (SSD_CMD_HEADER_SIZE + SSD_TCP_WRITE_MAX_BLOCKS * SSD_LBA_SIZE)

_Static_assert(SSD_CMD_HEADER_SIZE == 13U, "command layout mismatch");
_Static_assert(SSD_CPL_HEADER_SIZE == 4U, "completion layout mismatch");

/* Read-only SWD telemetry: completed host commands, without UART/TCP traffic. */
#define LIVE_LOG_COUNT 128U
typedef struct {
    uint32_t sequence, time_ms, op, cid, slba_lo, slba_hi, blocks, status;
} live_event_t;
static volatile struct {
    uint32_t count;
    live_event_t event[LIVE_LOG_COUNT];
} solid_live_log;

static void live_record(SSD_Command command, SSD_Completion completion)
{
    uint32_t seq = solid_live_log.count + 1U;
    volatile live_event_t *event = &solid_live_log.event[(seq - 1U) % LIVE_LOG_COUNT];
    event->sequence = 0U;
    event->time_ms = sys_now();
    event->op = command.op;
    event->cid = command.cid;
    event->slba_lo = (uint32_t)command.slba;
    event->slba_hi = (uint32_t)(command.slba >> 32U);
    event->blocks = command.op == SSD_OP_FLUSH ? 0U : GetNlbCount(command.nlb);
    event->status = completion.status;
    event->sequence = seq;
    solid_live_log.count = seq;
}

/* Jetson 브리지는 연결마다 명령 한 건을 처리한다. */
static struct {
    bool active;
    unsigned int idle_polls;
    u16_t received;
    u16_t reply_size;
    u16_t reply_sent;
    /* 한 연결은 요청을 다 받은 뒤에만 응답을 만든다. prepare_reply()가 헤더를
     * 지역 변수로 읽은 다음 응답을 쓰므로 두 버퍼를 겹쳐 RAM을 아낀다. */
    union {
        uint8_t request[TCP_WRITE_REQUEST_SIZE];
        uint8_t reply[TCP_READ_RESPONSE_SIZE];
    };
    uint8_t page[SSD_LBA_SIZE];
} session;

_Static_assert(TCP_WRITE_REQUEST_SIZE <= UINT16_MAX && TCP_READ_RESPONSE_SIZE <= UINT16_MAX,
               "session sizes are u16_t");

static SSD_Status store_read_block(void *context, uint32_t index, const uint8_t *page)
{
    uint8_t *data = context;

    if (index >= SSD_TCP_READ_MAX_BLOCKS)
        return ERR_HIL_BAD_FIELD;
    memcpy(data + index * SSD_LBA_SIZE, page, SSD_LBA_SIZE);
    return SOLID_OK;
}

static SSD_Status load_write_block(void *context, uint32_t index, uint8_t *page)
{
    (void)context;
    if (index >= SSD_TCP_WRITE_MAX_BLOCKS)
        return ERR_HIL_BAD_FIELD;
    memcpy(page, session.request + SSD_CMD_HEADER_SIZE + index * SSD_LBA_SIZE, SSD_LBA_SIZE);
    return SOLID_OK;
}

static void prepare_reply(void)
{
    const uint8_t *wire = session.request;
    SSD_Command command = {
        .op = wire[0],
        .cid = (uint16_t)(wire[1] | ((uint16_t)wire[2] << 8U)),
        .nlb = (uint16_t)(wire[11] | ((uint16_t)wire[12] << 8U)),
    };
    SSD_Completion completion = { .cid = command.cid };
    const hil_block_io_t io = {
        .context = session.reply + SSD_CPL_HEADER_SIZE,
        .get_write_block = load_write_block,
        .put_read_block = store_read_block,
    };

    for (unsigned int i = 0; i < 8U; ++i)
        command.slba |= (uint64_t)wire[3U + i] << (8U * i);

    const uint32_t blocks = GetNlbCount(command.nlb);
    if ((command.op == SSD_OP_READ && blocks > SSD_TCP_READ_MAX_BLOCKS) ||
        (command.op == SSD_OP_WRITE && blocks > SSD_TCP_WRITE_MAX_BLOCKS))
        completion.status = ERR_HIL_BAD_FIELD;
    else
        completion = hil_handle_command(command, session.received - SSD_CMD_HEADER_SIZE,
                                        session.page, &io);

    live_record(command, completion);
    session.reply[0] = (uint8_t)completion.cid;
    session.reply[1] = (uint8_t)(completion.cid >> 8U);
    session.reply[2] = (uint8_t)completion.status;
    session.reply[3] = (uint8_t)(completion.status >> 8U);
    session.reply_size = SSD_CPL_HEADER_SIZE;
    if (completion.status == SOLID_OK && command.op == SSD_OP_READ)
        session.reply_size += GetDataSize(command.nlb);
}

static void client_error(void *arg, err_t error)
{
    (void)arg;
    (void)error;
    session.active = false;
}

static err_t close_client(struct tcp_pcb *pcb);

static err_t send_reply(struct tcp_pcb *pcb)
{
    if (session.reply_size == 0U)
        return ERR_OK;

    while (session.reply_sent < session.reply_size && tcp_sndbuf(pcb) != 0U) {
        u16_t bytes = session.reply_size - session.reply_sent;
        if (bytes > tcp_sndbuf(pcb))
            bytes = tcp_sndbuf(pcb);
        if (bytes > tcp_mss(pcb))
            bytes = tcp_mss(pcb);
        const err_t result = tcp_write(pcb, session.reply + session.reply_sent, bytes,
                                       TCP_WRITE_FLAG_COPY);
        if (result == ERR_MEM)
            break;
        if (result != ERR_OK) {
            tcp_abort(pcb);
            return ERR_ABRT;
        }
        session.reply_sent += bytes;
        session.idle_polls = 0U;
    }
    (void)tcp_output(pcb);

    if (session.reply_sent == session.reply_size)
        return close_client(pcb);
    return ERR_OK;
}

static err_t client_sent(void *arg, struct tcp_pcb *pcb, u16_t bytes)
{
    (void)arg;
    (void)bytes;
    session.idle_polls = 0U;
    return send_reply(pcb);
}

static err_t client_poll(void *arg, struct tcp_pcb *pcb)
{
    (void)arg;
    if (++session.idle_polls >= TCP_HIL_IDLE_POLLS) {
        tcp_abort(pcb);
        return ERR_ABRT;
    }
    return send_reply(pcb);
}

static err_t client_receive(void *arg, struct tcp_pcb *pcb, struct pbuf *packet,
                            err_t error)
{
    (void)arg;
    if (packet == NULL)
        return session.reply_size != 0U ? send_reply(pcb) : close_client(pcb);

    const u16_t bytes = packet->tot_len;
    if (error != ERR_OK || session.reply_size != 0U ||
        bytes > sizeof(session.request) - session.received ||
        pbuf_copy_partial(packet, session.request + session.received, bytes, 0U) != bytes) {
        pbuf_free(packet);
        tcp_abort(pcb);
        return ERR_ABRT;
    }

    session.received += bytes;
    session.idle_polls = 0U;
    tcp_recved(pcb, bytes);
    pbuf_free(packet);
    if (session.received < SSD_CMD_HEADER_SIZE)
        return ERR_OK;

    const uint8_t *wire = session.request;
    const uint16_t nlb = (uint16_t)(wire[11] | ((uint16_t)wire[12] << 8U));
    uint32_t expected = SSD_CMD_HEADER_SIZE;
    /* READ, FLUSH and DISCARD are header-only requests. */
    if (wire[0] == SSD_OP_WRITE && GetNlbCount(nlb) <= SSD_TCP_WRITE_MAX_BLOCKS)
        expected += GetDataSize(nlb);
    if (session.received < expected)
        return ERR_OK;
    if (session.received > expected) {
        tcp_abort(pcb);
        return ERR_ABRT;
    }

    prepare_reply();
    return send_reply(pcb);
}

static void set_client_callbacks(struct tcp_pcb *pcb)
{
    tcp_recv(pcb, client_receive);
    tcp_sent(pcb, client_sent);
    tcp_poll(pcb, client_poll, 2U);
    tcp_err(pcb, client_error);
}

static err_t close_client(struct tcp_pcb *pcb)
{
    tcp_recv(pcb, NULL);
    tcp_sent(pcb, NULL);
    tcp_poll(pcb, NULL, 0U);
    tcp_err(pcb, NULL);
    const err_t result = tcp_close(pcb);
    if (result == ERR_MEM) {
        set_client_callbacks(pcb);
        return ERR_OK;
    }
    session.active = false;
    if (result != ERR_OK) {
        tcp_abort(pcb);
        return ERR_ABRT;
    }
    return ERR_OK;
}

static err_t client_accept(void *arg, struct tcp_pcb *pcb, err_t error)
{
    (void)arg;
    if (pcb == NULL || error != ERR_OK)
        return ERR_VAL;
    if (session.active) {
        tcp_abort(pcb);
        return ERR_ABRT;
    }

    session.active = true;
    session.idle_polls = 0U;
    session.received = 0U;
    session.reply_size = 0U;
    session.reply_sent = 0U;
    set_client_callbacks(pcb);
    return ERR_OK;
}

void tcp_hil_start(void)
{
    struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_V4);
    if (pcb == NULL) {
        uart_puts("FAIL TCP NEW\r\n");
        return;
    }
    if (tcp_bind(pcb, IP_ADDR_ANY, TCP_HIL_PORT) != ERR_OK) {
        tcp_abort(pcb);
        uart_puts("FAIL TCP BIND\r\n");
        return;
    }

    struct tcp_pcb *listener = tcp_listen(pcb);
    if (listener == NULL) {
        tcp_abort(pcb);
        uart_puts("FAIL TCP LISTEN\r\n");
        return;
    }

    tcp_accept(listener, client_accept);
    uart_puts("TCP LISTEN 5000\r\n");
}
