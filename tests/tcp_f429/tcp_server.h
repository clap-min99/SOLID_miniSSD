#ifndef TCP_SERVER_H
#define TCP_SERVER_H

#include <stdint.h>

void tcp_server_start(uint16_t port);
void tcp_server_poll(void);   /* main 루프에서 호출. 명령을 HIL로 처리하고 응답을 보낸다 */

typedef struct {
    uint32_t connections, commands, writes_ok, reads_ok, errors, last_status;
} server_stats_t;
extern volatile server_stats_t server_stats;

/* 최근 명령 (UI 표시용) */
#define LOG_SIZE 16u
typedef struct {
    uint32_t seq, lpn, us, ip;
    uint16_t status, ppn;     /* ppn: 처리 뒤 LPN의 위치, 없으면 0xFFFF */
    uint8_t op;
} log_entry_t;
extern log_entry_t command_log[LOG_SIZE];

#endif
