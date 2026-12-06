#ifndef DENOISE_STREAM_CLOCK_H
#define DENOISE_STREAM_CLOCK_H

#include <stdbool.h>
#include <stdint.h>

#define STREAM_CORE_HZ 400000000U
#define STREAM_PCLK_HZ 100000000U

/* Reset entry, before starting any peripheral. Failure requires a reset. */
bool stream_clock_init(void);

/* Unsigned subtraction measures intervals < 2^32 cycles (~10.7 s). */
uint32_t stream_cycles(void);

#endif
