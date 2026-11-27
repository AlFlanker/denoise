#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "audio.h"

static int write_pcm(FILE *file, const int16_t *samples, size_t count)
{
    uint8_t bytes[AUDIO_HOP * 2];
    for (size_t i = 0; i < count; i++) {
        uint16_t bits = (uint16_t)samples[i];
        bytes[2 * i] = (uint8_t)bits;
        bytes[2 * i + 1] = (uint8_t)(bits >> 8);
    }
    return fwrite(bytes, 2, count, file) == count;
}

static int enhance(FILE *in, FILE *out)
{
    uint8_t bytes[AUDIO_HOP * 2];
    int16_t block[AUDIO_HOP], result[AUDIO_HOP];
    size_t pending = 0;
    audio_reset();
    for (;;) {
        size_t n = fread(bytes, 1, sizeof(bytes), in);
        if (ferror(in) || (n % 2)) {
            fprintf(stderr, "Invalid or unreadable PCM16 input\n");
            return 0;
        }
        if (n == 0)
            break;
        memset(block, 0, sizeof(block));
        for (size_t i = 0; i < n / 2; i++) {
            int value = bytes[2 * i] | (bytes[2 * i + 1] << 8);
            block[i] = (int16_t)(value < 32768 ? value : value - 65536);
        }
        audio_process(block, result);
        if (!write_pcm(out, result, pending))
            return 0;
        pending = n / 2;
    }
    if (pending) {
        memset(block, 0, sizeof(block));
        audio_process(block, result);
        return write_pcm(out, result, pending);
    }
    return 1;
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "Usage: %s input.s16le output.s16le (mono, 16000 Hz)\n", argv[0]);
        return 2;
    }
    FILE *in = fopen(argv[1], "rb");
    if (!in) {
        perror(argv[1]);
        return 1;
    }
    // Publish only a complete recording, even when an input read fails.
    char *tmp = malloc(strlen(argv[2]) + sizeof(".XXXXXX"));
    if (!tmp) {
        fclose(in);
        return 1;
    }
    sprintf(tmp, "%s.XXXXXX", argv[2]);
    int fd = mkstemp(tmp);
    FILE *out = fd < 0 ? NULL : fdopen(fd, "wb");
    int ok = 0;
    if (!out) {
        perror(argv[2]);
        if (fd >= 0)
            close(fd);
    } else {
        ok = enhance(in, out);
        if (fclose(out) || (ok && rename(tmp, argv[2]))) {
            perror(argv[2]);
            ok = 0;
        }
    }
    if (!ok && fd >= 0)
        unlink(tmp);
    free(tmp);
    fclose(in);
    return ok ? 0 : 1;
}
