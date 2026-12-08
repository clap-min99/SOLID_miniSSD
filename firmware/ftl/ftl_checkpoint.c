#include "ftl_checkpoint.h"

#include "ftl_alloc.h"
#include "ftl_bbt.h"
#include "ftl_map.h"
#include "ftl_metadata.h"

/* 칩 0의 1015~1008번 블록을 체크포인트 후보로 쓴다. 데이터 영역과 BBT 영역은 별도다. */
#define FIRST_CANDIDATE (FTL_BBT_FIRST_CANDIDATE - FTL_BBT_CANDIDATES)
#define CANDIDATES 8U
#define VERSION 1U
#define CRC_OFFSET (NAND_PAGE_SIZE - 4U)
#define MAP_ENTRIES_PER_PAGE ((CRC_OFFSET - 1U) / 2U)
#define MAP_PAGES ((FTL_LOGICAL_PAGE_COUNT + MAP_ENTRIES_PER_PAGE - 1U) / MAP_ENTRIES_PER_PAGE)
#define ALLOC_PAGE MAP_PAGES
#define COMMIT_PAGE (ALLOC_PAGE + 1U)
#define DIRTY_PAGE (COMMIT_PAGE + 1U)
#define CHECKPOINT_MAGIC 0x4B435446U

_Static_assert(FIRST_CANDIDATE + 1U - CANDIDATES >= FTL_FIRST_BLOCK + FTL_RESERVED_BLOCKS_PER_CHIP,
               "Checkpoint blocks must be outside the FTL data region");
_Static_assert(DIRTY_PAGE < NAND_PAGES_PER_BLOCK, "Checkpoint must fit in one block");
/* 할당기 기록은 한 Page에 들어가야 한다. 칩당 Block을 늘리면서 8칩 전부는 못 담으므로
 * 체크포인트가 다룰 수 있는 칩 수를 따로 둔다 (보드 빌드는 NAND_CHIP_COUNT). */
#if FTL_CHECKPOINT_BLOCK_BYTES * FTL_ACTIVE_BLOCKS_PER_CHIP * NAND_MAX_CHIPS < CRC_OFFSET
#define CKPT_MAX_CHIPS NAND_MAX_CHIPS
#elif defined(NAND_CHIP_COUNT)
#define CKPT_MAX_CHIPS NAND_CHIP_COUNT
#else
#error "FTL_ACTIVE_BLOCKS_PER_CHIP가 크면 NAND_CHIP_COUNT를 지정해야 합니다"
#endif
_Static_assert(FTL_CHECKPOINT_BLOCK_BYTES * FTL_ACTIVE_BLOCKS_PER_CHIP * CKPT_MAX_CHIPS < CRC_OFFSET,
               "Allocator records must fit in one page");
_Static_assert((uint32_t)FTL_PPN_COUNT <= INVALID_PPN, "PPN must fit in ppn_t");

static uint16_t slot_blocks[2];
static int active_slot = -1;
static uint32_t generation;
static bool dirty;
static uint8_t page[NAND_PAGE_SIZE];

static void blank_page(void)
{
    for (unsigned i = 0; i < NAND_PAGE_SIZE; ++i) {
        page[i] = 0xFFU;
    }
}

static bool page_is_blank(void)
{
    for (unsigned i = 0; i < NAND_PAGE_SIZE; ++i) {
        if (page[i] != 0xFFU) {
            return false;
        }
    }
    return true;
}

static nand_result_t read_page(unsigned slot, uint8_t index)
{
    nand_ecc_t ecc = NAND_ECC_UNKNOWN;
    nand_addr_t addr = { .chip = 0, .block = slot_blocks[slot], .page = index };
    nand_result_t result = nand_read_page(addr, page, &ecc);
    if (result == NAND_OK && ecc == NAND_ECC_UNCORRECTABLE) {
        return NAND_ERR_ECC_UNCORRECTABLE;
    }
    return result == NAND_OK && ecc == NAND_ECC_UNKNOWN ? NAND_ERR_IO : result;
}

static solid_err_t read_record(unsigned slot, uint8_t index)
{
    nand_result_t result = read_page(slot, index);
    if (result == NAND_ERR_ECC_UNCORRECTABLE) {
        return ERR_FTL_META_CORRUPT;
    }
    if (result != NAND_OK) {
        return ftl_from_nand(result);
    }
    return ftl_meta_get32(page + CRC_OFFSET) == ftl_meta_crc32(page, CRC_OFFSET)
        ? SOLID_OK : ERR_FTL_META_CORRUPT;
}

