#include "nand_internal.h"
#include "spi.h"
#include "stm32f429_regs.h"

enum
{
    GPIO_PORT_E = 4,
};

// NUCLEO-F429ZI CN10: use the same chip indices for one to eight NANDs.
static const nand_cs_t chip_selects[] = {
    {GPIO_PORT_E, 7},  // Chip 0: CN10-20 / D41
    {GPIO_PORT_E, 8},  // Chip 1: CN10-18 / D42
    {GPIO_PORT_E, 9},  // Chip 2: CN10-4  / D6
    {GPIO_PORT_E, 10}, // Chip 3: CN10-24 / D40
    {GPIO_PORT_E, 11}, // Chip 4: CN10-6  / D5
    {GPIO_PORT_E, 12}, // Chip 5: CN10-26 / D39
    {GPIO_PORT_E, 13}, // Chip 6: CN10-10 / D3
    {GPIO_PORT_E, 14}, // Chip 7: CN10-28 / D38
};

// NAND 칩 개수와 CS 핀 테이블의 항목 수가 같은지 검사
_Static_assert(sizeof(chip_selects) / sizeof(chip_selects[0]) == NAND_MAX_CHIPS,
               "Each NAND chip index needs a CS pin");

static bool nand_initialized;
static const uint8_t supported_jedec_ids[][3] = {
    {0xEFu, 0xAAu, 0x21u}, // W25N01GV
};

// NAND 칩 8개의 CS 핀을 비활성 상태(HIGH)의 GPIO 출력으로 초기화
static void cs_init(void)
{
    uint32_t gpio_clocks = 0;
    for (unsigned int chip = 0; chip < NAND_MAX_CHIPS; ++chip)
        gpio_clocks |= 1u << chip_selects[chip].port;

    RCC_AHB1ENR |= gpio_clocks;
    (void)RCC_AHB1ENR;

    for (unsigned int chip = 0; chip < NAND_MAX_CHIPS; ++chip)
    {
        nand_cs_t cs = chip_selects[chip];
        unsigned int mode_shift = 2u * cs.pin;

        // GPIO 출력으로 바꾸기 전 CS HIGH 유지
        GPIO_BSRR(cs.port) = 1u << cs.pin;
        GPIO_OTYPER(cs.port) &= ~(1u << cs.pin);
        GPIO_MODER(cs.port) = (GPIO_MODER(cs.port) & ~(3u << mode_shift)) |
                              (1u << mode_shift);
    }
}

// 범위를 확인한 칩 번호에 해당하는 CS 핀을 반환
nand_cs_t nand_chip_select(uint8_t chip)
{
    return chip_selects[chip];
}

// NAND 통신에 사용할 CS 핀과 SPI를 초기화
nand_result_t nand_init(void)
{
    cs_init();
    spi_init();
    nand_initialized = true;
    return NAND_OK;
}

// JEDEC ID로 확인한 칩을 일반 데이터 영역 읽기에 맞게 설정
static nand_result_t nand_configure_chip(nand_cs_t cs)
{
    // BUSY 해제 대기 후 B0h 설정 레지스터 읽기
    nand_result_t result = nand_wait_ready(cs);
    if (result != NAND_OK)
        return result;

    uint8_t configuration;
    result = nand_get_feature(cs, NAND_REG_CONFIGURATION, &configuration);
    if (result != NAND_OK)
        return result;

    // 기존 값에서 BUF=1, ECC-E=1, OTP-E=0으로 설정값 계산
    uint8_t desired = (uint8_t)((configuration | 0x18u) & ~0x40u);

    // 값이 달라졌을 때만 B0h에 쓰고 재조회로 확인
    if (desired == configuration)
        return NAND_OK;
    return nand_write_configuration(cs, desired);
}

// 지정한 NAND 칩의 JEDEC ID를 읽어 지원 모델인지 확인
// 오류 처리 순서: 인자 검사 -> 초기화 검사 -> SPI 전송 검사 -> JEDEC ID 검사
nand_result_t nand_probe(
    uint8_t chip)
{
    uint8_t jedec_id[3];

    // 1. 칩 번호 범위 확인 (0~7, nand 8개)
    if (chip >= NAND_MAX_CHIPS)
        return NAND_ERR_INVALID_ARG;

    // 2. nand 초기화 확인
    if (!nand_initialized)
        return NAND_ERR_NOT_INITIALIZED;

    nand_cs_t cs = nand_chip_select(chip);
    GPIO_BSRR(cs.port) = 1u << (cs.pin + 16u);

    // 3-1. 0x9F 명령 전송 & 더미 클록 8 전송
    if (spi_transfer(0x9F) < 0 || spi_transfer(0x00) < 0)
        goto timeout;

    // 3-2. JEDEC 3바이트 수신
    for (unsigned int i = 0; i < sizeof(jedec_id); ++i)
    {
        int value = spi_transfer(0x00);
        if (value < 0)
            goto timeout;
        jedec_id[i] = (uint8_t)value;
    }

    GPIO_BSRR(cs.port) = 1u << cs.pin;

    // 4. 실제 JEDEC ID와 예상 ID 비교
    for (unsigned int i = 0;
         i < sizeof(supported_jedec_ids) / sizeof(supported_jedec_ids[0]);
         ++i)
    {
        const uint8_t *expected = supported_jedec_ids[i];
        if (jedec_id[0] == expected[0] &&
            jedec_id[1] == expected[1] &&
            jedec_id[2] == expected[2])
            return nand_configure_chip(cs);
    }

    // 읽은 ID가 지원 목록에 없음
    return NAND_ERR_NO_DEVICE;

timeout:
    GPIO_BSRR(cs.port) = 1u << cs.pin;
    return NAND_ERR_TIMEOUT;
}

