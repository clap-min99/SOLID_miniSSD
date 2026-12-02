#ifndef SOLID_ETHERNET_PORT_H
#define SOLID_ETHERNET_PORT_H

#include <stdbool.h>

void ethernet_port_init_clock(void);
void ethernet_port_start(void);
void ethernet_port_poll(void);
bool ethernet_port_uart_pending(void);

#endif