static solid_err_t write_record(unsigned slot, uint8_t index)
{
    nand_addr_t addr = { .chip = 0, .block = slot_blocks[slot], .page = index };
    ftl_meta_put32(page + CRC_OFFSET, ftl_meta_crc32(page, CRC_OFFSET));
    return ftl_from_nand(nand_program_page(addr, page));
}

static solid_err_t find_slots(void)
{
    unsigned found = 0;
    for (unsigned i = 0; i < CANDIDATES && found < 2; ++i) {
        uint16_t block = (uint16_t)(FIRST_CANDIDATE - i);
        bool bad;
        nand_result_t result = nand_is_factory_bad_block(0, block, &bad);
        if (result != NAND_OK) {
            return ftl_from_nand(result);
        }
        if (!bad) {
            slot_blocks[found++] = block;
        }
    }
    return found == 2 ? SOLID_OK : ERR_FTL_NO_SPACE;
}

solid_err_t ftl_checkpoint_clear(void)
{
    active_slot = -1;
    generation = 0;
    dirty = false;
    solid_err_t result = find_slots();
    if (result != SOLID_OK) {
        return result;
    }
    /* 데이터 블록을 지우기 전에 기존 체크포인트 두 개를 모두 무효화한다. */
    for (unsigned slot = 0; slot < 2; ++slot) {
        nand_result_t erased = nand_erase_block(0, slot_blocks[slot]);
        if (erased != NAND_OK) {
            return ftl_from_nand(erased);
        }
    }
    return SOLID_OK;
}

static solid_err_t read_commit(unsigned slot)
{
    nand_result_t result = read_page(slot, COMMIT_PAGE);
    if (result == NAND_ERR_ECC_UNCORRECTABLE) {
        return ERR_FTL_META_CORRUPT;
    }
    if (result != NAND_OK) {
        return ftl_from_nand(result);
    }
    if (!page_is_blank()) {
        return ftl_meta_get32(page + 1) == CHECKPOINT_MAGIC &&
               ftl_meta_get32(page + CRC_OFFSET) == ftl_meta_crc32(page, CRC_OFFSET)
            ? SOLID_OK : ERR_FTL_META_CORRUPT;
    }
    /* 완료 표시가 비어 있으면 첫 Page를 읽어 저장 도중에 중단됐는지 확인한다. */
    nand_result_t first = read_page(slot, 0);
    if (first == NAND_ERR_ECC_UNCORRECTABLE) {
        return ERR_FTL_META_CORRUPT;
    }
    if (first != NAND_OK) {
        return ftl_from_nand(first);
    }
    return page_is_blank() ? ERR_FTL_NO_META : ERR_FTL_META_CORRUPT;
}

solid_err_t ftl_checkpoint_restore(uint8_t chip_count)
{
    if (chip_count > CKPT_MAX_CHIPS) {
        return ERR_FTL_BAD_STATE;
    }
    active_slot = -1;
    dirty = false;
    solid_err_t result = find_slots();
    if (result != SOLID_OK) {
        return result;
    }
    bool corrupt = false;
    bool compatible = false;
    for (unsigned slot = 0; slot < 2; ++slot) {
        result = read_commit(slot);
        if (result == ERR_FTL_NO_META || result == ERR_FTL_META_CORRUPT) {
            corrupt |= result == ERR_FTL_META_CORRUPT;
            continue;
        }
        if (result != SOLID_OK) {
            return result;
        }
        uint32_t candidate = ftl_meta_get32(page + 5);
        uint32_t delta = candidate - generation;
        if (active_slot < 0 || (delta != 0 && delta < 0x80000000U)) {
            active_slot = (int)slot;
            generation = candidate;
            compatible = page[9] == VERSION && page[10] == chip_count;
        }
    }
    if (active_slot < 0) {
        return corrupt ? ERR_FTL_META_CORRUPT : ERR_FTL_NO_META;
    }
    if (!compatible) {
        return ERR_FTL_META_CORRUPT;
    }
    nand_result_t marker = read_page((unsigned)active_slot, DIRTY_PAGE);
    if (marker != NAND_OK) {
        return marker == NAND_ERR_ECC_UNCORRECTABLE ? ERR_FTL_META_CORRUPT : ftl_from_nand(marker);
    }
    if (!page_is_blank()) {
        return ERR_FTL_META_CORRUPT;
    }

    result = read_record((unsigned)active_slot, ALLOC_PAGE);
    if (result != SOLID_OK) {
        return result;
    }
    result = ftl_alloc_restore(chip_count, page + 1);
    if (result != SOLID_OK) {
        return result;
    }

    uint16_t lpn = 0;
    for (uint8_t index = 0; index < MAP_PAGES; ++index) {
        result = read_record((unsigned)active_slot, index);
        if (result != SOLID_OK) {
            return result;
        }
        for (unsigned i = 0; i < MAP_ENTRIES_PER_PAGE && lpn < FTL_LOGICAL_PAGE_COUNT; ++i) {
            unsigned offset = 1U + 2U * i;
            ppn_t ppn = (ppn_t)(page[offset] | (uint16_t)page[offset + 1U] << 8);
            if (ppn == INVALID_PPN) {
                ++lpn;
                continue;
            }
            if (ftl_page_set_valid(ppn) != SOLID_OK || !ftl_map_set(lpn++, ppn)) {
                return ERR_FTL_META_CORRUPT;
            }
        }
    }
    return SOLID_OK;
}

