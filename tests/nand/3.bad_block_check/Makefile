CROSS_COMPILE ?= arm-none-eabi-
PROGRAMMER ?= STM32_Programmer_CLI
CC := $(CROSS_COMPILE)gcc
SIZE := $(CROSS_COMPILE)size

NAND_DIR := ../../../firmware/nand
NAND_COMMON_DIR := ../../../firmware/common
BOARD_DIR := $(NAND_DIR)/board
LINKER_SCRIPT := $(BOARD_DIR)/stm32f429zi.ld
TARGET := build/bad_block_check.elf
WRITE_TARGET := build/write_check.elf
COMMON_SOURCES := $(BOARD_DIR)/startup.s $(BOARD_DIR)/uart_f429zi.c $(NAND_DIR)/spi.c
COMMON_SOURCES += $(NAND_DIR)/nand.c $(NAND_DIR)/nand_geometry.c $(NAND_DIR)/nand_io.c
SOURCES := main.c $(COMMON_SOURCES)
HEADERS := $(NAND_COMMON_DIR)/nand.h $(BOARD_DIR)/uart.h $(wildcard $(NAND_DIR)/*.h)

CFLAGS := -mcpu=cortex-m4 -mthumb -mfloat-abi=soft -Og -g3
CFLAGS += -Wall -Wextra -Werror -ffreestanding -fno-builtin -ffunction-sections -fdata-sections
CFLAGS += -Wa,--noexecstack
CPPFLAGS += -I$(NAND_COMMON_DIR) -I$(BOARD_DIR)
LDFLAGS := -nostdlib -T $(LINKER_SCRIPT) -Wl,--gc-sections

.PHONY: all run write-check run-write-check
all: $(TARGET)

build:
	powershell.exe -NoProfile -Command "New-Item -ItemType Directory -Force build | Out-Null"

$(TARGET): Makefile $(SOURCES) $(HEADERS) $(LINKER_SCRIPT) | build
	"$(CC)" $(CPPFLAGS) $(CFLAGS) $(SOURCES) $(LDFLAGS) -Wl,-Map=build/bad_block_check.map -o $@
	"$(SIZE)" $@

run: $(TARGET)
	"$(PROGRAMMER)" -c port=SWD -w $(TARGET) -v -rst -q

# Rebuild for each invocation so the binary always uses the explicit block.
write-check: | build
	$(if $(strip $(TEST_BLOCK)),,$(error Set TEST_BLOCK to a block reserved for destructive testing))
	"$(CC)" $(CPPFLAGS) $(CFLAGS) "-DTEST_BLOCK=$(TEST_BLOCK)" write_check.c $(COMMON_SOURCES) $(LDFLAGS) -Wl,-Map=build/write_check.map -o $(WRITE_TARGET)
	"$(SIZE)" $(WRITE_TARGET)

run-write-check: write-check
	"$(PROGRAMMER)" -c port=SWD -w $(WRITE_TARGET) -v -rst -q
