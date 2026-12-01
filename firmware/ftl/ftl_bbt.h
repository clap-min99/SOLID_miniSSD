#ifndef SOLID_FTL_BBT_H
#define SOLID_FTL_BBT_H

#include <stdbool.h>
#include <stdint.h>
#include "solid_types.h"

/*
 * 영속 Bad Block Table (FTL 내부용).
 * 불량 Block 목록을 2KiB Page 한 장에 담아, 칩 0의 정상 Block 2개에 한 벌씩(사본 2개) 저장한다.
 * 새 목록은 각 Block의 다음 Page에 이어 쓰고, Block이 차면 그 Block만 지우고 처음부터
 * → 한쪽을 지우는 중이거나 한쪽 Page가 깨져도 다른 쪽에 최신 목록이 남는다.
 * 부팅 때는 후보 Block 8개를 모두 읽어 CRC가 맞는 Page 중 가장 큰 seq를 쓴다.
 * BBT Block이 Erase·Program 실패하면 그 Block도 목록에 넣고 남은 후보로 바꾼다.
 */

#define FTL_BBT_FIRST_CANDIDATE 1023U   /* 칩 0 맨 끝 Block부터 */
#define FTL_BBT_CANDIDATES      8U      /* 1023 ~ 1016. 정상인 앞 2개를 쓰고 나머지는 교체용 */
#define FTL_BBT_MAX_ENTRIES     200U    /* 관리 영역 192 (8칩 × 24) + BBT 후보 8 */

/* NAND에서 BBT를 찾는다. *found = false면 처음 부팅(포맷 필요). 목록은 비운 상태로 시작 */
solid_err_t ftl_bbt_load(bool *found);

bool ftl_bbt_is_bad(uint8_t chip, uint16_t block);

/* 목록에 추가 (RAM만). 이미 있으면 무시. 가득 차면 ERR_FTL_INTERNAL */
solid_err_t ftl_bbt_add(uint8_t chip, uint16_t block);

/* 현재 목록을 NAND에 새 Page로 저장 */
solid_err_t ftl_bbt_save(void);

uint16_t ftl_bbt_count(void);

#endif /* SOLID_FTL_BBT_H */
