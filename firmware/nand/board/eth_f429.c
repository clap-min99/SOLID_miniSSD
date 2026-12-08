/* NUCLEO-F429ZI 내장 Ethernet (RMII, LAN8742, 폴링) ↔ lwIP */
#include <stdbool.h>
#include <string.h>

#include "eth_f429.h"
#include "../stm32f429_regs.h"
#include "lwip/etharp.h"
#include "lwip/pbuf.h"
#include "netif/ethernet.h"
#include "lwip/sys.h"

#define ETH_MACCR        REG32(0x40028000u)
#define ETH_MACFFR       REG32(0x40028004u)
#define ETH_MACMIIAR     REG32(0x40028010u)
#define ETH_MACMIIDR     REG32(0x40028014u)
#define ETH_MACA0HR      REG32(0x40028040u)
#define ETH_MACA0LR      REG32(0x40028044u)
#define ETH_DMABMR       REG32(0x40029000u)
#define ETH_DMATPDR      REG32(0x40029004u)
#define ETH_DMARPDR      REG32(0x40029008u)
#define ETH_DMARDLAR     REG32(0x4002900Cu)
#define ETH_DMATDLAR     REG32(0x40029010u)
#define ETH_DMASR        REG32(0x40029014u)
#define ETH_DMAOMR       REG32(0x40029018u)
#define RCC_AHB1RSTR     REG32(0x40023810u)
#define SYSCFG_PMC       REG32(0x40013804u)
#define UID_BASE         0x1FFF7A10u

#define ETH_MACMIIAR_MB  (1u << 0)
#define ETH_MACMIIAR_MW  (1u << 1)
#if SOLID_SYSCLK_MHZ == 168u
#define ETH_MII_CLOCK_DIV102 (4u << 2)  /* CR=100: HCLK 150~168 MHz /102 → MDC 약 1.65 MHz */
#else
#define ETH_MII_CLOCK_DIV102 (0u << 2)  /* CR=000: HCLK 60~100 MHz /42 → 64 MHz에서 약 1.52 MHz */
#endif
#define ETH_MACCR_RE     (1u << 2)
#define ETH_MACCR_TE     (1u << 3)
#define ETH_MACCR_DM     (1u << 11)
#define ETH_MACCR_FES    (1u << 14)
#define ETH_DMABMR_SR    (1u << 0)
#define ETH_DMABMR_PBL_32Beat (32u << 8)
#define ETH_DMABMR_FB    (1u << 16)
#define ETH_DMABMR_RDP_32Beat (32u << 17)
#define ETH_DMABMR_USP   (1u << 23)
#define ETH_DMABMR_AAB   (1u << 25)
#define ETH_DMASR_TBUS   (1u << 2)
#define ETH_DMASR_TUS    (1u << 5)
#define ETH_DMASR_RBUS   (1u << 7)
#define ETH_DMAOMR_SR    (1u << 1)
#define ETH_DMAOMR_ST    (1u << 13)
#define ETH_DMAOMR_FTF   (1u << 20)
#define ETH_DMAOMR_TSF   (1u << 21)
#define ETH_DMAOMR_RSF   (1u << 25)

#define PHY_ADDR   0u
#define RX_COUNT   8u
#define TX_COUNT   4u
#define BUF_SIZE   1536u

typedef struct {
    volatile uint32_t status, control;
    uint8_t *buffer;
    void *next;
} desc_t;

_Static_assert(sizeof(desc_t) == 16u, "ETH DMA descriptor layout mismatch");

static desc_t rx_desc[RX_COUNT] __attribute__((aligned(4)));
static desc_t tx_desc[TX_COUNT] __attribute__((aligned(4)));
static uint8_t rx_buf[RX_COUNT][BUF_SIZE] __attribute__((aligned(4)));
static uint8_t tx_buf[TX_COUNT][BUF_SIZE] __attribute__((aligned(4)));
static uint32_t rx_i, tx_i;
volatile eth_state_t eth_state;

#define OWN (1u << 31)

static uint16_t phy_read(uint32_t reg)
{
    ETH_MACMIIAR = (PHY_ADDR << 11) | (reg << 6) | ETH_MII_CLOCK_DIV102 | ETH_MACMIIAR_MB;
    for (uint32_t i = 0; (ETH_MACMIIAR & ETH_MACMIIAR_MB) && i < 1000000u; ++i) { }
    return (ETH_MACMIIAR & ETH_MACMIIAR_MB) ? UINT16_MAX : (uint16_t)ETH_MACMIIDR;
}

