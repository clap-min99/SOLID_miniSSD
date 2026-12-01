CROSS_COMPILE ?= arm-none-eabi-
CC := $(CROSS_COMPILE)gcc
SIZE := $(CROSS_COMPILE)size

ROOT := ../../..
COMMON_DIR := $(ROOT)/firmware/common
NAND_DIR := $(ROOT)/firmware/nand
FTL_DIR := $(ROOT)/firmware/ftl
GC_DIR := $(ROOT)/firmware/gc
BOARD_DIR := ../3.bad_block_check
UART_DIR := ../../common/uart
LINKER_SCRIPT := $(BOARD_DIR)/stm32f429zi.ld

SOURCES := main.c $(BOARD_DIR)/startup.s $(BOARD_DIR)/uart_f429zi.c
SOURCES += $(addprefix $(NAND_DIR)/,spi.c nand.c nand_geometry.c nand_io.c)
SOURCES += $(addprefix $(FTL_DIR)/,address_mapper.c ftl.c ftl_alloc.c ftl_bbt.c ftl_checkpoint.c ftl_map.c)
SOURCES += $(GC_DIR)/gc.c
HEADERS := $(wildcard $(COMMON_DIR)/*.h $(NAND_DIR)/*.h $(FTL_DIR)/*.h $(GC_DIR)/*.h) $(UART_DIR)/uart.h

CPPFLAGS += -I$(COMMON_DIR) -I$(FTL_DIR) -I$(GC_DIR) -I$(UART_DIR)
CFLAGS += -mcpu=cortex-m4 -mthumb -mfloat-abi=soft -Og -g3
CFLAGS += -Wall -Wextra -Werror -ffreestanding -fno-builtin -ffunction-sections -fdata-sections
CFLAGS += -Wa,--noexecstack
LDFLAGS += -nostartfiles -T $(LINKER_SCRIPT) -Wl,--gc-sections

.PHONY: all smoke gc-check boot-check
all: smoke gc-check boot-check
smoke: build/ftl_smoke.elf
gc-check: build/ftl_gc_check.elf
boot-check: build/ftl_boot_check.elf

build:
	powershell.exe -NoProfile -Command "New-Item -ItemType Directory -Force build | Out-Null"

build/ftl_gc_check.elf: CPPFLAGS += -DTEST_GC
build/ftl_boot_check.elf: CPPFLAGS += -DTEST_BOOT
build/ftl_smoke.elf build/ftl_gc_check.elf build/ftl_boot_check.elf: Makefile $(SOURCES) $(HEADERS) $(LINKER_SCRIPT) | build
	"$(CC)" $(CPPFLAGS) $(CFLAGS) $(SOURCES) $(LDFLAGS) -Wl,-Map=$(@:.elf=.map) -o $@
	"$(SIZE)" $@
