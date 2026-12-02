# 실물 NAND에서 FTL 테스트 (NUCLEO-F429ZI + W25N01GV 1개). 사용법은 README.md
#   make        → build/ftl_hw.elf
#   make flash  → SWD로 굽고 리셋 (STM32_Programmer_CLI 필요)
ROOT   = ../../..
CC     = arm-none-eabi-gcc
FTL    = $(ROOT)/firmware/ftl
NAND   = $(ROOT)/firmware/nand
BOARD  = $(NAND)/board
CFLAGS = -mcpu=cortex-m4 -mthumb -Os -Wall -Wextra -ffreestanding -Wa,--noexecstack \
         -I$(ROOT)/firmware/common -I$(FTL) -I$(ROOT)/firmware/gc -I$(BOARD)
SRC    = main.c $(wildcard $(FTL)/*.c) $(ROOT)/firmware/gc/gc.c \
         $(addprefix $(NAND)/,nand.c nand_geometry.c nand_io.c spi.c) \
         $(BOARD)/startup.s $(BOARD)/uart_f429zi.c
OUT    = build/ftl_hw

all: $(OUT).elf

$(OUT).elf: Makefile $(SRC) | build
	$(CC) $(CFLAGS) -nostdlib -T $(BOARD)/stm32f429zi.ld $(SRC) -lgcc -o $@
	arm-none-eabi-size $@

flash: $(OUT).elf
	STM32_Programmer_CLI -c port=SWD -w $(OUT).elf -v -rst -q

build:
	mkdir build

.PHONY: all flash
