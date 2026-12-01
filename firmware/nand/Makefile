CROSS_COMPILE ?= arm-none-eabi-
NAND_CHIP_COUNT ?= 1
CC := $(CROSS_COMPILE)gcc
SIZE := $(CROSS_COMPILE)size

COMMON_DIR := ../common
FTL_DIR := ../ftl
GC_DIR := ../gc
BOARD_DIR := board
LINKER_SCRIPT := $(BOARD_DIR)/stm32f429zi.ld
BUILD_DIR := build/$(NAND_CHIP_COUNT)-chip
TARGET := $(BUILD_DIR)/solid_stm32.elf

SOURCES := main.c nand.c nand_geometry.c nand_io.c spi.c
SOURCES += $(BOARD_DIR)/startup.s $(BOARD_DIR)/uart_f429zi.c
SOURCES += $(addprefix $(FTL_DIR)/,address_mapper.c ftl.c ftl_alloc.c ftl_bbt.c ftl_checkpoint.c ftl_map.c)
SOURCES += $(GC_DIR)/gc.c
HEADERS := $(wildcard *.h $(BOARD_DIR)/*.h $(COMMON_DIR)/*.h $(FTL_DIR)/*.h $(GC_DIR)/*.h)

CPPFLAGS += -I$(BOARD_DIR) -I$(COMMON_DIR) -I$(FTL_DIR) -I$(GC_DIR) -DNAND_CHIP_COUNT=$(NAND_CHIP_COUNT)
CFLAGS += -mcpu=cortex-m4 -mthumb -mfloat-abi=soft -Og -g3
CFLAGS += -Wall -Wextra -Werror -ffreestanding -fno-builtin -ffunction-sections -fdata-sections
CFLAGS += -Wa,--noexecstack
LDFLAGS += -nostartfiles -T $(LINKER_SCRIPT) -Wl,--gc-sections

.PHONY: all
all: $(TARGET)

$(BUILD_DIR):
	powershell.exe -NoProfile -Command "New-Item -ItemType Directory -Force '$@' | Out-Null"

$(TARGET): Makefile $(SOURCES) $(HEADERS) $(LINKER_SCRIPT) | $(BUILD_DIR)
	"$(CC)" $(CPPFLAGS) $(CFLAGS) $(SOURCES) $(LDFLAGS) -Wl,-Map=$(@:.elf=.map) -o $@
	"$(SIZE)" $@
