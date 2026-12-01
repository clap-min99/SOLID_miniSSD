#include "ftl.h"
#include "nand.h"
#include "uart.h"

#ifdef TEST_GC
#include "gc.h"
#endif

static uint8_t written[NAND_PAGE_SIZE];
static uint8_t received[NAND_PAGE_SIZE];

static void print_hex16(uint16_t value)
{
    uart_hex((uint8_t)(value >> 8));
    uart_hex((uint8_t)value);
}

static bool check_result(const char *step, bool success, uint16_t result, uint16_t address)
{
    if (success)
        return true;

    uart_puts("FAIL ");
    uart_puts(step);
    uart_puts(" address=0x");
    print_hex16(address);
    uart_puts(" error=0x");
    print_hex16(result);
    uart_puts("\r\n");
    return false;
}

static bool init_storage(void)
{
    const uint8_t chip = 0;
    nand_result_t result = nand_init();
    if (!check_result("NAND INIT", result == NAND_OK, result, chip))
        return false;

    result = nand_probe(chip);
    if (!check_result("NAND PROBE", result == NAND_OK, result, chip))
        return false;

    result = nand_unlock_blocks(chip);
    if (!check_result("NAND UNLOCK", result == NAND_OK, result, chip))
        return false;

    // This test boots from a scratch NAND. ftl_init() erases its managed area.
    solid_err_t error = ftl_init(1);
    return check_result("FTL INIT", error == SOLID_OK, error, chip);
}

static uint8_t test_byte(uint16_t lpn, uint16_t generation, uint16_t offset)
{
    return (uint8_t)(0xA5U + 3U * lpn + generation + (offset ^ (offset >> 8)));
}

static bool write_pattern(uint16_t lpn, uint16_t generation)
{
    for (uint16_t offset = 0; offset < NAND_PAGE_SIZE; ++offset)
        written[offset] = test_byte(lpn, generation, offset);

    solid_err_t error = ftl_write(lpn, written);
    return check_result("FTL WRITE LPN", error == SOLID_OK, error, lpn);
}

static bool verify_pattern(uint16_t lpn, uint16_t generation)
{
    solid_err_t error = ftl_read(lpn, received);
    if (!check_result("FTL READ LPN", error == SOLID_OK, error, lpn))
        return false;

    for (uint16_t offset = 0; offset < NAND_PAGE_SIZE; ++offset) {
        const uint8_t expected = test_byte(lpn, generation, offset);
        if (received[offset] != expected) {
            uart_puts("FAIL DATA lpn=0x");
            print_hex16(lpn);
            uart_puts(" offset=0x");
            print_hex16(offset);
            uart_puts(" expected=0x");
            uart_hex(expected);
            uart_puts(" actual=0x");
            uart_hex(received[offset]);
            uart_puts("\r\n");
            return false;
        }
    }
    return true;
}

#ifdef TEST_GC
static bool run_check(void)
{
    // Each batch keeps one permanent LPN and overwrites the same 63 LPNs.
    // Once a closed block is reclaimed, its permanent page must be moved.
    const uint16_t rolling_pages = NAND_PAGES_PER_BLOCK - 1U;
    gc_stats_t stats;
    for (uint16_t batch = 0; batch < FTL_ACTIVE_BLOCKS_PER_CHIP; ++batch) {
        uart_puts("GC WRITE batch=0x");
        print_hex16(batch);
        uart_puts("\r\n");
        if (!write_pattern(rolling_pages + batch, 0))
            return false;
        if (batch == 0)
            uart_puts("GC FIRST PAGE WRITTEN\r\n");

        for (uint16_t lpn = 0; lpn < rolling_pages; ++lpn) {
            if (!write_pattern(lpn, batch))
                return false;
        }

        gc_get_stats(&stats);
        if (stats.blocks_reclaimed == 0)
            continue;
        if (stats.pages_moved == 0) {
            uart_puts("FAIL GC NO VALID PAGES MOVED\r\n");
            return false;
        }

        uart_puts("GC RECLAIM DONE; VERIFYING DATA\r\n");
        for (uint16_t index = 0; index <= batch; ++index) {
            if (!verify_pattern(rolling_pages + index, 0))
                return false;
        }
        for (uint16_t lpn = 0; lpn < rolling_pages; ++lpn) {
            if (!verify_pattern(lpn, batch))
                return false;
        }

        uart_puts("PASS FTL GC reclaimed=0x");
        print_hex16((uint16_t)stats.blocks_reclaimed);
        uart_puts(" moved=0x");
        print_hex16((uint16_t)stats.pages_moved);
        uart_puts("\r\n");
        return true;
    }

    uart_puts("FAIL GC NO BLOCKS RECLAIMED\r\n");
    return false;
}
#else
static bool run_check(void)
{
    if (!write_pattern(0, 0) || !verify_pattern(0, 0) ||
        !write_pattern(0, 1) || !verify_pattern(0, 1))
        return false;

    uart_puts("PASS FTL WRITE READ OVERWRITE bytes=2048\r\n");
    return true;
}
#endif

int main(void)
{
    uart_init();
#ifdef TEST_GC
    uart_puts("FTL GC CHECK chip=0\r\n");
#else
    uart_puts("FTL SMOKE CHECK chip=0\r\n");
#endif
    if (!init_storage())
        return 1;

    uart_puts("PASS FTL INIT\r\n");
    return run_check() ? 0 : 1;
}
