#include "spi.h"
#include "stm32f429_regs.h"

_Static_assert(NAND_SPI_BR <= 7U, "SPI1 baud-rate field is 3 bits");

static int wait_flag(uint32_t mask, int set)
{
    unsigned int timeout = 1000000;
    while (((SPI1_SR & mask) != 0) != set)
    {
        if (--timeout == 0)
            return 0;
    }
    return 1;
}

void spi_init(void)
{
    // 1. GPIO, SPI 클록 활성화
    RCC_AHB1ENR |= (1u << 0) | (1u << 1);
    RCC_APB2ENR |= 1u << 12;
    (void)RCC_AHB1ENR;
    (void)RCC_APB2ENR;

    // 2. SPI1 AF5: PA5 SCK, PA6 MISO, PB5 MOSI. PA7 belongs to Ethernet RMII.
    GPIOA_MODER = (GPIOA_MODER & ~(0xFu << 10)) | (0xAu << 10);
    GPIOA_AFRL = (GPIOA_AFRL & ~(0xFFu << 20)) | (0x55u << 20);
    GPIOB_MODER = (GPIOB_MODER & ~(3u << 10)) | (2u << 10);
    GPIOB_AFRL = (GPIOB_AFRL & ~(0xFu << 20)) | (5u << 20);

    // 3. SCK/MOSI 출력 속도 (0 Low 리셋값, 1 Medium, 2 High, 3 Very high)
    GPIOA_OSPEEDR = (GPIOA_OSPEEDR & ~(3u << 10)) | (NAND_SPI_OSPEED << 10);
    GPIOB_OSPEEDR = (GPIOB_OSPEEDR & ~(3u << 10)) | (NAND_SPI_OSPEED << 10);

    // 4. SPI1 리셋 후 해제하여 초기 상태 확보
    // RCC APB2 peripheral reset register
    RCC_APB2RSTR |= 1u << 12;    // SPI1 RST 1: *keep* SPI1 reset
    RCC_APB2RSTR &= ~(1u << 12); // SPI1 RST 0: does not reset SPI1

    // 5. SPI1 통신 방식 설정
    // SPI control register 1
    // SSM(Software slave management): When the SSM bit is set, the NSS pin input is replaced with the value from the SSI bit
    // SSI(Internal slave select): Only when the SSM bit is set. The value of this bit is forced onto the NSS pin and the IO value of the NSS pin is ignored
    // BR(Baud rate control): PCLK2 / 2^(NAND_SPI_BR + 1)
    // MSTR(Master selection): When 1, Master configuration
    SPI1_CR1 = (1u << 9) | (1u << 8) | (NAND_SPI_BR << 3) | (1u << 2);

    // 6. SPI1 활성화
    // SPE(SPI enable): When 1, peripheral enabled
    SPI1_CR1 |= 1u << 6; // SPE: 1
}

int spi_transfer(uint8_t tx)
{
    // 1. check if tx is empty (TXE = 1)
    if (!wait_flag(1u << 1, 1))
        return -1;

    // 2. write data -> SPI H/W generates clock
    SPI1_DR = tx;

    // 3. wait until rx is ready (RXNE = 1)
    if (!wait_flag(1u << 0, 1))
        return -1;

    // 4. read rx
    uint8_t rx = SPI1_DR;

    // 5. wait until communication is done (BSY = 0)
    if (!wait_flag(1u << 7, 0))
        return -1;
    return rx;
}

