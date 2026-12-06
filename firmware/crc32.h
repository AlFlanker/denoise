#ifndef DENOISE_CRC32_H
#define DENOISE_CRC32_H

#include <stddef.h>
#include <stdint.h>

/* IEEE CRC-32, reflected. Start at UINT32_MAX and complement the result. */
uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t length);

#endif
