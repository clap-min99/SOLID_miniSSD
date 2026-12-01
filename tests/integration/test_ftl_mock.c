/*
 * test_ftl_mock.c - 진짜 FTL + 진짜 GC + Mock NAND 통합 시뮬레이션
 *
 *   1) NAND 규칙 위반이 0 인지 (Mock NAND 위반 카운터)
 *   2) GC 가 돌아가는 중에도 모든 LPN 이 마지막에 쓴 데이터를 돌려주는지
 *   3) FTL Block 표가 실제 매핑·Mock NAND 상태와 맞는지
 *   4) GC Victim 선택이 진짜 FTL 표에서 Greedy 규칙대로인지
 *   5) WAF 와 쓰기 1번이 가장 오래 걸릴 때의 NAND 작업 수
 *
 * GC 는 ftl_write 안에서 Free <= 2 일 때 자동으로 돈다 (FTL-07).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ftl.h"
#include "ftl_gc.h"
#include "ftl_map.h"
#include "address_mapper.h"
#include "gc.h"
#include "mock_nand.h"

/* ================================================================ 작은 테스트 틀 */
static int checks, fails;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; \
    printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* 재현 가능한 난수 (xorshift32) */
static uint32_t rng = 1;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

#define LPN_N FTL_LOGICAL_PAGE_COUNT
static uint32_t version[LPN_N];   /* 0 = 쓴 적 없음, 아니면 마지막으로 성공한 쓰기 번호 */
static uint8_t  wbuf[NAND_PAGE_SIZE], rbuf[NAND_PAGE_SIZE];

/* LPN·버전마다 다른 2KiB 패턴 (앞 8바이트에 LPN/버전을 그대로 넣어 디버그 쉽게) */
static void fill(uint8_t *p, uint16_t lpn, uint32_t ver)
{
    uint32_t s = (uint32_t)lpn * 2654435761u ^ ver * 40503u ^ 0x5A5A5A5Au;
    for (size_t i = 0; i < NAND_PAGE_SIZE; i++) {
        s = s * 1103515245u + 12345u;
        p[i] = (uint8_t)(s >> 16);
    }
    memcpy(p, &lpn, sizeof lpn);
    memcpy(p + 4, &ver, sizeof ver);
}

static uint32_t host_writes, next_ver;

static solid_err_t host_write(uint16_t lpn)
{
    uint32_t v = ++next_ver;
    fill(wbuf, lpn, v);
    solid_err_t e = ftl_write(lpn, wbuf);
    if (e == SOLID_OK) {
        version[lpn] = v;
        host_writes++;
    }
    return e;
}

/* 모든 LPN 을 읽어 기대값과 비교. 틀린 개수 반환 */
static uint32_t verify_all(void)
{
    uint32_t bad = 0;
    uint8_t exp[NAND_PAGE_SIZE];
    for (uint16_t lpn = 0; lpn < LPN_N; lpn++) {
        solid_err_t e = ftl_read(lpn, rbuf);
        if (version[lpn] == 0) {
            if (e != ERR_FTL_UNMAPPED) bad++;
            continue;
        }
        fill(exp, lpn, version[lpn]);
        if (e != SOLID_OK || memcmp(exp, rbuf, NAND_PAGE_SIZE) != 0) bad++;
    }
    return bad;
}

/* FTL Block 표 일관성:
 *  - 모든 Block: valid + invalid == write_pointer
 *  - valid 합계 == 매핑된 LPN 수
 *  - FREE 수 == ftl_get_free_block_count()
 *  - FTL write_pointer == Mock NAND next_page (실제로 쓴 위치와 장부가 같다)
 *  - OPEN Block 은 최대 1개 */