enum
{
    NAND_CMD_GET_FEATURE = 0x0F,
    NAND_REG_PROTECTION = 0xA0,
    NAND_PROTECTION_BP_MASK = 0x78u, // BP[3:0] are bits [6:3].
    // Keep the status-poll wire-time budget of 128 polls at 16 MHz / 256,
    // scaled by PCLK2 so a faster clock does not shorten the timeout.
    NAND_READY_POLL_LIMIT = (128U << (7U - NAND_SPI_BR)) * NAND_PCLK2_MHZ / 16U,
};

nand_result_t nand_unlock_blocks(uint8_t chip)
{
    if (chip >= NAND_MAX_CHIPS)
        return NAND_ERR_INVALID_ARG;
    if (!nand_initialized)
        return NAND_ERR_NOT_INITIALIZED;

    nand_cs_t cs = nand_chip_select(chip);
    nand_result_t result = nand_wait_ready(cs);
    if (result != NAND_OK)
        return result;

    uint8_t protection;
    result = nand_get_feature(cs, NAND_REG_PROTECTION, &protection);
    if (result != NAND_OK)
        return result;
    if ((protection & NAND_PROTECTION_BP_MASK) == 0)
        return NAND_OK;

    // Preserve the protection mode and lock settings when clearing BP[3:0].
    const uint8_t command[] = {
        NAND_CMD_SET_FEATURE,
        NAND_REG_PROTECTION,
        (uint8_t)(protection & ~NAND_PROTECTION_BP_MASK),
    };
    result = nand_transfer(cs, command, sizeof(command), NULL, 0);
    if (result != NAND_OK)
        return result;

    result = nand_wait_ready(cs);
    if (result != NAND_OK)
        return result;
    result = nand_get_feature(cs, NAND_REG_PROTECTION, &protection);
    if (result != NAND_OK)
        return result;
    return (protection & NAND_PROTECTION_BP_MASK) == 0 ? NAND_OK : NAND_ERR_WRITE_PROTECTED;
}

// 명령과 데이터를 전송하는 동안 CS를 LOW로 유지
static nand_result_t nand_transaction(nand_cs_t cs, const uint8_t *command,
                                      size_t command_size, const uint8_t *tx,
                                      size_t tx_size, uint8_t *rx, size_t rx_size)
{
    // CS LOW
    GPIO_BSRR(cs.port) = 1u << (cs.pin + 16u);

    // 명령 전송
    for (size_t i = 0; i < command_size; ++i)
    {
        if (spi_transfer(command[i]) < 0)
            goto timeout;
    }

    // 필요한 만큼 데이터 송신
    for (size_t i = 0; i < tx_size; ++i)
    {
        if (spi_transfer(tx[i]) < 0)
            goto timeout;
    }

    // 필요한 만큼 응답 수신
    for (size_t i = 0; i < rx_size; ++i)
    {
        int value = spi_transfer(0x00);
        if (value < 0)
            goto timeout;
        rx[i] = (uint8_t)value;
    }

    GPIO_BSRR(cs.port) = 1u << cs.pin;
    return NAND_OK;

timeout:
    GPIO_BSRR(cs.port) = 1u << cs.pin;
    return NAND_ERR_TIMEOUT;
}

nand_result_t nand_transfer(nand_cs_t cs, const uint8_t *command,
                            size_t command_size, uint8_t *data, size_t data_size)
{
    return nand_transaction(cs, command, command_size, NULL, 0, data, data_size);
}

nand_result_t nand_transfer_write(nand_cs_t cs, const uint8_t *command,
                                  size_t command_size, const uint8_t *data, size_t data_size)
{
    return nand_transaction(cs, command, command_size, data, data_size, NULL, 0);
}

// 지정한 NAND 레지스터에서 값 1바이트를 읽음
nand_result_t nand_get_feature(nand_cs_t cs, uint8_t address, uint8_t *value)
{
    // MOSI 0Fh → 레지스터 주소 → 더미 00h
    // 더미 전송 중 MISO에서 레지스터 값 1B 수신
    const uint8_t command[] = {NAND_CMD_GET_FEATURE, address};
    return nand_transfer(cs, command, sizeof(command), value, 1);
}

// NAND 상태 레지스터를 반복 조회해 BUSY 해제를 기다림
nand_result_t nand_wait_ready(nand_cs_t cs)
{
    // 상태 레지스터 C0h 조회, BUSY(bit 0) = 0까지 대기
    for (unsigned int attempt = 0; attempt < NAND_READY_POLL_LIMIT; ++attempt)
    {
        uint8_t status;
        nand_result_t result = nand_get_feature(cs, NAND_REG_STATUS, &status);
        if (result != NAND_OK)
            return result;
        if ((status & NAND_STATUS_BUSY) == 0)
            return NAND_OK;
    }
    return NAND_ERR_TIMEOUT;
}
