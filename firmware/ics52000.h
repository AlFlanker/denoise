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

enum { ICS52000_HOP = 256 };

/* Continuous image only. Start performs the same clock-only and settling
 * intervals as capture. The interrupt produces ordered hops while the caller
 * runs inference. Read is nonblocking: 1 = complete hop, 0 = pending,
 * -1 = hardware/queue error (discard out, stop, restart a new session). */
bool ics52000_stream_start(void);
int ics52000_stream_read(int16_t out[ICS52000_HOP]);
void ics52000_stream_stop(void);
/* Called from DMA1_Stream0_IRQHandler in the continuous image. */
void ics52000_stream_irq(void);

#endif
