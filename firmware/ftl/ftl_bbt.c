#include "ftl_bbt.h"
#include "ftl_alloc.h"
#include "ftl_metadata.h"

/*
 * BBT Page 형식 (2,048B, 리틀 엔디언)
 *   [0]        0xFF        Main[0] 공장 마커 자리를 비워 둔다 → BBT Block도 공장 검사로 계속 찾을 수 있음
 *   [1..3]     "BBT"
 *   [4..7]     seq         저장할 때마다 +1. 부팅 때 CRC가 맞는 Page 중 가장 큰 seq를 쓴다
 *   [8..9]     count
 *   [10..]     count × {chip(1B), block(2B)}
 *   [2044..]   CRC-32 ([0..2043])
 */
#define HDR      10U
#define CRC_OFF  (NAND_PAGE_SIZE - 4U)

typedef struct {
    uint8_t  chip;
    uint16_t block;
} bbt_entry_t;


static bbt_entry_t entries[FTL_BBT_MAX_ENTRIES];
static uint16_t    count;
static uint32_t    seq;
static uint8_t     page[NAND_PAGE_SIZE];

/* 같은 목록을 Block 2개에 한 벌씩 저장한다 (사본 2개).
 * 한쪽 Page가 깨지거나 Block이 고장 나도 다른 쪽에서 읽고, 고장 난 Block은 후보 중 다른 것으로 바꾼다 */
static uint8_t     n_act;        /* 쓰고 있는 BBT Block 수 (보통 2, 후보가 다 떨어지면 줄어듦) */
static uint16_t    act[2];       /* 칩 0 Block 번호 */
static uint8_t     next[2];      /* 각 Block에서 다음에 쓸 Page. 64면 지우고 0부터 */

static uint32_t crc32(const uint8_t *p, uint32_t n)
{
    uint32_t c = 0xFFFFFFFFU;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++) {
            c = (c >> 1) ^ (0xEDB88320U & (0U - (c & 1U)));
        }
    }
    return ~c;
}

