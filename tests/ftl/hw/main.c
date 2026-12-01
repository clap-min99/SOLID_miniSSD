/*
 * 실물 NAND에서 FTL 돌려보기 (사용법: README.md)
 *   NUCLEO-F429ZI + W25N01GV 1개, 팀 NAND 드라이버(firmware/nand), USART3 115200 (ST-LINK VCP)
 *   포맷 → 쓰기/덮어쓰기 → GC → flush·재부팅 복원까지 확인, 결과는 UART에 PASS/FAIL
 */
#include <stddef.h>
#include <stdint.h>
#include "ftl.h"
#include "ftl_alloc.h"
#include "ftl_map.h"
#include "gc.h"
#include "uart.h"

/* -nostdlib 빌드용: 컴파일러가 구조체 초기화 등에 부를 수 있음 */
void *memset(void *d, int c, size_t n) { uint8_t *p = d; while (n--) *p++ = (uint8_t)c; return d; }
void *memcpy(void *d, const void *s, size_t n) { uint8_t *p = d; const uint8_t *q = s; while (n--) *p++ = *q++; return d; }

static void delay(volatile uint32_t n) { while (n--) {} }

static void puts_(const char *s) { uart_puts(s); }
static void hex8(uint8_t v) { uart_hex(v); }
static void dec(uint32_t v) { char b[11]; int i = 10; b[i] = 0; do { b[--i] = (char)('0' + v % 10); v /= 10; } while (v); uart_puts(b + i); }

/* ---------------- 테스트 ---------------- */
static uint8_t wbuf[NAND_PAGE_SIZE], rbuf[NAND_PAGE_SIZE];
static uint32_t pass_n, fail_n;

static void fill(uint8_t seed) { for (uint16_t i = 0; i < NAND_PAGE_SIZE; i++) wbuf[i] = (uint8_t)(seed + i); }
#define GC_SET    300U
#define GC_ROUNDS 6U
static void fill2(uint16_t lpn, uint8_t g) { for (uint16_t i = 0; i < NAND_PAGE_SIZE; i++) wbuf[i] = (uint8_t)(lpn * 7U + g * 13U + i); }
static int same(void) { for (uint16_t i = 0; i < NAND_PAGE_SIZE; i++) if (rbuf[i] != wbuf[i]) return 0; return 1; }

static void check(const char *name, int ok, solid_err_t got)
{
    puts_(ok ? "[PASS] " : "[FAIL] ");
    puts_(name);
    if (!ok) { puts_("  (code 0x"); hex8((uint8_t)got); puts_(")"); }
    puts_("\r\n");
    if (ok) pass_n++; else fail_n++;
}

static void show_ppn(uint16_t lpn)
{
    ppn_t p = INVALID_PPN;
    ftl_map_get(lpn, &p);
    puts_("       LPN "); dec(lpn); puts_(" -> PPN "); dec(p); puts_("\r\n");
}