static void check_table(uint8_t chips, const char *tag)
{
    uint32_t valid_sum = 0, mapped = 0, free_n = 0, open_n = 0, reserved_n = 0, wp_mismatch = 0, sum_mismatch = 0;
    for (uint8_t c = 0; c < chips; c++) {
        for (uint16_t b = FTL_FIRST_BLOCK; b < FTL_FIRST_BLOCK + FTL_ACTIVE_BLOCKS_PER_CHIP; b++) {
            ftl_block_info_t bi;
            if (ftl_get_block_info(c, b, &bi) != SOLID_OK) { sum_mismatch++; continue; }
            if (bi.valid_pages + bi.invalid_pages != bi.write_pointer) sum_mismatch++;
            if (bi.state != FTL_BLK_BAD && bi.write_pointer != mock_nand_next_page(c, b)) wp_mismatch++;
            valid_sum += bi.valid_pages;
            if (bi.state == FTL_BLK_FREE) free_n++;
            if (bi.state == FTL_BLK_OPEN) open_n++;
            if (bi.state == FTL_BLK_RESERVED) reserved_n++;
        }
    }
    for (uint16_t lpn = 0; lpn < LPN_N; lpn++) mapped += version[lpn] != 0;
    CHECK(sum_mismatch == 0, "[%s] valid+invalid != write_pointer: %u blocks", tag, (unsigned)sum_mismatch);
    CHECK(wp_mismatch == 0, "[%s] FTL write_pointer != Mock next_page: %u blocks", tag, (unsigned)wp_mismatch);
    CHECK(valid_sum == mapped, "[%s] valid 합계 %u != 매핑된 LPN %u", tag, (unsigned)valid_sum, (unsigned)mapped);
    CHECK(free_n == ftl_get_free_block_count(), "[%s] FREE %u != free_count %u", tag, (unsigned)free_n,
          (unsigned)ftl_get_free_block_count());
    CHECK(open_n <= 1, "[%s] OPEN Block %u개", tag, (unsigned)open_n);
    CHECK(reserved_n == 0, "[%s] RESERVED 가 %u개 남음", tag, (unsigned)reserved_n);
}

/* 진짜 FTL 표에서 Greedy 정답을 직접 찾아 gc_select_victim 과 비교 */
static void check_victim(uint8_t chips, const char *tag)
{
    int best_c = -1, best_b = -1;
    ftl_block_info_t best = {0};
    for (uint8_t c = 0; c < chips; c++) {
        for (uint16_t b = FTL_FIRST_BLOCK; b < FTL_FIRST_BLOCK + FTL_ACTIVE_BLOCKS_PER_CHIP; b++) {
            ftl_block_info_t bi;
            ftl_get_block_info(c, b, &bi);
            if (bi.state != FTL_BLK_CLOSED || bi.invalid_pages == 0) continue;
            if (best_c < 0 || bi.valid_pages < best.valid_pages ||
                (bi.valid_pages == best.valid_pages && bi.erase_count < best.erase_count)) {
                best = bi; best_c = c; best_b = b;   /* (chip, block) 오름차순 순회라 동률이면 앞 것이 남음 */
            }
        }
    }
    gc_victim_t v;
    solid_err_t e = gc_select_victim(&v);
    if (best_c < 0) {
        CHECK(e != SOLID_OK, "[%s] 후보가 없는데 Victim 을 골랐다 (%u,%u)", tag, v.chip, v.block);
        return;
    }
    CHECK(e == SOLID_OK, "[%s] gc_select_victim 실패 0x%02X", tag, (unsigned)e);
    if (e != SOLID_OK) return;
    CHECK(v.chip == best_c && v.block == best_b, "[%s] Victim (%u,%u) != 정답 (%d,%d)", tag, v.chip, v.block,
          best_c, best_b);
    CHECK(v.valid_pages == best.valid_pages && v.invalid_pages == best.invalid_pages,
          "[%s] Victim valid/invalid %u/%u != 표 %u/%u", tag, v.valid_pages, v.invalid_pages,
          best.valid_pages, best.invalid_pages);
}