static uint32_t get32(const uint8_t *p) { return p[0] | p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void     put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

/* page[]가 올바른 BBT면 true */
static bool page_valid(void)
{
    uint16_t n = (uint16_t)(page[8] | page[9] << 8);
    return page[0] == 0xFF && page[1] == 'B' && page[2] == 'B' && page[3] == 'T' &&
           n <= FTL_BBT_MAX_ENTRIES && ftl_meta_get32(page + CRC_OFF) == ftl_meta_crc32(page, CRC_OFF);
}

/* page[]가 전부 FF(지워진 Page)인지 */
static bool page_blank(void)
{
    for (uint16_t i = 0; i < NAND_PAGE_SIZE; i++) {
        if (page[i] != 0xFF) {
            return false;
        }
    }
    return true;
}

static bool is_active(uint16_t b)
{
    for (uint8_t i = 0; i < n_act; i++) {
        if (act[i] == b) {
            return true;
        }
    }
    return false;
}

/* 아직 안 쓰는 후보 중 정상인 Block 하나. 없으면 false */
static bool pick_candidate(uint16_t *out)
{
    for (uint16_t k = 0; k < FTL_BBT_CANDIDATES; k++) {
        uint16_t b = (uint16_t)(FTL_BBT_FIRST_CANDIDATE - k);
        bool bad = true;
        if (is_active(b) || ftl_bbt_is_bad(0, b) ||
            nand_is_factory_bad_block(0, b, &bad) != NAND_OK || bad) {
            continue;
        }
        *out = b;
        return true;
    }
    return false;
}

/* 후보 Block 8개를 처음부터 읽어 가장 큰 seq의 BBT를 찾는다.
 * 깨진 Page(ECC 실패·CRC 불일치)는 건너뛰고, 처음 나온 빈 Page에서 그 Block 검색을 끝낸다 */
solid_err_t ftl_bbt_load(bool *found)
{
    count = 0;
    seq = 0;
    n_act = 0;
    *found = false;

    uint8_t used[FTL_BBT_CANDIDATES] = {0};   /* Block마다 마지막으로 쓴 Page + 1 */
    int best_blk = -1, best_page = -1;
    for (uint16_t k = 0; k < FTL_BBT_CANDIDATES; k++) {
        uint16_t b = (uint16_t)(FTL_BBT_FIRST_CANDIDATE - k);
        bool bad = false;
        nand_result_t r = nand_is_factory_bad_block(0, b, &bad);
        if (r != NAND_OK) {
            return ftl_from_nand(r);
        }
        if (bad) {
            continue;
        }
        for (uint8_t p = 0; p < NAND_PAGES_PER_BLOCK; p++) {
            nand_ecc_t ecc;
            nand_addr_t a = { .chip = 0, .block = b, .page = p };
            r = nand_read_page(a, page, &ecc);
            if (r == NAND_ERR_ECC_UNCORRECTABLE) {
                used[k] = (uint8_t)(p + 1);   /* 깨진 Page: 다음 Page부터 계속 */
                continue;
            }
            if (r != NAND_OK) {
                return ftl_from_nand(r);
            }
            if (page_valid()) {
                used[k] = (uint8_t)(p + 1);
                uint32_t s = get32(page + 4);
                if (best_blk < 0 || s > seq) {
                    seq = s;
                    best_blk = k;
                    best_page = p;
                }
            } else if (page_blank()) {
                break;
            } else {
                used[k] = (uint8_t)(p + 1);   /* 쓰다 만 Page 등 */
            }
        }
    }

    if (best_blk >= 0) {
        nand_ecc_t ecc;
        nand_addr_t a = { .chip = 0, .block = (uint16_t)(FTL_BBT_FIRST_CANDIDATE - best_blk),
                          .page = (uint8_t)best_page };
        nand_result_t r = nand_read_page(a, page, &ecc);
        if (r != NAND_OK || !page_valid()) {
            return r != NAND_OK ? ftl_from_nand(r) : ERR_FTL_INTERNAL;
        }
        count = (uint16_t)(page[8] | page[9] << 8);
        for (uint16_t i = 0; i < count; i++) {
            const uint8_t *q = page + HDR + i * 3U;
            entries[i] = (bbt_entry_t){ .chip = q[0], .block = (uint16_t)(q[1] | q[2] << 8) };
        }
        *found = true;
    }

    /* 쓸 Block 2개: 공장 정상이고 BBT 목록(고장 난 BBT Block 포함)에 없는 앞쪽 후보 */
    for (uint16_t k = 0; k < FTL_BBT_CANDIDATES && n_act < 2; k++) {
        uint16_t b = (uint16_t)(FTL_BBT_FIRST_CANDIDATE - k);
        bool bad = false;
        nand_result_t r = nand_is_factory_bad_block(0, b, &bad);
        if (r != NAND_OK) {
            return ftl_from_nand(r);
        }
        if (!bad && !ftl_bbt_is_bad(0, b)) {
            act[n_act] = b;
            next[n_act] = used[k];
            n_act++;
        }
    }
    return n_act > 0 ? SOLID_OK : ERR_FTL_NO_SPACE;
}

bool ftl_bbt_is_bad(uint8_t chip, uint16_t block)
{
    for (uint16_t i = 0; i < count; i++) {
        if (entries[i].chip == chip && entries[i].block == block) {
            return true;
        }
    }
    return false;
}

solid_err_t ftl_bbt_add(uint8_t chip, uint16_t block)
{
    if (ftl_bbt_is_bad(chip, block)) {
        return SOLID_OK;
    }
    if (count >= FTL_BBT_MAX_ENTRIES) {
        return ERR_FTL_INTERNAL;
    }
    entries[count++] = (bbt_entry_t){ .chip = chip, .block = block };
    return SOLID_OK;
}

uint16_t ftl_bbt_count(void)
{
    return count;
}

static void build_page(void)
{
    for (uint16_t i = 0; i < NAND_PAGE_SIZE; i++) {
        page[i] = 0xFF;
    }
    seq++;
    page[1] = 'B'; page[2] = 'B'; page[3] = 'T';
    ftl_meta_put32(page + 4, seq);
    page[8] = (uint8_t)count;
    page[9] = (uint8_t)(count >> 8);
    for (uint16_t i = 0; i < count; i++) {
        uint8_t *q = page + HDR + i * 3U;
        q[0] = entries[i].chip;
        q[1] = (uint8_t)entries[i].block;
        q[2] = (uint8_t)(entries[i].block >> 8);
    }
    put32(page + CRC_OFF, crc32(page, CRC_OFF));
}

/* act[i]가 고장: 목록에 넣고 다른 후보로 바꾼다. 후보가 없으면 그 사본은 포기 */
static void replace_active(uint8_t i)
{
    (void)ftl_bbt_add(0, act[i]);
    uint16_t b;
    if (pick_candidate(&b)) {
        act[i] = b;
        next[i] = NAND_PAGES_PER_BLOCK;   /* 쓰기 전에 지우게 */
    } else {
        act[i] = act[n_act - 1U];
        next[i] = next[n_act - 1U];
        n_act--;
    }
    build_page();   /* 고장 난 Block도 목록에 들어가게 다시 만든다 */
}

/* 사본 하나 쓰기. 지우기·쓰기 실패면 Block을 바꿔 가며 다시 */
static solid_err_t write_copy(uint8_t i)
{
    for (uint16_t tries = 0; tries < FTL_BBT_CANDIDATES && i < n_act; tries++) {
        nand_result_t r = NAND_OK;
        if (next[i] >= NAND_PAGES_PER_BLOCK) {
            r = nand_erase_block(0, act[i]);
            if (r == NAND_OK) {
                next[i] = 0;
            }
        }
        if (r == NAND_OK) {
            nand_addr_t a = { .chip = 0, .block = act[i], .page = next[i] };
            r = nand_program_page(a, page);
            if (r == NAND_OK) {
                next[i]++;
                return SOLID_OK;
            }
        }
        if (r != NAND_ERR_PROGRAM_FAIL && r != NAND_ERR_ERASE_FAIL) {
            return ftl_from_nand(r);
        }
        replace_active(i);
    }
    return ERR_NAND_PROGRAM_FAIL;
}

/* 현재 목록을 사본 2개에 새 Page로 저장. 하나라도 성공하면 OK */
solid_err_t ftl_bbt_save(void)
{
    build_page();
    solid_err_t last = ERR_NAND_PROGRAM_FAIL;
    bool ok = false;
    for (uint8_t i = 0; i < n_act; i++) {
        solid_err_t e = write_copy(i);
        if (e == SOLID_OK) {
            ok = true;
        } else {
            last = e;
        }
    }
    return ok ? SOLID_OK : last;
}
