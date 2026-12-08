# 데모 실행 가이드 (성능 개선 · 발표용 GUI · DOOM)

보드(STM32 + NAND 2개)를 Jetson의 디스크 `/dev/solid0`로 붙이고, PC의 GUI로 내부를 실시간으로 보는 방법입니다.

```text
Jetson ── Ethernet(TCP 5000) ──> STM32 FTL/GC ── SPI 21 MHz ──> NAND 2개
  │                                   ▲
  └ /mnt/solid (ext4)           PC GUI가 ST-LINK(SWD)로 RAM을 읽어 표시
```

## 한눈에 보기

| 할 일 | 어디서 | 명령 |
|---|---|---|
| 펌웨어 빌드·올리기 (처음 / 바뀌었을 때) | PC | [1. 펌웨어](#1-펌웨어-pc) |
| 브리지 빌드 (처음 / `protocol.h` 바뀌었을 때) | Jetson | [2. 브리지](#2-브리지-jetson-처음-한-번) |
| 켜기 | Jetson | `./solid.sh up` (보드를 포맷했으면 `./solid.sh up new`) |
| GUI | PC | `tools\gui.cmd` 더블클릭 |
| 시연 (8 MiB 쓰기 → 읽기 → md5) | Jetson | `./solid.sh test` |
| DOOM을 SSD에서 실행 | Jetson 데스크톱 터미널 | `./solid.sh doom` |
| 끄기 (USB 뽑기 전 **반드시**) | Jetson | `./solid.sh down` |
| 상태 보기 | Jetson | `./solid.sh status` |

> ⚠ `./solid.sh down` 없이 USB를 뽑거나 리셋하면, 다음 부팅이 `FAIL FTL BOOT error=0x1C`로 멈춥니다.
> 이때는 UART(COM, 115200)에서 `format`을 입력해 포맷해야 하고 데이터는 지워집니다.

## 1. 펌웨어 (PC)

```powershell
cd firmware\nand
C:\msys64\ucrt64\bin\mingw32-make.exe -f board/Makefile.tcp NAND_CHIP_COUNT=2
STM32_Programmer_CLI -c port=SWD -w build\tcp-2-chip\solid_stm32_tcp.elf -v
```

- 기본 make 3.81은 `$(file ...)`을 몰라서 실패합니다. msys2의 `mingw32-make`를 쓰세요.
- 펌웨어를 올리기 전에 Jetson에서 `./solid.sh down`을 하세요. 그래야 FLUSH가 끝난 상태에서 올라갑니다.
- 칩당 Block 수(`SOLID_BLOCKS_PER_CHIP`)가 바뀐 펌웨어를 처음 올리면 0x1C가 나는 게 정상입니다. UART에서 `format`을 입력하세요.

| Makefile.tcp 옵션 | 기본 | 뜻 |
|---|---|---|
| `SOLID_SYSCLK_MHZ` | 168 | CPU 클럭 (64는 develop 원래 값) |
| `NAND_SPI_BR` | 1 | SPI 분주: 168 MHz에서 1=21 MHz, 2=10.5, 3=5.25 |
| `SOLID_BLOCKS_PER_CHIP` | 80 | 칩당 FTL Block 수 (24는 원래 값). 바꾸면 포맷 필요 |

배선이 길거나 SPI가 두 갈래로 갈라져 있으면, 168 MHz/21 MHz에서 1비트 밀림 오류가 날 수 있습니다. 이때는 `SOLID_SYSCLK_MHZ=64`로 빌드하세요.

## 2. 브리지 (Jetson, 처음 한 번)

`include/protocol.h`의 명령당 Block 수가 16으로 늘었습니다. **펌웨어와 브리지를 같은 버전으로** 맞춰야 합니다. 예전 브리지로 쓰면 연결이 리셋됩니다.

```bash
cd ~/SOLID_miniSSD && git pull
gcc -O2 -Iinclude -Ilinux/include linux/bridge/bridge.c -o ~/solid_bridge
cp tools/solid.sh ~/ && chmod +x ~/solid.sh
```

드라이버는 `allow_writes=1 allow_discard=1 capacity_blocks=8192` 옵션으로 올라가 있어야 합니다.

## 3. 켜고, 보고, 끄기

```bash
./solid.sh up        # 보드 확인 → 브리지(백그라운드) → 마운트 → /mnt/solid/demo
./solid.sh test      # 8 MiB 쓰기 → 캐시 비우고 읽기 → md5 일치 확인
./solid.sh down      # sync → umount → 브리지 종료 → "이제 USB를 뽑아도 돼요"
```

- `up`은 데모하는 동안 Linux가 쓴 데이터를 **1초 안에** 장치로 보내게 설정합니다. 원래는 최대 30초 모았다가 보냅니다. 그래서 파일을 넣으면 GUI에 바로 보입니다. `down`에서 원래 값으로 되돌립니다.
- "읽기 전용" 오류가 나면 `./solid.sh down` 후 `./solid.sh up new`로 다시 만드세요.

## 4. PC GUI (`firmware/nand/watch_demo.py`)

`tools\gui.cmd`를 더블클릭하거나 아래를 실행합니다.

```powershell
py firmware\nand\watch_demo.py --elf firmware\nand\build\tcp-2-chip\solid_stm32_tcp.elf
```

- ST-LINK는 한 프로그램만 쓸 수 있습니다. GUI가 켜져 있으면 펌웨어를 올리거나 팀 GUI(`watch_live.py`)를 켤 수 없습니다.
- 창 모서리를 끌어 줄이면 화면 전체가 같이 작아집니다.

| 탭 / 영역 | 내용 |
|---|---|
| **실시간 모니터** · 맨 위 | CPU/SPI 클럭(보드 레지스터에서 직접 읽음), 명령당 최대 크기, NAND 구성 |
| 숫자 타일 | 읽기·쓰기 속도(최근 1.5초), 저장 사용량, GC 횟수 |
| 그래프 | 최근 60초 속도 |
| NAND 수명 · 쓰기 증폭 | WAF(= NAND에 실제로 쓴 양 / Jetson이 쓴 양), Block별 Erase 횟수 막대 |
| NAND 지도 | 칩 2개 × 80 Block × 64 Page. 노랑 = 방금 기록, 초록 = 유효, 빨강 = 옛 데이터. 칸을 클릭하면 LBA가 나옴 |
| 명령 로그 | Jetson이 보낸 명령 (보드 시각, 작업, 위치, 크기, 결과) |
| **성능 비교** | 단계별 막대: UART(이론치) → TCP → 명령 확대 → 클럭·SPI → Block 확대 |
| ▶ 측정 시작 | PC가 보드와 직접 통신해 명령 크기 2/8/32 KiB별 속도를 잽니다. 읽은 내용을 그대로 다시 쓰므로 데이터는 그대로입니다. **먼저 Jetson에서 `./solid.sh down`** |

## 5. DOOM을 우리 SSD에서 실행

```bash
sudo apt install chocolate-doom doom-wad-shareware   # 처음 한 번 (공개 셰어웨어판)
./solid.sh up
./solid.sh doom      # Jetson 데스크톱(원격 데스크톱)의 터미널에서
```

- 실행 파일과 `doom1.wad`(4 MB)를 `/mnt/solid/demo`로 복사합니다. 이때 GUI에 쓰기가 보입니다.
- 캐시를 비운 뒤 SSD에서 실행합니다. 이때 GUI에 읽기가 보입니다.
- 공용 라이브러리(SDL 등)는 Jetson 디스크에서 읽습니다.
- SSD에서 돈다는 증거: 게임이 켜진 상태에서 다른 터미널에 아래를 입력합니다.
  ```bash
  ls -l /proc/$(pgrep -f demo/doom)/exe                 # → /mnt/solid/demo/doom
  sudo ls -l /proc/$(pgrep -f demo/doom)/fd | grep solid # → /mnt/solid/demo/doom1.wad
  ```

## 6. 성능 기록 (12-08, PC → 보드 TCP 직접, 빈 장치)

| 단계 | 바꾼 것 | 읽기 KiB/s | 쓰기 KiB/s |
|---|---|---|---|
| UART | 115200 bps, 2 KiB/명령 | 11 (이론 최대) | 11 (이론 최대) |
| TCP 이더넷 | SPI 4 MHz, 명령당 2~8 KiB | 138 | 84 |
| 명령 확대 | 명령당 32 KiB (`protocol.h` 16 Block) | 187 | 191 |
| 클럭·SPI 상향 | CPU 64→168 MHz, SPI 4→21 MHz | 535 | 560 |
| Block 확대 | 칩당 24→80 Block (NAND 6→20 MiB) | 610 | 580 |

- 처음 TCP 대비 읽기 약 4.4배, 쓰기 약 6.9배입니다.
- GC가 도는 중에도 명령 2,800개의 최대 지연은 0.16초였습니다.
- Jetson에서 파일로 재면 Linux 처리 비용 때문에 위 값보다 낮게 나옵니다.

## 문제 해결

| 증상 | 원인 / 해결 |
|---|---|
| `TCP transaction: Connection timed out` | 보드가 응답하지 않음 (재시작·포맷 중, 0x1C). `./solid.sh status`와 UART 부팅 메시지를 확인 |
| `/mnt/solid`가 읽기 전용 | 위 오류 뒤 ext4가 스스로 보호한 것. `down` → `up new` |
| `up`에서 "보드가 응답하지 않아요" | UART에 `FAIL FTL BOOT error=0x1C`가 떴으면 `format` 후 `up new` |
| GUI가 "보드 준비 안 됨" | FTL이 준비 안 됨 (0x1C 등) 또는 ELF와 펌웨어가 다름 |
| GUI가 "ST-LINK 연결 끊김" | 다른 GUI나 `STM32_Programmer_CLI`가 ST-LINK를 쓰는 중 |