static void setup(uint8_t chips, uint32_t seed)
{
    mock_nand_config_t cfg = mock_nand_default_config();
    cfg.chip_count = chips;
    cfg.strict_sequential = true;   /* FTL 은 Block 안에서 반드시 0,1,2,... 순서로 써야 한다 */
    mock_nand_reset(&cfg);
    nand_init();
    memset(version, 0, sizeof version);
    host_writes = 0;
    next_ver = 0;
    rng = seed ? seed : 1;
}

static void start_stats(void)
{
    mock_nand_clear_stats();
}

/* ================================================================ 시나리오 */

/* 1. 8192 LPN 을 순서대로 한 번씩 → 전부 읽기. WAF = 1.00 */
static void test_sequential_fill(void)
{
    printf("[1] 순차 쓰기 8192 LPN\n");
    setup(8, 1);
    CHECK(ftl_format(8) == SOLID_OK, "ftl_format");
    CHECK(ftl_get_free_block_count() == 192, "초기 FREE %u", (unsigned)ftl_get_free_block_count());
    start_stats();
    uint32_t err = 0;
    for (uint16_t lpn = 0; lpn < LPN_N; lpn++) err += host_write(lpn) != SOLID_OK;
    CHECK(err == 0, "쓰기 실패 %u", (unsigned)err);
    CHECK(verify_all() == 0, "읽기 불일치");
    mock_nand_stats_t st;
    mock_nand_get_stats(&st);
    /* 첫 쓰기에서는 현재 체크포인트에 변경 시작 표시도 기록한다. */
    CHECK(st.program_ok == host_writes + 1U, "NAND Program %u != Host 쓰기 %u + 메타데이터 1",
          (unsigned)st.program_ok, (unsigned)host_writes);
    CHECK(mock_nand_violations() == 0, "NAND 규칙 위반 %u", (unsigned)mock_nand_violations());
    CHECK(ftl_get_free_block_count() == 192 - 128, "FREE %u (128 Block 사용 기대)",
          (unsigned)ftl_get_free_block_count());
    check_table(8, "seq");
    check_victim(8, "seq");   /* 덮어쓰기 없음 → invalid 0 → 후보 없음 */
    printf("    Host %u / NAND %u → WAF %.2f, 모의 시간 %.2f s\n", (unsigned)host_writes,
           (unsigned)st.program_ok, (double)st.program_ok / host_writes, st.sim_time_us / 1e6);
    CHECK(ftl_flush() == SOLID_OK, "8-chip flush");
    mock_nand_clear_stats();
    CHECK(ftl_init(8) == SOLID_OK, "8-chip boot");
    mock_nand_get_stats(&st);
    CHECK(st.program_calls == 0 && st.erase_calls == 0, "일반 부팅 중 NAND Program/Erase 발생");
    CHECK(verify_all() == 0, "8-chip boot 데이터 불일치");
}

/* Host 쓰기 1번 동안의 NAND 작업 수 (가장 오래 걸린 것 기록) */
typedef struct { uint32_t reads, programs, erases; } cost_t;

static cost_t stats_now(void)
{
    mock_nand_stats_t st;
    mock_nand_get_stats(&st);
    return (cost_t){ st.read_calls, st.program_calls, st.erase_calls };
}

/* 데이터 전송까지 넣은 추정 시간. MOCK_T_READ_US(78us)는 배열→칩 버퍼 시간뿐이라 (11-18 실측)
 * 2KiB 를 SPI 로 꺼내는 시간을 따로 더한다: 11-18 실측 쓰기 전송 약 5240us (SPI 3.1MHz). Erase 3000us 는 임시값 */
#define XFER_2K_US 5240U
static double est_ms(cost_t c)
{
    return (c.reads * (double)(MOCK_T_READ_US + XFER_2K_US) + c.programs * (double)MOCK_T_PROGRAM_US +
            c.erases * (double)MOCK_T_ERASE_US) / 1000.0;
}

/* 2. LPN 0~range-1 을 한 번씩 채운 뒤 무작위로 writes 번 덮어쓴다 (GC 자동).
 *    WAF = 덮어쓰기 구간의 NAND Program 수 / Host 쓰기 수 */
