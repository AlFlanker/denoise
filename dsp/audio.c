#include "audio.h"
#include "model.h"

#include <math.h>
#include <string.h>

enum { FFT_SIZE = 2 * AUDIO_HOP };
static const float pi = 3.14159265358979323846f;

static float window[FFT_SIZE];
static float twiddle_cos[AUDIO_HOP];
static float twiddle_sin[AUDIO_HOP];
static int16_t previous[AUDIO_HOP];
static float overlap[AUDIO_HOP];
static float real[FFT_SIZE], imag[FFT_SIZE];

/* In-place radix-2 transform. The synthesis loop below supplies the inverse
 * scale together with its overlap-add window. */
static void fft(int inverse)
{
    unsigned j = 0;
    for (unsigned i = 1; i < FFT_SIZE; ++i) {
        unsigned bit = FFT_SIZE >> 1;
        while (j & bit) {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
        if (i < j) {
            float tmp = real[i];
            real[i] = real[j];
            real[j] = tmp;
            tmp = imag[i];
            imag[i] = imag[j];
            imag[j] = tmp;
        }
    }
    for (unsigned span = 2; span <= FFT_SIZE; span *= 2) {
        const unsigned half = span / 2;
        const unsigned stride = FFT_SIZE / span;
        for (unsigned base = 0; base < FFT_SIZE; base += span) {
            for (unsigned k = 0; k < half; ++k) {
                const unsigned a = base + k;
                const unsigned b = a + half;
                const unsigned t = k * stride;
                const float c = twiddle_cos[t];
                const float s = inverse ? twiddle_sin[t] : -twiddle_sin[t];
                const float u = real[b] * c - imag[b] * s;
                const float v = real[b] * s + imag[b] * c;
                real[b] = real[a] - u;
                imag[b] = imag[a] - v;
                real[a] += u;
                imag[a] += v;
            }
        }
    }
}

void audio_reset(void)
{
    /* sqrt(periodic Hann) for analysis and synthesis. The two overlapping
     * squared windows sum to one at every sample. */
    for (unsigned i = 0; i < FFT_SIZE; ++i)
        window[i] = sinf(pi * (float)i / FFT_SIZE);
    for (unsigned k = 0; k < AUDIO_HOP; ++k) {
        const float angle = 2.0f * pi * (float)k / FFT_SIZE;
        twiddle_cos[k] = cosf(angle);
        twiddle_sin[k] = sinf(angle);
    }
    memset(previous, 0, sizeof previous);
    memset(overlap, 0, sizeof overlap);
    gtcrn_reset();
}

static int16_t to_pcm16(float value)
{
    const float x = value * 32768.0f;
    if (x >= 32767.0f)
        return INT16_MAX;
    if (x <= -32768.0f)
        return INT16_MIN;
    return (int16_t)(int32_t)(x >= 0 ? x + 0.5f : x - 0.5f);
}

void audio_process(const int16_t input[AUDIO_HOP], int16_t output[AUDIO_HOP])
{
    for (unsigned i = 0; i < AUDIO_HOP; ++i) {
        real[i] = (float)previous[i] * (1.0f / 32768.0f) * window[i];
        real[i + AUDIO_HOP] = (float)input[i] * (1.0f / 32768.0f) * window[i + AUDIO_HOP];
    }
    memcpy(previous, input, sizeof previous);
    memset(imag, 0, sizeof imag);
    fft(0);

    gtcrn_frame(real, imag, real, imag);

    /* Complete Hermitian symmetry required for a real time-domain output. */
    imag[0] = imag[AUDIO_HOP] = 0.0f;
    for (unsigned k = 1; k < AUDIO_HOP; ++k) {
        real[FFT_SIZE - k] = real[k];
        imag[FFT_SIZE - k] = -imag[k];
    }
    fft(1);
    for (unsigned i = 0; i < AUDIO_HOP; ++i) {
        const float head = real[i] * (1.0f / FFT_SIZE) * window[i];
        output[i] = to_pcm16(head + overlap[i]);
        overlap[i] = real[i + AUDIO_HOP] * (1.0f / FFT_SIZE) * window[i + AUDIO_HOP];
    }
}
