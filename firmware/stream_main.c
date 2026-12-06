#include "audio.h"
#include "crc32.h"
#include "ics52000.h"
#include "stream_clock.h"
#include "stream_uart.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum { ACK = 1, PCM, END, ERROR };
enum { MIC_START_FAILED = 1, MIC_CAPTURE_FAILED, DEADLINE_MISSED, UART_FAILED };
enum { HOP_BUDGET = (STREAM_CORE_HZ / AUDIO_SAMPLE_RATE) * AUDIO_HOP };
_Static_assert((int)ICS52000_HOP == (int)AUDIO_HOP, "DMA and inference hops must match");

static int16_t input[AUDIO_HOP], output[AUDIO_HOP];
static const int16_t silence[AUDIO_HOP];

static void put_u32(uint8_t *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
        p[i] = (uint8_t)(value >> (8 * i));
}

static bool send_frame(uint8_t kind, uint32_t seq, uint32_t cycles,
                       const void *payload, uint16_t length)
{
    uint8_t wire[16 + sizeof(output) + 4] = {'G', 'T', 'M', '1', 1, kind};
    wire[6] = (uint8_t)length;
    wire[7] = (uint8_t)(length >> 8);
    put_u32(wire + 8, seq);
    put_u32(wire + 12, cycles);
    if (length)
        memcpy(wire + 16, payload, length);
    put_u32(wire + 16 + length, ~crc32_update(UINT32_MAX, wire + 4, 12 + length));

    /* Normally the previous packet has drained while the next hop arrived.
     * At shutdown PCM and END are adjacent. Allow the last stop bit to leave. */
    uint32_t start = stream_cycles();
    while (!stream_uart_idle()) {
        if (stream_uart_fault() || (uint32_t)(stream_cycles() - start) > STREAM_CORE_HZ / 40)
            return false;
    }
    return stream_uart_send(wire, 20 + length);
}

static uint8_t process_hop(const int16_t *samples, bool emit, uint32_t *seq, uint32_t *peak)
{
    uint32_t start = stream_cycles();
    audio_process(samples, output);
    uint32_t elapsed = stream_cycles() - start;
    if (elapsed > *peak)
        *peak = elapsed;
    if (elapsed > HOP_BUDGET)
        return DEADLINE_MISSED;
    if (emit) {
        if (!send_frame(PCM, *seq, elapsed, output, sizeof(output)))
            return UART_FAILED;
        ++*seq;
    }
    return 0;
}

/* One S command starts a fresh model state and DMA capture. Q drains only
 * the overlap for the input already accepted by the network. */
static void stream_session(void)
{
    uint32_t seq = 0, peak = 0;
    bool have_input = false;
    uint8_t error = 0;
    audio_reset();
    if (!ics52000_stream_start()) {
        error = MIC_START_FAILED;
    } else {
        if (!send_frame(ACK, 0, STREAM_CORE_HZ, NULL, 0))
            error = UART_FAILED;
        while (!error) {
            if (stream_uart_fault()) {
                error = UART_FAILED;
                break;
            }
            if (stream_uart_rx() == 'Q')
                break;
            int ready = ics52000_stream_read(input);
            if (ready < 0) {
                error = MIC_CAPTURE_FAILED;
                break;
            }
            if (ready > 0) {
                error = process_hop(input, have_input, &seq, &peak);
                have_input = true;
            }
        }
        ics52000_stream_stop();
        if (!error && have_input)
            error = process_hop(silence, true, &seq, &peak);
    }

    if (!error && send_frame(END, seq, peak, NULL, 0))
        return;
    if (!error)
        error = UART_FAILED;
    /* The adapter may have seen only a partial frame on a failed transfer.
     * Attempt a diagnostic on a recovered UART; clients also detect CRC or timeout. */
    if (error == UART_FAILED)
        stream_uart_init();
    send_frame(ERROR, seq, peak, &error, 1);
}

int main(void)
{
    if (!stream_clock_init())
        for (;;) { __asm volatile ("wfi"); }
    stream_uart_init();
    for (;;) {
        if (stream_uart_rx() == 'S')
            stream_session();
    }
}
