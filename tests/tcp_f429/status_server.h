#ifndef STATUS_SERVER_H
#define STATUS_SERVER_H
#include <stdint.h>
/* UI용 포트. 접속해서 한 글자를 보내면 JSON 한 줄을 돌려주고 닫는다.
 *   'S' 상태   'F' ftl_flush (NAND 버전만) */
void status_server_start(uint16_t port);
void status_server_poll(void);
#endif
