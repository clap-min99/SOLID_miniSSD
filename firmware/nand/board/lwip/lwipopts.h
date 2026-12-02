#ifndef LWIPOPTS_H
#define LWIPOPTS_H

/* OS 없이 main 루프에서 lwIP를 돌린다 (인터럽트 없음) */
#define NO_SYS                  1
#define SYS_LIGHTWEIGHT_PROT    0
#define LWIP_NETCONN            0
#define LWIP_SOCKET             0

#define MEM_ALIGNMENT           4
#define MEM_SIZE                (20 * 1024)
#define PBUF_POOL_SIZE          16
#define PBUF_POOL_BUFSIZE       1536

/* 고정 IP, TCP와 ping만 사용 */
#define LWIP_ARP                1
#define LWIP_ICMP               1
#define LWIP_DHCP               0
#define LWIP_UDP                0
#define LWIP_DNS                0
#define LWIP_IGMP               0
#define LWIP_TCP                1

#define TCP_MSS                 1460
#define TCP_WND                 (4 * TCP_MSS)
#define TCP_SND_BUF             (4 * TCP_MSS)
#define TCP_SND_QUEUELEN        16
#define MEMP_NUM_TCP_PCB_LISTEN 4
#define MEMP_NUM_TCP_SEG        32
#define MEMP_NUM_TCP_PCB        12   /* 브리지는 명령마다 새로 연결한다 */

#define LWIP_STATS              0
#define LWIP_PROVIDE_ERRNO      0
#define LWIP_NETIF_LINK_CALLBACK 0

#endif
