#ifndef DENOISE_AUDIO_H
#define DENOISE_AUDIO_H

#include <stdint.h>

enum { AUDIO_SAMPLE_RATE = 16000, AUDIO_HOP = 256 };

/* Single-stream, non-reentrant. Reset once before processing a new recording. */
void audio_reset(void);

/* Output belongs to the previous hop. Discard the first output, then feed a
 * final zero hop to drain the tail. Zero-pad any short final input hop. */
void audio_process(const int16_t input[AUDIO_HOP], int16_t output[AUDIO_HOP]);

#endif
