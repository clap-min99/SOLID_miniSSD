#ifndef ETH_F429_H
#define ETH_F429_H

#include "lwip/netif.h"

err_t ethif_init(struct netif *netif);
void ethif_poll(struct netif *netif);   /* 수신 처리 + 0.5초마다 링크 확인 */

/* 디버거(SWD)로도 볼 수 있는 상태 */
typedef struct {
    uint32_t phy_id;
    uint32_t link_up, speed100, full_duplex;
    uint32_t rx_frames, tx_frames, rx_dropped, tx_dropped;
} eth_state_t;
extern volatile eth_state_t eth_state;

#endif
