#ifndef SELFTEST_H
#define SELFTEST_H
#include <stdint.h>
#include "lwip/ip4_addr.h"
typedef struct { uint32_t done, commands, fail_code, fail_step, elapsed_ms; } selftest_t;   /* done: 1 성공, 2 실패 */
extern volatile selftest_t selftest;
void selftest_start(const ip4_addr_t *ip, uint16_t port);
void selftest_poll(void);
#endif