static void test_waf(uint16_t range, uint32_t writes, uint32_t seed)
{
    setup(8, seed);
    CHECK(ftl_format(8) == SOLID_OK, "ftl_format");
    for (uint16_t lpn = 0; lpn < range; lpn++) CHECK(host_write(lpn) == SOLID_OK, "채우기 LPN %u", lpn);

    gc_stats_t g0, g1;
    gc_get_stats(&g0);
    start_stats();
    uint32_t h0 = host_writes, err = 0, max_collect = 0;
    uint16_t min_free = 0xFFFF;
    cost_t worst = {0};
    for (uint32_t n = 1; n <= writes; n++) {
        cost_t a = stats_now();
        gc_stats_t ga, gb;
        gc_get_stats(&ga);
        err += host_write((uint16_t)(rnd() % range)) != SOLID_OK;
        gc_get_stats(&gb);
        cost_t b = stats_now();
        cost_t d = { b.reads - a.reads, b.programs - a.programs, b.erases - a.erases };
        if (est_ms(d) > est_ms(worst)) worst = d;
        if (gb.collect_calls - ga.collect_calls > max_collect) max_collect = gb.collect_calls - ga.collect_calls;
        if (ftl_get_free_block_count() < min_free) min_free = ftl_get_free_block_count();
        if (n % 10000 == 0 || n == writes) {
            char tag[40];
            snprintf(tag, sizeof tag, "waf%u@%u", range, (unsigned)n);
            CHECK(verify_all() == 0, "[%s] 읽기 불일치", tag);
            check_table(8, tag);
            check_victim(8, tag);
        }
    }
    gc_get_stats(&g1);
    mock_nand_stats_t st;
    mock_nand_get_stats(&st);
    uint32_t host = host_writes - h0, moved = g1.pages_moved - g0.pages_moved;
    CHECK(err == 0, "쓰기 실패 %u", (unsigned)err);
    CHECK(host == writes, "Host 쓰기 %u", (unsigned)host);
    CHECK(st.program_ok == host + moved, "NAND Program %u != Host %u + GC 이동 %u", (unsigned)st.program_ok,
          (unsigned)host, (unsigned)moved);
    CHECK(st.erase_ok == g1.blocks_reclaimed - g0.blocks_reclaimed, "Erase %u != 회수 %u", (unsigned)st.erase_ok,
          (unsigned)(g1.blocks_reclaimed - g0.blocks_reclaimed));
    CHECK(g1.blocks_reclaimed > g0.blocks_reclaimed, "GC 가 한 번도 회수하지 않음");
    CHECK(g1.move_fail == 0 && g1.erase_fail == 0, "주입하지 않은 GC 실패");
    CHECK(min_free >= 1, "GC 예비 Block 까지 바닥남 (min FREE %u)", min_free);
    CHECK(mock_nand_violations() == 0, "NAND 규칙 위반 %u", (unsigned)mock_nand_violations());

    uint32_t emin = UINT32_MAX, emax = 0;
    for (uint8_t c = 0; c < 8; c++)
        for (uint16_t b = FTL_FIRST_BLOCK; b < FTL_FIRST_BLOCK + FTL_ACTIVE_BLOCKS_PER_CHIP; b++) {
            ftl_block_info_t bi;
            ftl_get_block_info(c, b, &bi);
            if (bi.erase_count < emin) emin = bi.erase_count;
            if (bi.erase_count > emax) emax = bi.erase_count;
        }
    printf("    LPN %4u개 seed %-2u: WAF %.3f | 회수 %u Block, 이동 %u Page | Erase 횟수 %u~%u | min FREE %u\n",
           range, (unsigned)seed, (double)st.program_ok / host, (unsigned)(g1.blocks_reclaimed - g0.blocks_reclaimed),
           (unsigned)moved, (unsigned)emin, (unsigned)emax, min_free);
    printf("        쓰기 1번 최악: GC %u회, 읽기 %u / 쓰기 %u / 지우기 %u → 추정 %.0f ms\n", (unsigned)max_collect,
           (unsigned)worst.reads, (unsigned)worst.programs, (unsigned)worst.erases, est_ms(worst));
}

