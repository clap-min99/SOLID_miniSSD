# F429ZI TCP 시험 펌웨어
#   mingw32-make                  RAM 저장 (NAND 안 씀)
#   mingw32-make BACKEND=nand     HIL → FTL+GC → NAND (칩 1개, 미리 포맷 필요)
#   mingw32-make SELFTEST=1       LAN선 없이 PHY 루프백 자가 시험
#   mingw32-make run              빌드 후 보드에 굽기
# lwIP와 CMSIS는 저장소에 넣지 않고 STM32Cube F4 패키지에서 가져온다.
CROSS_COMPILE ?= arm-none-eabi-
PROGRAMMER ?= STM32_Programmer_CLI
CUBE ?= $(subst \,/,$(USERPROFILE))/STM32Cube/Repository/STM32Cube_FW_F4_V1.28.3
BACKEND ?= ram
# 84 MHz / 2^(SPI_BR+1): 4 = 2.6, 3 = 5.25, 2 = 10.5, 1 = 21 MHz
SPI_BR ?= 4
CC := $(CROSS_COMPILE)gcc

ROOT := ../..
FW := $(ROOT)/firmware
LWIP := $(CUBE)/Middlewares/Third_Party/LwIP/src
SELFTEST ?= 0
TARGET := build/tcp_$(BACKEND)$(if $(filter 1,$(SELFTEST)),_selftest).elf

SOURCES := main.c board.c eth_f429.c tcp_server.c status_server.c $(FW)/ftl/address_mapper.c
SOURCES += $(FW)/nand/board/startup.s $(FW)/nand/board/uart_f429zi.c $(FW)/host/hil.c
SOURCES += $(addprefix $(LWIP)/core/,def.c inet_chksum.c init.c ip.c mem.c memp.c netif.c pbuf.c tcp.c tcp_in.c tcp_out.c timeouts.c)
SOURCES += $(addprefix $(LWIP)/core/ipv4/,etharp.c icmp.c ip4.c ip4_addr.c ip4_frag.c)
SOURCES += $(LWIP)/netif/ethernet.c

ifeq ($(BACKEND),nand)
SOURCES += $(addprefix $(FW)/nand/,spi.c nand.c nand_geometry.c nand_io.c)
SOURCES += $(addprefix $(FW)/ftl/,ftl.c ftl_alloc.c ftl_bbt.c ftl_checkpoint.c ftl_map.c)
SOURCES += $(FW)/gc/gc.c
# PCLK2 84 MHz / 32 = 2.6 MHz (기본값 /4 는 21 MHz가 되어 버린다)
DEFINES := -DBACKEND_NAND -DNAND_SPI_BR=$(SPI_BR)U
else ifeq ($(BACKEND),ram)
SOURCES += ram_ftl.c
else
$(error BACKEND must be ram or nand)
endif

ifeq ($(SELFTEST),1)
DEFINES += -DSELFTEST
SOURCES += selftest.c
endif

INCLUDES := -I. -Ilwip -I$(ROOT)/include -I$(FW)/common -I$(FW)/ftl -I$(FW)/gc -I$(FW)/host -I$(FW)/nand -I$(FW)/nand/board
INCLUDES += -isystem $(LWIP)/include -isystem $(CUBE)/Drivers/CMSIS/Include
INCLUDES += -isystem $(CUBE)/Drivers/CMSIS/Device/ST/STM32F4xx/Include
CFLAGS := -std=gnu11 -mcpu=cortex-m4 -mthumb -mfloat-abi=soft -O2 -g3 -Wall -Wextra
CFLAGS += -ffreestanding -ffunction-sections -fdata-sections -Wa,--noexecstack
LDFLAGS := -nostartfiles --specs=nano.specs --specs=nosys.specs -T $(FW)/nand/board/stm32f429zi.ld -Wl,--gc-sections

.PHONY: all run clean
all: $(TARGET)

build:
	powershell.exe -NoProfile -Command "New-Item -ItemType Directory -Force build | Out-Null"

$(TARGET): Makefile $(SOURCES) $(wildcard *.h lwip/*.h lwip/arch/*.h) | build
	"$(CC)" $(DEFINES) $(INCLUDES) $(CFLAGS) $(SOURCES) $(LDFLAGS) -Wl,-Map=$(@:.elf=.map) -o $@
	"$(CROSS_COMPILE)size" $@

run: $(TARGET)
	"$(PROGRAMMER)" -c port=SWD -w $(TARGET) -v -rst -q