static void phy_write(uint32_t reg, uint16_t value)
{
    ETH_MACMIIDR = value;
    ETH_MACMIIAR = (PHY_ADDR << 11) | (reg << 6) | ETH_MII_CLOCK_DIV102 | ETH_MACMIIAR_MW | ETH_MACMIIAR_MB;
    for (uint32_t i = 0; (ETH_MACMIIAR & ETH_MACMIIAR_MB) && i < 1000000u; ++i) { }
}

static void pin_af11(unsigned port, unsigned pin)
{
    const unsigned shift = 2u * pin;
    const unsigned af_shift = 4u * (pin % 8u);
    volatile uint32_t *speed = &REG32(0x40020008u + 0x400u * port);
    volatile uint32_t *pull = &REG32(0x4002000Cu + 0x400u * port);
    volatile uint32_t *af = &REG32(0x40020020u + 0x400u * port + 4u * (pin / 8u));
    *af = (*af & ~(0xFu << af_shift)) | (11u << af_shift);
    *speed |= 3u << shift;
    *pull &= ~(3u << shift);
    GPIO_OTYPER(port) &= ~(1u << pin);
    GPIO_MODER(port) = (GPIO_MODER(port) & ~(3u << shift)) | (2u << shift);
}

static void set_maccr(uint32_t value)
{
    ETH_MACCR = value;
    (void)ETH_MACCR;               /* 4 TX/RX 클럭 지연 */
    for (volatile int i = 0; i < 1000; ++i) { }
}

static err_t hw_init(const uint8_t mac[6])
{
    RCC_AHB1ENR |= (1u << 0) | (1u << 1) | (1u << 2) | (1u << 6);
    RCC_APB2ENR |= (1u << 14);
    (void)RCC_APB2ENR;
    SYSCFG_PMC |= (1u << 23);   /* MAC 클럭을 켜기 전에 RMII 선택 */

    pin_af11(0, 1); pin_af11(0, 2); pin_af11(0, 7);
    pin_af11(1, 13);
    pin_af11(2, 1); pin_af11(2, 4); pin_af11(2, 5);
    pin_af11(6, 11); pin_af11(6, 13);

    RCC_AHB1ENR |= (7u << 25);
    (void)RCC_AHB1ENR;
    RCC_AHB1RSTR |= (1u << 25);
    RCC_AHB1RSTR &= ~(1u << 25);

    ETH_DMABMR |= ETH_DMABMR_SR;
    for (uint32_t i = 0; ETH_DMABMR & ETH_DMABMR_SR; ++i) {
        if (i > 10000000u)
            return ERR_IF;
    }

    phy_write(0, 1u << 15);                    /* PHY 소프트 리셋 */
    uint32_t start = sys_now();
    while ((phy_read(0) & (1u << 15)) && sys_now() - start < 500u) { }
    if (phy_read(0) & (1u << 15))
        return ERR_IF;
    eth_state.phy_id = ((uint32_t)phy_read(2) << 16) | phy_read(3);
    if (eth_state.phy_id == 0u || eth_state.phy_id == UINT32_MAX)
        return ERR_IF;
    phy_write(0, (1u << 12) | (1u << 9));      /* 자동 협상 시작 */

    ETH_MACFFR = 0;                           /* 자기 MAC + broadcast */
    ETH_MACA0HR = (1u << 31) | ((uint32_t)mac[5] << 8) | mac[4];
    ETH_MACA0LR = ((uint32_t)mac[3] << 24) | ((uint32_t)mac[2] << 16) | ((uint32_t)mac[1] << 8) | mac[0];

    for (uint32_t i = 0; i < RX_COUNT; ++i) {
        rx_desc[i].control = (1u << 14) | BUF_SIZE;         /* chained */
        rx_desc[i].buffer = rx_buf[i];
        rx_desc[i].next = &rx_desc[(i + 1u) % RX_COUNT];
        rx_desc[i].status = OWN;
    }
    for (uint32_t i = 0; i < TX_COUNT; ++i) {
        tx_desc[i].buffer = tx_buf[i];
        tx_desc[i].next = &tx_desc[(i + 1u) % TX_COUNT];
        tx_desc[i].status = 0;
    }
    __asm volatile ("dmb" ::: "memory");
    ETH_DMARDLAR = (uint32_t)rx_desc;
    ETH_DMATDLAR = (uint32_t)tx_desc;
    ETH_DMABMR = ETH_DMABMR_AAB | ETH_DMABMR_FB | ETH_DMABMR_USP |
                  ETH_DMABMR_RDP_32Beat | ETH_DMABMR_PBL_32Beat;
    ETH_DMAOMR = ETH_DMAOMR_RSF | ETH_DMAOMR_TSF;
    ETH_DMAOMR |= ETH_DMAOMR_FTF;
    start = sys_now();
    while (ETH_DMAOMR & ETH_DMAOMR_FTF) {
        if (sys_now() - start >= 100u)
            return ERR_IF;
    }
    set_maccr(ETH_MACCR_FES | ETH_MACCR_DM | ETH_MACCR_TE | ETH_MACCR_RE);
    ETH_DMAOMR |= ETH_DMAOMR_ST | ETH_DMAOMR_SR;
    return ERR_OK;
}

