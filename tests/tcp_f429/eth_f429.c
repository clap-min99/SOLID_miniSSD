/* NUCLEO-F429ZI 내장 Ethernet (RMII, LAN8742, 폴링) ↔ lwIP */
#include <stdbool.h>
#include <string.h>

#include "eth_f429.h"
#include "board.h"
#include "lwip/etharp.h"
#include "lwip/pbuf.h"
#include "netif/ethernet.h"
#include "stm32f429xx.h"

#define PHY_ADDR   0u
#define RX_COUNT   8u
#define TX_COUNT   4u
#define BUF_SIZE   1536u

typedef struct {
    volatile uint32_t status, control;
    uint8_t *buffer;
    void *next;
} desc_t;

static desc_t rx_desc[RX_COUNT] __attribute__((aligned(4)));
static desc_t tx_desc[TX_COUNT] __attribute__((aligned(4)));
static uint8_t rx_buf[RX_COUNT][BUF_SIZE] __attribute__((aligned(4)));
static uint8_t tx_buf[TX_COUNT][BUF_SIZE] __attribute__((aligned(4)));
static uint32_t rx_i, tx_i;
volatile eth_state_t eth_state;

#define OWN (1u << 31)

static uint16_t phy_read(uint32_t reg)
{
    ETH->MACMIIAR = (PHY_ADDR << 11) | (reg << 6) | ETH_MACMIIAR_CR_Div102 | ETH_MACMIIAR_MB;
    for (uint32_t i = 0; (ETH->MACMIIAR & ETH_MACMIIAR_MB) && i < 1000000u; ++i) { }
    return (uint16_t)ETH->MACMIIDR;
}

static void phy_write(uint32_t reg, uint16_t value)
{
    ETH->MACMIIDR = value;
    ETH->MACMIIAR = (PHY_ADDR << 11) | (reg << 6) | ETH_MACMIIAR_CR_Div102 | ETH_MACMIIAR_MW | ETH_MACMIIAR_MB;
    for (uint32_t i = 0; (ETH->MACMIIAR & ETH_MACMIIAR_MB) && i < 1000000u; ++i) { }
}

static void pin_af11(GPIO_TypeDef *port, unsigned pin)
{
    port->MODER = (port->MODER & ~(3u << (2u * pin))) | (2u << (2u * pin));
    port->OSPEEDR |= 3u << (2u * pin);
    port->PUPDR &= ~(3u << (2u * pin));
    port->OTYPER &= ~(1u << pin);
    port->AFR[pin / 8u] = (port->AFR[pin / 8u] & ~(0xFu << (4u * (pin % 8u)))) | (11u << (4u * (pin % 8u)));
}

static void set_maccr(uint32_t value)
{
    ETH->MACCR = value;
    (void)ETH->MACCR;               /* 4 TX/RX 클럭 지연 */
    for (volatile int i = 0; i < 1000; ++i) { }
}

