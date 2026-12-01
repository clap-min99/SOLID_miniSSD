# F429ZI TCP 시험 (참고용)

> **시험용 코드입니다.** "이렇게 TCP로 테스트해 볼 수 있다"는 예시이고 정식 펌웨어가 아닙니다.
> 정식 main은 `firmware/nand/main.c`입니다. 이 폴더는 기존 파일을 바꾸지 않고 가져다 쓰기만 합니다.

```
Jetson /dev/solid0 → 브리지(--tcp) ─ LAN ─▶ F429ZI [TCP 서버 → HIL → FTL+GC → NAND]
PC tcp_test.py / ui ───────────────┘
```

프로토콜은 `include/protocol.h`와 `linux/bridge/bridge.c` 그대로입니다 (명령 1개 = 2KiB, nlb 0만 지원).

## 준비

- NUCLEO-F429ZI + W25N01GV 1개 (배선은 `tests/ftl/hw/README.md`와 같음) + LAN선. 추가 배선 없음
- `arm-none-eabi-gcc`, `STM32_Programmer_CLI`, STM32Cube F4 패키지 V1.28.3 (lwIP, CMSIS를 가져다 씀).
  다른 위치에 있으면 `mingw32-make CUBE=경로`
- 보드 IP `192.168.50.2`, 명령 포트 5000, 상태 포트 5001 (고정). PC는 같은 대역의 IP가 필요

## 실행

| 하고 싶은 것 | 명령 |
| --- | --- |
| LAN선 없이 자가 시험 (PHY 루프백) | `mingw32-make SELFTEST=1 run` |
| RAM 저장 (NAND 안 씀) | `mingw32-make run` |
| NAND 저장 | `mingw32-make -B BACKEND=nand SPI_BR=4 run` |
| PC에서 쓰기·읽기 비교 | `python tcp_test.py --source 192.168.50.1` |
| 화면 | `python ui/server.py` → http://localhost:8123 |
| Jetson | `bash tests/tcp_f429/jetson_run.sh` (저장소 루트에서) |

- `SPI_BR`: 4 = 2.6, 3 = 5.25, 2 = 10.5, 1 = 21MHz (PCLK2 84MHz 기준)
- NAND 버전은 **포맷을 하지 않습니다.** 먼저 `firmware/nand` main의 `format` 명령으로 포맷해야 합니다 (데이터가 지워짐)
- 보드를 리셋하거나 끄기 전에 화면의 **flush**를 누르세요. 쓴 뒤 flush 없이 꺼지면 `ftl_init`이 0x1C로 실패합니다
- `tests/ftl/hw/watch_blocks.py`도 이 펌웨어에 붙습니다: `build/tcp_nand.elf`를 `build/ftl_hw.elf` 이름으로 두면 됩니다
- 로컬 시험용이라 인증·암호화가 없습니다. 외부 망에 연결하지 마세요

## 2026-12-01 결과 (NAND 1개, 24 Block)

PC에서 연결을 유지하고 잰 값입니다. 모든 시험에서 데이터 불일치 0.

| SPI | 읽기 | 쓰기 1번 (GC 없을 때 중간값) | 1,000 Page 무작위 덮어쓰기 | 그때 최악 쓰기 |
| --- | --- | --- | --- | --- |
| 2.6MHz | 약 256 KiB/s | 7.9 ms | 63 KiB/s* | 648 ms* |
| 10.5MHz | 약 620 KiB/s | 3.4 ms | 200 KiB/s | 232 ms |
| 21MHz | 약 770~830 KiB/s | 2.5~2.8 ms | 약 255 KiB/s | 171~179 ms |

\* 이때는 다른 데이터 약 80 Page가 더 있어 GC 부담이 컸습니다.

- Jetson Orin Nano `/dev/solid0` (2.6MHz, 128KiB 1회): 읽기 251 kB/s, 쓰기 164 kB/s, 비교 일치
- 21MHz에서 GC가 낀 쓰기: 약 5ms + 옮긴 Page당 4.5ms (평균 약 157ms)

## 합칠 때 참고

- 클럭을 168MHz로 올리므로 `NAND_SPI_BR` 기본값(÷4)이면 SPI가 21MHz가 됩니다
- `nand_wait_ready`는 시간이 아니라 횟수로 기다립니다. PCLK2가 84MHz면 전송 시간 기준 약 9.4ms라 Erase 최대 시간에 가깝습니다
- 파일시스템(mkfs), 장시간, LAN선 분리, 칩 8개는 시험하지 않았습니다