/* 3. Program 실패 주입 → 실패한 Block 은 은퇴, 새 Block 에서 1번 재시도. 두 번 연속이면 실패 + 기존 데이터 유지 */
static void test_program_fail(void)
{
    printf("[3] Program 실패 주입\n");
    setup(8, 3);
    CHECK(ftl_format(8) == SOLID_OK, "ftl_format");
    for (uint16_t lpn = 0; lpn < 10; lpn++) host_write(lpn);

    /* 한 번 실패 → 재시도 성공 */
    mock_nand_inject(MOCK_OP_PROGRAM, MOCK_ANY_CHIP, MOCK_ANY_BLOCK, NAND_ERR_PROGRAM_FAIL, 1);
    CHECK(host_write(5) == SOLID_OK, "1회 실패 후 재시도 성공 기대");
    CHECK(verify_all() == 0, "재시도 후 읽기 불일치");
    check_table(8, "pf1");

    /* 두 번 연속 실패 → ERR_NAND_PROGRAM_FAIL, LPN 5 는 직전 데이터 그대로 */
    mock_nand_inject(MOCK_OP_PROGRAM, MOCK_ANY_CHIP, MOCK_ANY_BLOCK, NAND_ERR_PROGRAM_FAIL, 2);
    solid_err_t e = host_write(5);
    CHECK(e == ERR_NAND_PROGRAM_FAIL, "2회 실패 → 0x%02X", (unsigned)e);
    CHECK(verify_all() == 0, "실패 후 기존 데이터가 바뀜");
    check_table(8, "pf2");

    /* 첫 실패에서 Block 0 은 은퇴(닫힘): 더 쓰지 않고, GC 가 비우면 BAD 가 된다.
     * LPN 0~9 + 실패한 Page 1 = wp 11, invalid = 옛 LPN 5 + 실패한 Page = 2 */
    ftl_block_info_t bi;
    ftl_get_block_info(0, 0, &bi);
    CHECK(bi.state == FTL_BLK_CLOSED && bi.write_pointer == 11 && bi.invalid_pages == 2,
          "chip0 block0 state %u wp %u invalid %u (CLOSED/11/2 기대)",
          (unsigned)bi.state, bi.write_pointer, bi.invalid_pages);
    CHECK(mock_nand_violations() == 0, "NAND 규칙 위반 %u", (unsigned)mock_nand_violations());
}

/* 4. Correctable ECC 가 한 Block 에서 3번 → 읽은 Page 를 새 Page 로 옮김 (read reclaim) */
static void test_ecc_read_reclaim(void)
{
    printf("[4] ECC 정정 3회 → read reclaim\n");
    setup(8, 4);
    CHECK(ftl_format(8) == SOLID_OK, "ftl_format");
    for (uint16_t lpn = 0; lpn < 64; lpn++) host_write(lpn);   /* chip0 block0 꽉 참 */
    start_stats();
    mock_nand_inject_ecc_corrected(0, 0, 3);
    for (uint16_t lpn = 0; lpn < 3; lpn++) {
        CHECK(ftl_read(lpn, rbuf) == SOLID_OK, "정정 읽기는 성공이어야 함");
    }
    mock_nand_stats_t st;
    mock_nand_get_stats(&st);
    CHECK(st.program_ok == 1, "옮겨 쓴 Page %u (1 기대)", (unsigned)st.program_ok);
    CHECK(ftl_get_ecc_corrected_count() == 3, "ECC 정정 횟수 %u", (unsigned)ftl_get_ecc_corrected_count());
    CHECK(verify_all() == 0, "read reclaim 후 읽기 불일치");
    ftl_block_info_t bi;
    ftl_get_block_info(0, 0, &bi);
    CHECK(bi.valid_pages == 63 && bi.invalid_pages == 1, "block0 valid %u invalid %u (63/1 기대)",
          bi.valid_pages, bi.invalid_pages);
    check_table(8, "ecc");
    CHECK(mock_nand_violations() == 0, "NAND 규칙 위반 %u", (unsigned)mock_nand_violations());
}