static void hw_init(const uint8_t mac[6])
{
    RCC->AHB1ENR |= RCC_AHB1ENR_GPIOAEN | RCC_AHB1ENR_GPIOBEN | RCC_AHB1ENR_GPIOCEN | RCC_AHB1ENR_GPIOGEN;
    RCC->APB2ENR |= RCC_APB2ENR_SYSCFGEN;
    (void)RCC->APB2ENR;
    SYSCFG->PMC |= SYSCFG_PMC_MII_RMII_SEL;   /* MAC 클럭을 켜기 전에 RMII 선택 */

    pin_af11(GPIOA, 1); pin_af11(GPIOA, 2); pin_af11(GPIOA, 7);
    pin_af11(GPIOB, 13);
    pin_af11(GPIOC, 1); pin_af11(GPIOC, 4); pin_af11(GPIOC, 5);
    pin_af11(GPIOG, 11); pin_af11(GPIOG, 13);

    RCC->AHB1ENR |= RCC_AHB1ENR_ETHMACEN | RCC_AHB1ENR_ETHMACTXEN | RCC_AHB1ENR_ETHMACRXEN;
    (void)RCC->AHB1ENR;
    RCC->AHB1RSTR |= RCC_AHB1RSTR_ETHMACRST;
    RCC->AHB1RSTR &= ~RCC_AHB1RSTR_ETHMACRST;

    ETH->DMABMR |= ETH_DMABMR_SR;
    for (uint32_t i = 0; ETH->DMABMR & ETH_DMABMR_SR; ++i) {
        if (i > 10000000u)
            fatal("ETH DMA reset (no RMII clock?)");
    }

    phy_write(0, 1u << 15);                    /* PHY 소프트 리셋 */
    uint32_t start = millis();
    while ((phy_read(0) & (1u << 15)) && millis() - start < 500u) { }
    eth_state.phy_id = ((uint32_t)phy_read(2) << 16) | phy_read(3);
#ifdef SELFTEST
    phy_write(0, (1u << 14) | (1u << 13) | (1u << 8));   /* PHY 루프백, 100M 전이중 */
#else
    phy_write(0, (1u << 12) | (1u << 9));      /* 자동 협상 시작 */
#endif

    ETH->MACFFR = 0;                           /* 자기 MAC + broadcast */
    ETH->MACA0HR = (1u << 31) | ((uint32_t)mac[5] << 8) | mac[4];
    ETH->MACA0LR = ((uint32_t)mac[3] << 24) | ((uint32_t)mac[2] << 16) | ((uint32_t)mac[1] << 8) | mac[0];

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
    ETH->DMARDLAR = (uint32_t)rx_desc;
    ETH->DMATDLAR = (uint32_t)tx_desc;
    ETH->DMABMR = ETH_DMABMR_AAB | ETH_DMABMR_FB | ETH_DMABMR_USP |
                  ETH_DMABMR_RDP_32Beat | ETH_DMABMR_PBL_32Beat;
    ETH->DMAOMR = ETH_DMAOMR_RSF | ETH_DMAOMR_TSF;
    ETH->DMAOMR |= ETH_DMAOMR_FTF;
    while (ETH->DMAOMR & ETH_DMAOMR_FTF) { }
    set_maccr(ETH_MACCR_FES | ETH_MACCR_DM | ETH_MACCR_TE | ETH_MACCR_RE);
    ETH->DMAOMR |= ETH_DMAOMR_ST | ETH_DMAOMR_SR;
}

static err_t link_output(struct netif *netif, struct pbuf *p)
{
    (void)netif;
    desc_t *d = &tx_desc[tx_i];
    uint32_t start = cycles();
    while (d->status & OWN) {
        if (!eth_state.link_up || cycles() - start > 1680000u) {   /* 10 ms */
            eth_state.tx_dropped++;
            return ERR_IF;
        }
    }
    if (p->tot_len > BUF_SIZE)
        return ERR_BUF;
    pbuf_copy_partial(p, tx_buf[tx_i], p->tot_len, 0);
    d->control = p->tot_len;
    __DMB();
    d->status = OWN | (1u << 29) | (1u << 28) | (1u << 20);        /* LS, FS, chained */
    __DSB();
    ETH->DMASR = ETH_DMASR_TBUS | ETH_DMASR_TUS;
    ETH->DMATPDR = 0;
    tx_i = (tx_i + 1u) % TX_COUNT;
    eth_state.tx_frames++;
    return ERR_OK;
}

static void poll_link(struct netif *netif)
{
    static uint32_t last;
    if (millis() - last < 500u)
        return;
    last = millis();

    (void)phy_read(1);                          /* 링크 비트는 latch라 두 번 읽는다 */
    uint16_t status = phy_read(1);
    bool up = (status & (1u << 2)) && (status & (1u << 5));
#ifdef SELFTEST
    up = true;
#endif
    if (up && !eth_state.link_up) {
        uint16_t mode = (uint16_t)(phy_read(31) >> 2) & 7u;        /* LAN8742 reg 31 */
#ifdef SELFTEST
        mode = 6u;
#endif
        eth_state.speed100 = (mode & 2u) != 0;
        eth_state.full_duplex = (mode & 4u) != 0;
        uint32_t value = ETH->MACCR & ~(ETH_MACCR_FES | ETH_MACCR_DM);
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
        uint32_t length = (status >> 16) & 0x3FFFu;
        struct pbuf *p = NULL;
        /* 오류 없고 한 Descriptor에 다 들어온 프레임만 (FS, LS, ES) */
        if ((status & (1u << 9)) && (status & (1u << 8)) && !(status & (1u << 15)) && length > 4u) {
            p = pbuf_alloc(PBUF_RAW, (u16_t)(length - 4u), PBUF_POOL);
            if (p != NULL)
                pbuf_take(p, rx_buf[rx_i], (u16_t)(length - 4u));
        }
        __DMB();
        d->status = OWN;
        __DSB();
        if (ETH->DMASR & ETH_DMASR_RBUS) {
            ETH->DMASR = ETH_DMASR_RBUS;
            ETH->DMARPDR = 0;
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
    hw_init(netif->hwaddr);
    return ERR_OK;
}