int main(void)
{
    solid_err_t e;
    uart_init();
    delay(16000000);   /* 약 4초: 시각화 창이 COM 포트를 잡을 시간 */
    puts_("\r\n=== FTL on real NAND (F429ZI, W25N01GV x1) ===\r\n");

    check("nand_init", nand_init() == NAND_OK, SOLID_OK);   /* SPI 4MHz (드라이버 기본) */
    check("nand_probe(0): JEDEC EF AA 21", nand_probe(0) == NAND_OK, SOLID_OK);
    check("nand_unlock_blocks(0)", nand_unlock_blocks(0) == NAND_OK, SOLID_OK);

    e = ftl_format(1);
    check("ftl_format(1): erase 24 blocks", e == SOLID_OK, e);
    puts_("       free blocks = "); dec(ftl_get_free_block_count()); puts_("\r\n");

    e = ftl_read(5, rbuf);
    check("read unwritten LPN 5 -> UNMAPPED", e == ERR_FTL_UNMAPPED, e);

    fill(0x10);
    e = ftl_write(5, wbuf);
    check("write LPN 5 (pattern A)", e == SOLID_OK, e);
    e = ftl_read(5, rbuf);
    check("read LPN 5 == pattern A", e == SOLID_OK && same(), e);
    show_ppn(5);

    fill(0x80);
    e = ftl_write(5, wbuf);
    check("overwrite LPN 5 (pattern B)", e == SOLID_OK, e);
    e = ftl_read(5, rbuf);
    check("read LPN 5 == pattern B (new data)", e == SOLID_OK && same(), e);
    show_ppn(5);

    ftl_block_info_t bi;
    ftl_get_block_info(0, 0, &bi);
    check("block 0: valid 1, invalid 1", bi.valid_pages == 1 && bi.invalid_pages == 1, SOLID_OK);

    int ok = 1;
    for (uint16_t lpn = 10; lpn < 20; lpn++) {
        fill((uint8_t)lpn);
        if ((e = ftl_write(lpn, wbuf)) != SOLID_OK) { ok = 0; break; }
    }
    check("write LPN 10~19", ok, e);
    ok = 1;
    for (uint16_t lpn = 10; lpn < 20; lpn++) {
        fill((uint8_t)lpn);
        if ((e = ftl_read(lpn, rbuf)) != SOLID_OK || !same()) { ok = 0; break; }
    }
    check("read LPN 10~19 all match", ok, e);

    /* ---- FTL-07: GC. LPN 100~399를 무작위로 덮어써서 1,536 Page를 넘기게 한다 ---- */
    static uint8_t gen[GC_SET];
    uint32_t seed = 1;
    ok = 1;
    for (uint16_t i = 0; i < GC_SET && ok; i++) {
        gen[i] = 1; fill2(100 + i, 1);
        if ((e = ftl_write(100 + i, wbuf)) != SOLID_OK) ok = 0;
    }
    for (uint8_t g = 2; g <= GC_ROUNDS && ok; g++) {
        for (uint16_t i = 0; i < GC_SET; i++) {
            seed = seed * 1103515245U + 12345U;
            uint16_t k = (uint16_t)((seed >> 16) % GC_SET);
            gen[k] = g; fill2(100 + k, g);
            if ((e = ftl_write(100 + k, wbuf)) != SOLID_OK) { ok = 0; break; }
        }
        puts_("       round "); dec(g); puts_(" / "); dec(GC_ROUNDS); puts_(", free "); dec(ftl_get_free_block_count()); puts_("\r\n");
    }
    check("random overwrite LPN 100~399 (GC 동작)", ok, e);

    gc_stats_t st;
    gc_get_stats(&st);
    puts_("       GC "); dec(st.collect_calls); puts_(", reclaimed "); dec(st.blocks_reclaimed);
    puts_(", moved "); dec(st.pages_moved); puts_(", move_fail "); dec(st.move_fail);
    puts_(", erase_fail "); dec(st.erase_fail); puts_("\r\n");
    check("GC reclaimed blocks and moved pages", st.blocks_reclaimed > 0 && st.pages_moved > 0, SOLID_OK);

    ok = 1;
    for (uint16_t i = 0; i < GC_SET; i++) {
        fill2(100 + i, gen[i]);
        if ((e = ftl_read(100 + i, rbuf)) != SOLID_OK || !same()) { ok = 0; break; }
    }
    check("read LPN 100~399 all latest data", ok, e);
    ok = 1;
    for (uint16_t lpn = 10; lpn < 20; lpn++) {      /* GC가 옮겼을 수 있는 예전 데이터 */
        fill((uint8_t)lpn);
        if ((e = ftl_read(lpn, rbuf)) != SOLID_OK || !same()) { ok = 0; break; }
    }
    check("read LPN 10~19 still match after GC", ok, e);
    show_ppn(10);

    /* ---- 체크포인트: flush 뒤 ftl_init(일반 부팅)으로 다시 올려도 매핑·데이터가 그대로인지 ---- */
    e = ftl_flush();
    check("ftl_flush (L2P+Block 표 저장)", e == SOLID_OK, e);
    e = ftl_init(1);
    check("ftl_init(1) 재부팅 복원", e == SOLID_OK, e);
    ok = 1;
    for (uint16_t i = 0; i < GC_SET; i++) {
        fill2(100 + i, gen[i]);
        if ((e = ftl_read(100 + i, rbuf)) != SOLID_OK || !same()) { ok = 0; break; }
    }
    check("재부팅 후 LPN 100~399 최신 데이터", ok, e);
    e = ftl_read(5, rbuf);
    fill(0x80);
    check("재부팅 후 LPN 5 == pattern B", e == SOLID_OK && same(), e);

    for (;;) {
        puts_("=== RESULT: PASS "); dec(pass_n); puts_(" / FAIL "); dec(fail_n); puts_(" ===\r\n");
        delay(8000000);
    }
}
