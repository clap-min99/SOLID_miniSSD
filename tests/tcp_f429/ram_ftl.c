/* BACKEND=ram: NAND 대신 보드 RAM에 저장 (TCP·HIL 확인용). 쓴 순서대로 칸을 준다 */
#include <string.h>

#include "ftl.h"
#include "nand.h"

#define RAM_PAGES 32u

static uint8_t data[RAM_PAGES][NAND_PAGE_SIZE];
static uint16_t owner[RAM_PAGES];
static uint32_t used;

static int find(uint16_t lpn)
{
    for (uint32_t i = 0; i < used; ++i) {
        if (owner[i] == lpn)
            return (int)i;
    }
    return -1;
}

solid_err_t ftl_write(uint16_t lpn, const uint8_t *buf)
{
    int i = find(lpn);
    if (i < 0) {
        if (used == RAM_PAGES)
            return ERR_FTL_NO_SPACE;
        i = (int)used++;
        owner[i] = lpn;
    }
    memcpy(data[i], buf, NAND_PAGE_SIZE);
    return SOLID_OK;
}

solid_err_t ftl_read(uint16_t lpn, uint8_t *buf)
{
    int i = find(lpn);
    if (i < 0)
        return ERR_FTL_UNMAPPED;
    memcpy(buf, data[i], NAND_PAGE_SIZE);
    return SOLID_OK;
}
