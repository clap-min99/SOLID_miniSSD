#ifndef SOLID_FTL_METADATA_H
#define SOLID_FTL_METADATA_H

#include <stdint.h>

static inline uint32_t ftl_meta_crc32(const uint8_t *p, uint32_t count)
{
    uint32_t crc = 0xFFFFFFFFU;
    while (count-- != 0) {
        crc ^= *p++;
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
        }
    }
    return ~crc;
}

static inline uint32_t ftl_meta_get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline void ftl_meta_put32(uint8_t *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) {
        p[i] = (uint8_t)(value >> (8U * i));
    }
}

#endif
