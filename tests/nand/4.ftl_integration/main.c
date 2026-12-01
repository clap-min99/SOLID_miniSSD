#include "ftl.h"
#include "nand.h"
#include "uart.h"

#ifdef TEST_GC
#include "gc.h"
#endif

#ifndef TEST_BOOT
static uint8_t written[NAND_PAGE_SIZE];
#endif
static uint8_t received[NAND_PAGE_SIZE];

static void print_hex16(uint16_t value)
{
    uart_hex((uint8_t)(value >> 8));
    uart_hex((uint8_t)value);
}

static void log_step(const char *status, const char *step)
{
    uart_puts(status);
    uart_puts(" ");
    uart_puts(step);
    uart_puts("\r\n");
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

static bool check_stage(const char *step, uint16_t result, uint16_t address)
{
    if (!check_result(step, result == 0, result, address))
        return false;

    log_step("PASS", step);
    return true;
}

static bool init_storage(void)
{
    const uint8_t chip = 0;
    log_step("START", "NAND INIT");
    nand_result_t result = nand_init();
    if (!check_stage("NAND INIT", result, chip))
        return false;

    log_step("START", "NAND PROBE");
    result = nand_probe(chip);
    if (!check_stage("NAND PROBE", result, chip))
        return false;

#ifdef TEST_BOOT
    log_step("START", "FTL BOOT");
    solid_err_t error = ftl_init(1);
    if (error == ERR_FTL_NO_META)
        uart_puts("FTL BOOT: NO CHECKPOINT\r\n");
    if (error == ERR_FTL_META_CORRUPT)
        uart_puts("FTL BOOT: CHECKPOINT INVALID OR INCOMPLETE\r\n");
    return check_stage("FTL BOOT", error, chip);
#else
    log_step("START", "NAND UNLOCK");
    result = nand_unlock_blocks(chip);
    if (!check_stage("NAND UNLOCK", result, chip))
        return false;

    // 데이터 관리 영역을 포맷하므로 테스트용 NAND에서만 실행한다.
    log_step("START", "FTL FORMAT (ERASE MANAGED DATA)");
    solid_err_t error = ftl_format(1);
    return check_stage("FTL FORMAT", error, chip);
#endif
}

static uint8_t test_byte(uint16_t lpn, uint16_t generation, uint16_t offset)
{
    return (uint8_t)(0xA5U + 3U * lpn + generation + (offset ^ (offset >> 8)));
}

#ifndef TEST_BOOT
static bool write_pattern(uint16_t lpn, uint16_t generation)
{
    for (uint16_t offset = 0; offset < NAND_PAGE_SIZE; ++offset)
        written[offset] = test_byte(lpn, generation, offset);

    solid_err_t error = ftl_write(lpn, written);
    return check_result("FTL WRITE LPN", error == SOLID_OK, error, lpn);
}
#endif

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
#elif defined(TEST_BOOT)
static bool run_check(void)
{
    log_step("START", "VERIFY RESTORED LPN=0x0000");
    if (!verify_pattern(0, 1))
        return false;

    uart_puts("PASS FTL BOOT RESTORED DATA\r\n");
    return true;
}
#else
static bool run_check(void)
{
    log_step("START", "FTL WRITE AND VERIFY LPN=0x0000");
    if (!write_pattern(0, 0) || !verify_pattern(0, 0))
        return false;
    log_step("PASS", "FTL WRITE AND VERIFY");

    log_step("START", "FTL OVERWRITE AND VERIFY LPN=0x0000");
    if (!write_pattern(0, 1) || !verify_pattern(0, 1))
        return false;
    log_step("PASS", "FTL OVERWRITE AND VERIFY");

    log_step("START", "FTL FLUSH");
    solid_err_t error = ftl_flush();
    if (!check_stage("FTL FLUSH", error, 0))
        return false;

    uart_puts("PASS FTL WRITE READ OVERWRITE FLUSH bytes=2048\r\n");
    return true;
}
#endif

int main(void)
{
    uart_init();
#ifdef TEST_GC
    uart_puts("FTL GC CHECK chip=0\r\n");
#elif defined(TEST_BOOT)
    uart_puts("FTL BOOT CHECK chip=0\r\n");
#else
    uart_puts("FTL SMOKE CHECK chip=0\r\n");
#endif
    if (!init_storage())
        return 1;

    return run_check() ? 0 : 1;
}
