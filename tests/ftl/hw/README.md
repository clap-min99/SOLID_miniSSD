# FTL 실물 테스트 + Block 시각화 (NUCLEO-F429ZI)

실제 W25N01GV 1개에서 FTL 전체(포맷 → 쓰기·덮어쓰기 → GC → flush·재부팅 복원)를 돌리고,
보드 RAM의 FTL 상태를 SWD로 읽어 창에 실시간으로 보여 준다.

## 준비

- 배선 (모듈 핀 → 보드)

  | 신호 | 보드 |
  |---|---|
  | SCK | CN7 D13 (PA5) |
  | MISO | CN7 D12 (PA6) |
  | MOSI | CN7 D22 (PB5), D11 바로 옆 |
  | /CS | CN10 D41 (PE7), D0에서 두 칸 아래 |
  | 3V3 / GND | 3V3 / GND (5V 금지) |

- 도구: `arm-none-eabi-gcc`, `STM32_Programmer_CLI`, Windows용 Python(`py`) + `pip install pyserial`
- 랜선은 필요 없음. ST-LINK USB 하나로 전원·굽기·UART 모두 됨

## 실행

```
cd tests/ftl/hw
make flash                 # 빌드 + 굽기. 굽자마자 테스트 시작 (약 4초 대기 후)
py watch_blocks.py COM13   # COM 번호는 장치 관리자 → STLink Virtual COM Port
```

창을 늦게 띄워 앞부분을 놓쳤으면 보드의 검은 RESET 버튼 → 처음(포맷)부터 다시 돈다.
마지막 줄 `=== RESULT: PASS n / FAIL 0 ===` 이면 성공.

> **주의:** 테스트는 칩 0의 Block 0~23(데이터)과 1008~1023(체크포인트·BBT)을 지우고 쓴다.

## 화면 보는 법

| 위치 | 뜻 |
|---|---|
| 격자 (Block 24 × Page 64) | 초록 = 유효, 빨강 = 덮어써진 옛 데이터(invalid), 회색 = 빈 Page |
| 흰 테두리 | 방금 바뀐 칸 |
| Block 이름 색 | FREE / OPEN(쓰는 중) / CLOSED(가득 참) / BAD |
| ▶ | 다음 GC 대상 (invalid가 가장 많은 CLOSED Block) |
| 오른쪽 valid / erase | Block별 유효 Page 수, 지운 횟수(진할수록 많이 지움) |
| 위 요약 | Page 합계, Host 쓰기 vs NAND 쓰기, WAF, GC 횟수·회수·이동 |
| 아래 그래프 | 빈 Block 수 추이, 보라 세로줄 = GC 실행 |
| 오른쪽 로그 | 보드 UART 출력 (PASS 초록, FAIL 빨강) |
| Page 칸 클릭 | 그 칸에 어느 LPN 데이터가 있는지 |

Block 0 Page 0이 처음부터 빨강인 건 정상: 테스트가 LPN 5를 쓰고 곧바로 덮어써서
옛 데이터가 된다(Out-of-place). 화면 갱신(0.1초+)보다 빨라 초록 순간이 안 보인다.

## 안 될 때

- `FAIL nand_probe` → 배선. 특히 MISO·GND 접촉, /CS 위치
- 창 제목이 "보드 읽는 중..."에서 안 바뀜 → ST-LINK 연결, 다른 프로그램(CubeIDE 등)이 SWD를 쓰는지
- `COM 열기 실패` → 다른 시리얼 터미널이 COM 포트를 잡고 있음
- 칩에 예전 테스트 데이터가 남아 공장 Bad Block이 잘못 잡히면 → 데이터 Block을 한 번 지우고 다시