/* 5. 공장 Bad Block + 칩 2개만 연결 */
static void test_bad_block_and_two_chips(void)
{
    printf("[5] 공장 Bad Block 2개 + 칩 2개\n");
    setup(2, 5);
    mock_nand_mark_factory_bad(0, 3);
    mock_nand_mark_factory_bad(1, 0);
    CHECK(ftl_format(2) == SOLID_OK, "ftl_format");
    CHECK(ftl_get_free_block_count() == 46, "FREE %u (48-2 기대)", (unsigned)ftl_get_free_block_count());
    ftl_block_info_t bi;
    CHECK(ftl_get_block_info(0, 3, &bi) == SOLID_OK && bi.state == FTL_BLK_BAD, "chip0 block3 BAD");
    CHECK(ftl_get_block_info(2, 0, &bi) == ERR_FTL_RANGE, "연결 안 된 칩은 RANGE");

    start_stats();
    uint32_t err = 0;
    for (uint32_t n = 0; n < 20000; n++) err += host_write((uint16_t)(rnd() % 1000)) != SOLID_OK;
    CHECK(err == 0, "쓰기 실패 %u", (unsigned)err);
    gc_stats_t g;
    gc_get_stats(&g);
    CHECK(g.blocks_reclaimed > 0, "GC 회수 없음");
    CHECK(verify_all() == 0, "읽기 불일치");
    check_table(2, "2chip");
    CHECK(mock_nand_violations() == 0, "NAND 규칙 위반 %u (Bad Block 접근 포함)", (unsigned)mock_nand_violations());
}

/* 6. 서로 다른 LPN 으로 꽉 채움 (칩 2개 = 48 Block = 3,072 Page < 논리 8,192).
 *    무효 Page 가 없으니 GC 가 회수할 것이 없어 NO_SPACE, 이미 쓴 데이터는 유지.
 *    같은 LPN 을 덮어써도 (공간이 없으므로) 데이터가 바뀌면 안 된다 */
static void test_full(void)
{
    printf("[6] 유효 데이터로 꽉 채우기 (칩 2개)\n");
    setup(2, 6);
    CHECK(ftl_format(2) == SOLID_OK, "ftl_format");
    solid_err_t e = SOLID_OK;
    uint16_t lpn = 0;
    while (lpn < LPN_N && (e = host_write(lpn)) == SOLID_OK) lpn++;
    CHECK(e == ERR_FTL_NO_SPACE, "멈춘 이유 0x%02X", (unsigned)e);
    CHECK(lpn == 47u * NAND_PAGES_PER_BLOCK, "들어간 LPN %u (47x64 기대)", lpn);
    CHECK(ftl_get_free_block_count() == 1, "GC 예비 1 기대, FREE %u", ftl_get_free_block_count());
    CHECK(host_write(0) == ERR_FTL_NO_SPACE, "꽉 찬 뒤 덮어쓰기");
    CHECK(verify_all() == 0, "실패한 쓰기가 데이터를 바꿈");
    check_table(2, "full");
    CHECK(mock_nand_violations() == 0, "NAND 규칙 위반 %u", (unsigned)mock_nand_violations());
}

/* GC 이벤트에서 실패 원인별로 세기 (gc_stats_t 는 원인을 나누지 않는다) */
static uint32_t ev_dst_program, ev_src_read, ev_not_free;
static uint32_t storm_dst_program, storm_src_read;   /* 모든 seed 합계 */
static void count_gc_event(gc_event_t ev, uint8_t chip, uint16_t block, uint32_t value)
{
    (void)chip; (void)block;
    if (ev == GC_EV_MOVE_FAIL && value == ERR_FTL_DST_PROGRAM) ev_dst_program++;
    if (ev == GC_EV_MOVE_FAIL && value == ERR_FTL_SRC_READ) ev_src_read++;
    if (ev == GC_EV_ERASE_FAIL) ev_not_free++;   /* Erase 실패 + Program 2회 실패 은퇴 */
}

