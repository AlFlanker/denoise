#include "audio.h"
#include "ics52000.h"
#include "usart3.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { RESET = 1, BLOCK = 2, CAPTURE = 3, ERROR = 0x7F };
enum { BAD_CRC = 1, BAD_REQUEST = 2, BAD_SEQUENCE = 3, CAPTURE_FAILED = 4 };
enum { PCM_BYTES = AUDIO_HOP * sizeof(int16_t) };

static int16_t input[AUDIO_HOP], output[AUDIO_HOP];
/* Capture the complete recording before sending it over the slower UART. */
static int16_t recording[AUDIO_SAMPLE_RATE];
_Static_assert(sizeof(recording) <= UINT16_MAX, "CAPTURE must fit one response");
static uint8_t next_sequence;
static bool synchronized, have_output;
static uint32_t last_block_crc;

static bool receive_bytes(uint8_t *buffer, size_t length)
{
    for (size_t i = 0; i < length; ++i) {
        int byte = serial_receive();
        if (byte < 0)
            return false;
        buffer[i] = (uint8_t)byte;
    }
    return true;
}

static void wait_for_header(void)
{
    const char prefix[] = "GTC1";
    unsigned matched = 0;
    while (matched != sizeof(prefix) - 1) {
        int byte = serial_receive();
        if (byte == prefix[matched])
            ++matched;
        else
            matched = (byte == prefix[0]);
    }
}

static uint32_t crc_update(uint32_t crc, const uint8_t *data, size_t length)
{
    for (size_t i = 0; i < length; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1U) ? 0xEDB88320U : 0U);
    }
    return crc;
}

static void reply(uint8_t op, uint8_t seq, const void *payload, uint16_t length)
{
    const uint8_t header[] = {op, seq, (uint8_t)length, (uint8_t)(length >> 8)};
    const uint8_t *bytes = payload;
    const char magic[] = "GTR1";
    uint32_t crc = crc_update(UINT32_MAX, header, sizeof(header));
    crc = ~crc_update(crc, bytes, length);
    for (size_t i = 0; i < sizeof(magic) - 1; ++i)
        serial_send(magic[i]);
    for (size_t i = 0; i < sizeof(header); ++i)
        serial_send(header[i]);
    for (size_t i = 0; i < length; ++i)
        serial_send(bytes[i]);
    for (unsigned shift = 0; shift < 32; shift += 8)
        serial_send((uint8_t)(crc >> shift));
}

static void reply_error(uint8_t seq, uint8_t reason)
{
    reply(ERROR, seq, &reason, 1);
}

static void handle_packet(void)
{
    uint8_t header[4];
    if (!receive_bytes(header, sizeof(header)))
        return;
    uint8_t op = header[0], seq = header[1];
    unsigned length = header[2] | ((unsigned)header[3] << 8);
    if (length > sizeof(input)) {
        reply_error(seq, BAD_REQUEST);
        return;
    }

    uint8_t *payload = (uint8_t *)input;
    uint8_t trailer[4];
    if (!receive_bytes(payload, length) || !receive_bytes(trailer, sizeof(trailer)))
        return;
    uint32_t crc = ~crc_update(crc_update(UINT32_MAX, header, sizeof(header)), payload, length);
    for (unsigned i = 0; i < sizeof(trailer); ++i) {
        if (trailer[i] != (uint8_t)(crc >> (8 * i))) {
            reply_error(seq, BAD_CRC);
            return;
        }
    }

    if (op == CAPTURE && length == 0) {
        if (ics52000_capture(recording, AUDIO_SAMPLE_RATE))
            reply(CAPTURE, seq, recording, sizeof recording);
        else
            reply_error(seq, CAPTURE_FAILED);
    } else if (op == RESET && length == 0) {
        audio_reset();
        synchronized = true;
        have_output = false;
        next_sequence = (uint8_t)(seq + 1);
        reply(RESET, seq, NULL, 0);
    } else if (op != BLOCK || length != PCM_BYTES) {
        reply_error(seq, BAD_REQUEST);
    } else if (synchronized && seq == next_sequence) {
        audio_process(input, output);
        ++next_sequence;
        last_block_crc = crc;
        have_output = true;
        reply(BLOCK, seq, output, PCM_BYTES);
    } else if (have_output && seq == (uint8_t)(next_sequence - 1) && crc == last_block_crc) {
        reply(BLOCK, seq, output, PCM_BYTES);
    } else {
        reply_error(seq, BAD_SEQUENCE);
    }
}

int main(void)
{
    serial_init();
    for (;;) {
        wait_for_header();
        handle_packet();
    }
}
