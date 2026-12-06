#ifndef DENOISE_ICS52000_H
#define DENOISE_ICS52000_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Blocking single-mic acquisition at nominal 16 kHz (HSI tolerance).
 * Each call cold-starts the TDM clocks and overwrites count mono PCM16
 * samples. On failure discard the entire buffer. Requires exclusive use
 * of PLL2, SAI1 and PE4/PE5/PE6. No UART I/O or inference during capture. */
bool ics52000_capture(int16_t *samples, size_t count);

#endif