static uint32_t count_bad(uint8_t chips)
{
    uint32_t bad = 0;
    for (uint8_t c = 0; c < chips; c++) {
        for (uint16_t b = FTL_FIRST_BLOCK; b < FTL_FIRST_BLOCK + FTL_ACTIVE_BLOCKS_PER_CHIP; b++) {
            ftl_block_info_t bi;
            bad += ftl_get_block_info(c, b, &bi) == SOLID_OK && bi.state == FTL_BLK_BAD;
        }
    }
    return bad;
}

#define STORM_LPN    1500u
#define STORM_WRITES 20000u

/* 7. GC 가 도는 중에 Program / Erase / 원본 읽기 실패를 섞는다.
 *    Program 이 2번 실패한 Block 은 은퇴하므로, 은퇴해도 공간이 남는 빈도(500번마다 1번)로 넣는다.
 *    공간이 남아 있으니 쓰기는 하나도 실패하면 안 된다 */
static void test_fault_storm(uint32_t seed)
{
    setup(2, seed);
    CHECK(ftl_format(2) == SOLID_OK, "ftl_format");
    ev_dst_program = ev_src_read = ev_not_free = 0;
    gc_set_logger(count_gc_event);
    uint32_t err = 0, erase_injected = 0;
    for (uint16_t lpn = 0; lpn < STORM_LPN; lpn++) err += host_write(lpn) != SOLID_OK;
    for (uint32_t n = 1; n <= STORM_WRITES; n++) {
        if (n % 500 == 0) mock_nand_inject(MOCK_OP_PROGRAM, MOCK_ANY_CHIP, MOCK_ANY_BLOCK, NAND_ERR_PROGRAM_FAIL, 1);
        if (n % 4001 == 0) {
            mock_nand_inject(MOCK_OP_ERASE, MOCK_ANY_CHIP, MOCK_ANY_BLOCK, NAND_ERR_ERASE_FAIL, 1);
            erase_injected++;
        }
        if (n % 1501 == 0) mock_nand_inject(MOCK_OP_READ, MOCK_ANY_CHIP, MOCK_ANY_BLOCK, NAND_ERR_ECC_UNCORRECTABLE, 1);
        err += host_write((uint16_t)(rnd() % STORM_LPN)) != SOLID_OK;
        if (n % 5000 == 0) {
            mock_nand_clear_injections();
            CHECK(verify_all() == 0, "[storm@%u] 데이터 손실", (unsigned)n);
            check_table(2, "storm");
        }
    }
    gc_set_logger(NULL);
    gc_stats_t g;
    gc_get_stats(&g);
    uint32_t bad = count_bad(2);
    CHECK(err == 0, "공간이 남았는데 쓰기 실패 %u", (unsigned)err);
    storm_dst_program += ev_dst_program;
    storm_src_read += ev_src_read;
    CHECK(bad > erase_injected, "Program 2회 실패 은퇴가 없음 (BAD %u, Erase 실패 주입 %u)", (unsigned)bad,
          (unsigned)erase_injected);
    CHECK(bad == ev_not_free, "BAD %u != GC 가 회수 못 한 Block %u", (unsigned)bad, (unsigned)ev_not_free);
    CHECK(mock_nand_violations() == 0, "NAND 규칙 위반 %u", (unsigned)mock_nand_violations());
    printf("    seed %-2u: 쓰기 실패 %u / %u, GC 이동 실패 Program %u + Read %u, BAD %u, 회수 %u\n", (unsigned)seed,
           (unsigned)err, STORM_WRITES, (unsigned)ev_dst_program, (unsigned)ev_src_read, (unsigned)bad,
           (unsigned)g.blocks_reclaimed);
}

