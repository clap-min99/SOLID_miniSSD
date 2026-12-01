#ifndef SOLID_FTL_ALLOC_H
#define SOLID_FTL_ALLOC_H

#include <stdbool.h>
#include <stdint.h>
#include "solid_types.h"
#include "address_mapper.h"
#include "ftl_gc.h"

/* Block 표와 Page 할당기 (FTL-02). FTL 내부용, GC는 ftl_gc.h만 include */

#define FTL_GC_RESERVED_BLOCKS 1U  /* 마지막 Free Block 1개는 GC 전용 */
#define FTL_PROGRAM_FAIL_RETIRE 2U /* 같은 Block에서 Program이 이 횟수만큼 실패하면 은퇴 */

/* 명시적 포맷 경로에서만 호출한다. 정상 데이터 블록을 Erase 후 FREE로 만든다. */
solid_err_t ftl_alloc_init(uint8_t chip_count);

/* 블록 상태를 먼저 복원한다. 유효 Page 비트맵은 이후 L2P 매핑으로 재구성한다. */
solid_err_t ftl_alloc_restore(uint8_t chip_count, const uint8_t *records);

/* 다음 빈 Page 하나를 예약. Host(for_gc = false)는 GC 예비 Block을 열지 못한다 */
solid_err_t ftl_alloc_page(bool for_gc, ppn_t *out);

/* Program 성공한 Page를 유효로 / 덮어써져 버려진 Page를 무효로 */
solid_err_t ftl_page_set_valid(ppn_t ppn);
solid_err_t ftl_page_set_invalid(ppn_t ppn);

/* GC 이동용: RESERVED Block의 가장 앞 유효 Page를 *ppn에. 없으면 INVALID_PPN.
 * RESERVED가 아니면 ERR_FTL_BAD_STATE */
solid_err_t ftl_victim_next_valid(uint8_t chip, uint16_t block, ppn_t *ppn);

/* Program 실패(P-FAIL)한 ppn의 Block 실패 횟수 +1. 열린 Block이면 바로 닫는다.
 * 남은 유효 Page는 GC가 옮기고, 회수할 때
 *   횟수 < FTL_PROGRAM_FAIL_RETIRE : 평소처럼 Erase → FREE (한 번 더 기회. 보호 영역·일시적 문제일 수 있음)
 *   횟수 >= FTL_PROGRAM_FAIL_RETIRE : Erase 안 하고 BAD + BBT 기록 (은퇴) */
void ftl_block_note_program_fail(ppn_t ppn);

/* ppn이 속한 Block의 Correctable ECC 횟수를 1 올리고 새 값을 돌려준다 (범위 밖이면 0) */
uint8_t ftl_block_note_ecc_corrected(ppn_t ppn);

/* 드라이버 결과(NAND_ERR_*)를 공통 코드(ERR_NAND_*)로 바꾼다 */
solid_err_t ftl_from_nand(nand_result_t r);

#endif /* SOLID_FTL_ALLOC_H */
