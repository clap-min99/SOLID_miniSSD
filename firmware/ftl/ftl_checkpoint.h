#ifndef SOLID_FTL_CHECKPOINT_H
#define SOLID_FTL_CHECKPOINT_H

#include <stdbool.h>
#include <stdint.h>
#include "solid_types.h"

#define FTL_CHECKPOINT_BLOCK_BYTES 5U
#define FTL_CHECKPOINT_BAD_BLOCK 0xFFU

solid_err_t ftl_checkpoint_clear(void);
solid_err_t ftl_checkpoint_restore(uint8_t chip_count);
solid_err_t ftl_checkpoint_save(uint8_t chip_count);
solid_err_t ftl_checkpoint_begin_update(void);

#endif
