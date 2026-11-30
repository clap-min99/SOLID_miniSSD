#include "nand.h"
#include "uart.h"

#include <stddef.h>

#ifndef TEST_BLOCK
#error "Set TEST_BLOCK to a block reserved for destructive testing"
#endif

_Static_assert(TEST_BLOCK >= 0 && TEST_BLOCK < NAND_BLOCKS_PER_CHIP,
               "TEST_BLOCK is outside the NAND block range");

static uint8_t written[NAND_PAGE_SIZE];
static uint8_t received[NAND_PAGE_SIZE];

static void print_hex16(uint16_t value)
{
    uart_hex((uint8_t)(value >> 8));
    uart_hex((uint8_t)value);
}

static bool check_result(const char *step, nand_result_t result)
{
    if (result == NAND_OK)
        return true;

    uart_puts("FAIL ");
    uart_puts(step);
    uart_puts(" error=0x");
    uart_hex((uint8_t)result);
    uart_puts("\r\n");
    return false;
}

static bool check_data(const char *step, const uint8_t *expected, uint8_t fill)
{
    for (uint16_t i = 0; i < NAND_PAGE_SIZE; ++i)
    {
        const uint8_t value = expected == NULL ? fill : expected[i];
        if (received[i] != value)
        {
            uart_puts("FAIL ");
            uart_puts(step);
            uart_puts(" offset=0x");
            print_hex16(i);
            uart_puts(" expected=0x");
            uart_hex(value);
            uart_puts(" actual=0x");
            uart_hex(received[i]);
            uart_puts("\r\n");
            return false;
        }
    }
    return true;
}

int main(void)
{
    // Leave page 0 erased so the factory marker check works on repeated runs.
    const nand_addr_t addr = { .chip = 0, .block = TEST_BLOCK, .page = 1 };
    uart_init();
    uart_puts("NAND WRITE CHECK chip=0 block=0x");
    print_hex16(addr.block);
    uart_puts(" page=1\r\n");

    if (!check_result("INIT", nand_init()) ||
        !check_result("PROBE", nand_probe(addr.chip)))
        return 1;

    bool is_bad;
    if (!check_result("BAD BLOCK CHECK", nand_is_factory_bad_block(addr.chip, addr.block, &is_bad)))
        return 1;
    if (is_bad)
    {
        uart_puts("FAIL BAD BLOCK: erase skipped\r\n");
        return 1;
    }

    if (!check_result("A0H UNLOCK", nand_unlock_blocks(addr.chip)))
        return 1;
    uart_puts("PASS A0H UNLOCK\r\n");

    nand_ecc_t ecc;
    if (!check_result("ERASE", nand_erase_block(addr.chip, addr.block)) ||
        !check_result("READ AFTER ERASE", nand_read_page(addr, received, &ecc)) ||
        !check_data("ERASE VERIFY", NULL, 0xFFu))
        return 1;
    uart_puts("PASS ERASE VERIFY bytes=2048\r\n");

    for (uint16_t i = 0; i < NAND_PAGE_SIZE; ++i)
        written[i] = (uint8_t)(i ^ (i >> 8) ^ 0xA5u);

    if (!check_result("PROGRAM", nand_program_page(addr, written)) ||
        !check_result("READ BACK", nand_read_page(addr, received, &ecc)) ||
        !check_data("DATA COMPARE", written, 0))
        return 1;

    uart_puts("PASS WRITE READ COMPARE bytes=2048 ecc=0x");
    uart_hex((uint8_t)ecc);
    uart_puts("\r\n");
    return 0;
}
