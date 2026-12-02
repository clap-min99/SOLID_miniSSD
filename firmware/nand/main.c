#include <stddef.h>

#include "ftl.h"
#include "nand.h"
#include "uart.h"

#ifdef SOLID_TCP_FIRMWARE
#include "board/ethernet_port.h"
#include "tcp_hil.h"
#endif

#ifndef NAND_CHIP_COUNT
#define NAND_CHIP_COUNT 1U
#endif

_Static_assert(NAND_CHIP_COUNT > 0 && NAND_CHIP_COUNT <= NAND_MAX_CHIPS,
               "NAND_CHIP_COUNT must be between 1 and NAND_MAX_CHIPS");

static void log_failure(const char *step, uint8_t result)
{
    uart_puts("FAIL ");
    uart_puts(step);
    uart_puts(" error=0x");
    uart_hex(result);
    uart_puts("\r\n");
}

static bool init_nand(void)
{
    nand_result_t result = nand_init();
    if (result != NAND_OK) {
        log_failure("NAND INIT", result);
        return false;
    }

    for (uint8_t chip = 0; chip < NAND_CHIP_COUNT; ++chip) {
        result = nand_probe(chip);
        if (result != NAND_OK) {
            uart_puts("NAND CHIP=0x");
            uart_hex(chip);
            uart_puts("\r\n");
            log_failure("NAND PROBE", result);
            return false;
        }
        result = nand_unlock_blocks(chip);
        if (result != NAND_OK) {
            uart_puts("NAND CHIP=0x");
            uart_hex(chip);
            uart_puts("\r\n");
            log_failure("NAND UNLOCK", result);
            return false;
        }
    }
    return true;
}

static solid_err_t format_storage(void)
{
    uart_puts("START FTL FORMAT (ERASE MANAGED DATA)\r\n");
    solid_err_t result = ftl_format(NAND_CHIP_COUNT);
    if (result != SOLID_OK) {
        log_failure("FTL FORMAT", result);
        return result;
    }
    uart_puts("PASS FTL FORMAT\r\n");
    return SOLID_OK;
}

static _Noreturn void run_console(bool can_format, bool ready)
{
    const char format_command[] = "format";
    const size_t command_length = sizeof(format_command) - 1U;
    size_t length = 0;
    bool matches = true;
    bool invalid = false;

    (void)ready;
#ifdef SOLID_TCP_FIRMWARE
    if (ready) {
        ethernet_port_start();
        tcp_hil_start();
    }
#endif

    for (;;) {
#ifdef SOLID_TCP_FIRMWARE
        if (ready) {
            ethernet_port_poll();
            if (!ethernet_port_uart_pending())
                continue;
        }
#endif
        int byte = uart_read_byte();
        if (byte == '\r' || byte == '\n') {
            if (invalid) {
                uart_puts("ERR INVALID INPUT\r\n");
            } else if (length != 0) {
                if (!matches || length != command_length) {
                    uart_puts("ERR UNKNOWN COMMAND\r\n");
                } else if (!can_format) {
                    uart_puts("ERR FORMAT UNAVAILABLE\r\n");
                } else if (format_storage() == SOLID_OK) {
                    can_format = false;
                    uart_puts("FTL READY\r\n");
#ifdef SOLID_TCP_FIRMWARE
                    ethernet_port_start();
                    tcp_hil_start();
                    ready = true;
#endif
                }
            }
            length = 0;
            matches = true;
            invalid = false;
        } else if (byte < ' ' || byte > '~' || length == command_length) {
            // 수신 오류나 너무 긴 입력이 있으면 줄 전체를 버린다.
            invalid = true;
        } else if (!invalid) {
            matches = matches && byte == format_command[length];
            ++length;
        }
    }
}

int main(void)
{
    uart_init();
#ifdef SOLID_TCP_FIRMWARE
    ethernet_port_init_clock();
#endif
    uart_puts("SOLID STM32 START\r\n");
    if (!init_nand()) {
        return 1;
    }

    uart_puts("START FTL BOOT\r\n");
    solid_err_t result = ftl_init(NAND_CHIP_COUNT);
    if (result == SOLID_OK) {
        uart_puts("PASS FTL BOOT\r\nFTL READY\r\n");
    } else {
        log_failure("FTL BOOT", result);
        if (result == ERR_FTL_NO_META)
            uart_puts("NO CHECKPOINT\r\n");
        if (result == ERR_FTL_META_CORRUPT)
            uart_puts("CHECKPOINT INVALID OR INCOMPLETE\r\n");
    }

    bool can_format = result == ERR_FTL_NO_META || result == ERR_FTL_META_CORRUPT;
    if (can_format)
        uart_puts("Type format to erase the NAND data area.\r\n");
    run_console(can_format, result == SOLID_OK);
}