/* 8. Program 실패를 많이(97번마다 1번) 넣어 은퇴로 공간이 바닥날 때까지.
 *    - 정말 공간이 없을 때만 NO_SPACE (남은 여유가 2 Block 미만)
 *    - 그 뒤에는 실패가 사라져도 계속 NO_SPACE, 이미 쓴 데이터는 전부 읽힌다 */
static void test_retire_until_full(uint32_t seed)
{
    setup(2, seed);
    CHECK(ftl_format(2) == SOLID_OK, "ftl_format");
    uint32_t err = 0;
    for (uint16_t lpn = 0; lpn < STORM_LPN; lpn++) err += host_write(lpn) != SOLID_OK;
    CHECK(err == 0, "채우기 실패 %u", (unsigned)err);
    solid_err_t e = SOLID_OK;
    uint32_t n = 0;
    while (n < STORM_WRITES) {
        n++;
        if (n % 97 == 0) mock_nand_inject(MOCK_OP_PROGRAM, MOCK_ANY_CHIP, MOCK_ANY_BLOCK, NAND_ERR_PROGRAM_FAIL, 1);
        if ((e = host_write((uint16_t)(rnd() % STORM_LPN))) != SOLID_OK) break;
    }
    mock_nand_clear_injections();
    uint32_t bad = count_bad(2);
    int slack = (int)((48u - bad) * NAND_PAGES_PER_BLOCK) - (int)STORM_LPN;   /* BAD 를 뺀 Page - 유효 데이터 */
    CHECK(e == ERR_FTL_NO_SPACE, "멈춘 이유 0x%02X (n %u)", (unsigned)e, (unsigned)n);
    CHECK(slack >= 0 && slack < 2 * (int)NAND_PAGES_PER_BLOCK, "남은 여유 %d Page (BAD %u)", slack, (unsigned)bad);
    uint32_t other = 0;
    for (uint32_t k = 0; k < 500; k++) other += host_write((uint16_t)(rnd() % STORM_LPN)) != ERR_FTL_NO_SPACE;
    CHECK(other == 0, "바닥난 뒤 NO_SPACE 가 아닌 결과 %u", (unsigned)other);
    CHECK(count_bad(2) == bad, "바닥난 뒤 BAD 가 바뀜 %u → %u", (unsigned)bad, (unsigned)count_bad(2));
    CHECK(verify_all() == 0, "데이터 손실");
    check_table(2, "retire");
    CHECK(mock_nand_violations() == 0, "NAND 규칙 위반 %u", (unsigned)mock_nand_violations());
    printf("    seed %-2u: %u번째 쓰기에서 NO_SPACE, BAD %u / 48, 남은 여유 %d Page\n", (unsigned)seed, (unsigned)n,
           (unsigned)bad, slack);
}

int main(void)
{
    const uint16_t ranges[] = { 1024, 4096, 6144, 8192 };
    test_sequential_fill();
    printf("[2] 무작위 덮어쓰기 10만 번 + GC → WAF\n");
    for (size_t i = 0; i < sizeof ranges / sizeof ranges[0]; i++)
        for (uint32_t seed = 7; seed <= 9; seed++) test_waf(ranges[i], 100000, seed);
    test_program_fail();
    test_ecc_read_reclaim();
    test_bad_block_and_two_chips();
    test_full();
    printf("[7] GC 중 실패 주입\n");
    for (uint32_t seed = 1; seed <= 10; seed++) test_fault_storm(seed);
    CHECK(storm_dst_program > 0 && storm_src_read > 0, "GC 이동 실패 경로가 실행되지 않음 (Program %u Read %u)",
          (unsigned)storm_dst_program, (unsigned)storm_src_read);
    printf("[8] Program 실패 반복 → Block 은퇴로 공간 부족\n");
    for (uint32_t seed = 1; seed <= 3; seed++) test_retire_until_full(seed);

    mock_nand_destroy();
    printf("checks: %d passed, %d failed\n", checks - fails, fails);
    printf(fails ? "SOME FAILED\n" : "ALL PASS\n");
    return fails ? 1 : 0;
}