solid_err_t ftl_checkpoint_begin_update(void)
{
    if (active_slot < 0) {
        return ERR_FTL_NOT_READY;
    }
    if (dirty) {
        return SOLID_OK;
    }
    blank_page();
    page[1] = 0;
    solid_err_t result = write_record((unsigned)active_slot, DIRTY_PAGE);
    if (result == SOLID_OK) {
        dirty = true;
    }
    return result;
}

solid_err_t ftl_checkpoint_save(uint8_t chip_count)
{
    if (chip_count > CKPT_MAX_CHIPS) {
        return ERR_FTL_BAD_STATE;
    }
    if (active_slot >= 0 && !dirty) {
        return SOLID_OK;
    }
    unsigned slot = active_slot < 0 ? 0U : (unsigned)active_slot ^ 1U;
    if (active_slot >= 0) {
        nand_result_t erased = nand_erase_block(0, slot_blocks[slot]);
        if (erased != NAND_OK) {
            return ftl_from_nand(erased);
        }
    }

    uint16_t lpn = 0;
    for (uint8_t index = 0; index < MAP_PAGES; ++index) {
        blank_page();
        for (unsigned i = 0; i < MAP_ENTRIES_PER_PAGE && lpn < FTL_LOGICAL_PAGE_COUNT; ++i) {
            ppn_t ppn;
            (void)ftl_map_get(lpn++, &ppn);
            page[1U + 2U * i] = (uint8_t)ppn;
            page[2U + 2U * i] = (uint8_t)(ppn >> 8);
        }
        solid_err_t result = write_record(slot, index);
        if (result != SOLID_OK) {
            return result;
        }
    }

    blank_page();
    unsigned offset = 1;
    for (uint8_t chip = 0; chip < chip_count; ++chip) {
        for (uint16_t block = FTL_FIRST_BLOCK; block < FTL_FIRST_BLOCK + FTL_ACTIVE_BLOCKS_PER_CHIP; ++block) {
            ftl_block_info_t info;
            solid_err_t result = ftl_get_block_info(chip, block, &info);
            if (result != SOLID_OK || info.state == FTL_BLK_RESERVED) {
                return ERR_FTL_BAD_STATE;
            }
            page[offset] = info.state == FTL_BLK_BAD ? FTL_CHECKPOINT_BAD_BLOCK : info.write_pointer;
            ftl_meta_put32(page + offset + 1, info.erase_count);
            offset += FTL_CHECKPOINT_BLOCK_BYTES;
        }
    }
    solid_err_t result = write_record(slot, ALLOC_PAGE);
    if (result != SOLID_OK) {
        return result;
    }
    blank_page();
    ftl_meta_put32(page + 1, CHECKPOINT_MAGIC);
    ftl_meta_put32(page + 5, generation + 1U);
    page[9] = VERSION;
    page[10] = chip_count;
    result = write_record(slot, COMMIT_PAGE);
    if (result == SOLID_OK) {
        ++generation;
        active_slot = (int)slot;
        dirty = false;
    }
    return result;
}