static err_t link_output(struct netif *netif, struct pbuf *p)
{
    (void)netif;
    desc_t *d = &tx_desc[tx_i];
    if (!eth_state.link_up)
        return ERR_IF;
    uint32_t start = sys_now();
    while (d->status & OWN) {
        if (sys_now() - start >= 10u) {
            eth_state.tx_dropped++;
            return ERR_IF;
        }
    }
    if (p->tot_len > BUF_SIZE)
        return ERR_BUF;
    pbuf_copy_partial(p, tx_buf[tx_i], p->tot_len, 0);
    d->control = p->tot_len;
    __asm volatile ("dmb" ::: "memory");
    d->status = OWN | (1u << 29) | (1u << 28) | (1u << 20);        /* LS, FS, chained */
    __asm volatile ("dsb" ::: "memory");
    ETH_DMASR = ETH_DMASR_TBUS | ETH_DMASR_TUS;
    ETH_DMATPDR = 0;
    tx_i = (tx_i + 1u) % TX_COUNT;
    eth_state.tx_frames++;
    return ERR_OK;
}

static void poll_link(struct netif *netif)
{
    static uint32_t last;
    if (sys_now() - last < 500u)
        return;
    last = sys_now();

    (void)phy_read(1);                          /* 링크 비트는 latch라 두 번 읽는다 */
    uint16_t status = phy_read(1);
    bool up = status != UINT16_MAX && (status & (1u << 2)) && (status & (1u << 5));
    if (up && !eth_state.link_up) {
        uint16_t mode = (uint16_t)(phy_read(31) >> 2) & 7u;        /* LAN8742 reg 31 */
        eth_state.speed100 = (mode & 2u) != 0;
        eth_state.full_duplex = (mode & 4u) != 0;
        uint32_t value = ETH_MACCR & ~(ETH_MACCR_FES | ETH_MACCR_DM);
        if (eth_state.speed100) value |= ETH_MACCR_FES;
        if (eth_state.full_duplex) value |= ETH_MACCR_DM;
        set_maccr(value);
        eth_state.link_up = 1;
        netif_set_link_up(netif);
    } else if (!up && eth_state.link_up) {
        eth_state.link_up = 0;
        netif_set_link_down(netif);
    }
}

void ethif_poll(struct netif *netif)
{
    poll_link(netif);
    for (uint32_t n = 0; n < RX_COUNT; ++n) {
        desc_t *d = &rx_desc[rx_i];
        uint32_t status = d->status;
        if (status & OWN)
            break;
        __asm volatile ("dmb" ::: "memory");
        uint32_t length = (status >> 16) & 0x3FFFu;
        struct pbuf *p = NULL;
        /* 오류 없고 한 Descriptor에 다 들어온 프레임만 (FS, LS, ES) */
        if ((status & (1u << 9)) && (status & (1u << 8)) && !(status & (1u << 15)) &&
            length > 4u && length <= BUF_SIZE) {
            p = pbuf_alloc(PBUF_RAW, (u16_t)(length - 4u), PBUF_POOL);
            if (p != NULL)
                pbuf_take(p, rx_buf[rx_i], (u16_t)(length - 4u));
        }
        __asm volatile ("dmb" ::: "memory");
        d->status = OWN;
        __asm volatile ("dsb" ::: "memory");
        if (ETH_DMASR & ETH_DMASR_RBUS) {
            ETH_DMASR = ETH_DMASR_RBUS;
            ETH_DMARPDR = 0;
        }
        rx_i = (rx_i + 1u) % RX_COUNT;
        if (p == NULL) {
            eth_state.rx_dropped++;
        } else {
            eth_state.rx_frames++;
            if (netif->input(p, netif) != ERR_OK)
                pbuf_free(p);
        }
    }
}

err_t ethif_init(struct netif *netif)
{
    const uint32_t uid = *(const volatile uint32_t *)UID_BASE ^ *(const volatile uint32_t *)(UID_BASE + 4u) ^
                         *(const volatile uint32_t *)(UID_BASE + 8u);
    netif->hwaddr_len = 6;
    netif->hwaddr[0] = 0x02;                    /* 로컬 관리 주소 */
    netif->hwaddr[1] = 0x50;
    memcpy(&netif->hwaddr[2], &uid, 4);
    netif->name[0] = 's';
    netif->name[1] = 't';
    netif->mtu = 1500;
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET;
    netif->output = etharp_output;
    netif->linkoutput = link_output;
    return hw_init(netif->hwaddr);
}
