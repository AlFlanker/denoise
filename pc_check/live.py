#!/usr/bin/env python3
"""Запись потока GTCRN с отдельной live-прошивки STM32 в WAV. Ctrl+C завершает запись."""
import argparse
from collections import deque
from contextlib import contextmanager, suppress
import math
import os
from pathlib import Path
import signal
import struct
import sys
import tempfile
import time
import wave
import zlib

import serial

RATE = 16_000
HOP = 256
MAGIC = b"GTM1"
HEADER = struct.Struct("<BBHII")
CRC = struct.Struct("<I")
START, PCM, END, ERROR = 1, 2, 3, 4
LENGTHS = {START: 0, PCM: 2 * HOP, END: 0, ERROR: 1}
ERRORS = {
    1: "не удалось запустить микрофон",
    2: "сбой приёма SAI/DMA или переполнение входного буфера микрофона",
    3: "обработка не уложилась в срок",
    4: "ошибка передачи UART",
}
CPU_HZ = 400_000_000
MAX_SAMPLES = (0xFFFFFFFF - 36) // 2  # RIFF chunk size includes the WAVE header.
PACKET_TIMEOUT = 3.0


def command(port, value):
    if port.write(value) != 1:
        raise OSError("Команда UART передана не полностью")


def drain(port):
    # A previous session may still be starting the microphone or sending audio.
    started = last_data = time.monotonic()
    while time.monotonic() - last_data < 0.4:
        if time.monotonic() - started >= PACKET_TIMEOUT:
            raise TimeoutError("Плата продолжает передавать после Q")
        if port.read(2048):
            last_data = time.monotonic()


def read_exact(port, size, deadline):
    data = bytearray()
    while len(data) < size:
        if time.monotonic() >= deadline:
            raise TimeoutError("Истекло время ожидания пакета live-прошивки")
        data.extend(port.read(size - len(data)))
    return data


def receive(port, deadline):
    if read_exact(port, len(MAGIC), deadline) != MAGIC:
        raise ValueError("Неверная сигнатура GTM1")
    header = read_exact(port, HEADER.size, deadline)
    version, kind, length, seq, cycles = HEADER.unpack(header)
    if version != 1 or LENGTHS.get(kind) != length:
        raise ValueError(f"Недопустимый заголовок: version={version}, kind={kind}, length={length}")
    payload = read_exact(port, length, deadline)
    checksum, = CRC.unpack(read_exact(port, CRC.size, deadline))
    if checksum != zlib.crc32(header + payload):
        raise ValueError("Ошибка CRC в потоке UART")
    if kind == ERROR:
        raise OSError(f"Плата остановила запись на блоке {seq}: {ERRORS.get(payload[0], payload[0])}, "
                      f"пик {cycles} тактов")
    return kind, seq, cycles, bytes(payload)


@contextmanager
def monitor(enabled):
    if not enabled:
        yield None
        return
    try:
        import sounddevice as sd
    except (ImportError, OSError) as error:
        raise RuntimeError("Для --play установите sounddevice и PortAudio") from error

    # Only the monitor may drop blocks. Serial reads and the saved WAV do not
    # wait for the sound card. At most eight hops (128 ms) accumulate here.
    queue = deque(maxlen=8)
    silence = bytes(2 * HOP)

    def play(outdata, frames, _timing, _status):
        if frames != HOP:
            outdata[:] = bytes(2 * frames)
            return
        try:
            outdata[:] = queue.popleft()
        except IndexError:
            outdata[:] = silence

    def enqueue(block):
        queue.append(block.ljust(2 * HOP, b"\x00"))

    try:
        with sd.RawOutputStream(samplerate=RATE, channels=1, dtype="int16",
                                blocksize=HOP, callback=play):
            yield enqueue
            # Let the callback consume the tail after END, even for a one-hop WAV.
            until = time.monotonic() + 0.25
            while queue and time.monotonic() < until:
                time.sleep(0.005)
    except sd.PortAudioError as error:
        raise RuntimeError(f"Выход звука недоступен: {error}") from error


def stream(port, wav, sample_limit, stop_requested, playback):
    command(port, b"Q")
    drain(port)
    if stop_requested():
        raise InterruptedError("Запись отменена до старта")
    command(port, b"S")
    ended = False
    try:
        kind, seq, hz, _ = receive(port, time.monotonic() + PACKET_TIMEOUT)
        if (kind, seq, hz) != (START, 0, CPU_HZ):
            raise ValueError(f"Некорректное подтверждение старта: kind={kind}, seq={seq}, Hz={hz}")
        print("Запись началась. Для завершения нажмите Ctrl+C.", flush=True)
        samples = expected = peak = 0
        stop_deadline = None
        while True:
            if stop_deadline is None and (stop_requested() or samples >= sample_limit):
                command(port, b"Q")
                stop_deadline = time.monotonic() + PACKET_TIMEOUT
            deadline = stop_deadline or time.monotonic() + PACKET_TIMEOUT
            kind, seq, cycles, payload = receive(port, deadline)
            if seq != expected:
                raise ValueError(f"Нарушен порядок блоков: ожидался {expected}, получен {seq}")
            if kind == END:
                ended = True
                if stop_deadline is None:
                    raise ValueError("Плата завершила поток до запроса остановки")
                if not samples:
                    raise InterruptedError("Захват завершён без аудиоданных")
                return samples, max(peak, cycles)
            if kind != PCM:
                raise ValueError("Ожидался пакет PCM или END")
            expected = (expected + 1) & 0xFFFFFFFF
            peak = max(peak, cycles)
            count = min(HOP, sample_limit - samples)
            if count:
                block = payload[:count * 2]
                wav.writeframesraw(block)
                if playback is not None:
                    playback(block)
                samples += count
    finally:
        if not ended:
            with suppress(OSError):
                command(port, b"Q")


def record(port, destination, sample_limit, stop_requested, playback=None):
    # Publish only after END and wave.close() have finalized the RIFF header.
    tmp = tempfile.NamedTemporaryFile(dir=destination.parent, prefix=".gtcrn-", suffix=".wav",
                                      delete=False)
    try:
        with tmp, wave.open(tmp, "wb") as wav:
            wav.setparams((1, 2, RATE, 0, "NONE", "not compressed"))
            stats = stream(port, wav, sample_limit, stop_requested, playback)
        os.replace(tmp.name, destination)
        return stats
    finally:
        Path(tmp.name).unlink(missing_ok=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, help="порт USB–UART 3,3 В с поддержкой 1 Мбод")
    parser.add_argument("output", type=Path, help="выходной WAV, заменяется после подтверждённого END")
    parser.add_argument("--seconds", type=float, help="длительность звука в секундах; по умолчанию до Ctrl+C")
    parser.add_argument("--play", action="store_true", help="прослушивать на ПК (дополнительно нужен sounddevice)")
    args = parser.parse_args()
    sample_limit = MAX_SAMPLES
    if args.seconds is not None:
        if not math.isfinite(args.seconds) or not (0 < args.seconds <= MAX_SAMPLES / RATE):
            parser.error("--seconds выходит за пределы формата WAV")
        sample_limit = round(args.seconds * RATE)
        if not sample_limit:
            parser.error("--seconds даёт менее одного отсчёта")

    interrupted = False

    def stop(_signum, _frame):
        nonlocal interrupted
        if interrupted:
            raise KeyboardInterrupt
        interrupted = True

    previous = signal.signal(signal.SIGINT, stop)
    try:
        with monitor(args.play) as playback:
            with serial.Serial(args.port, 1_000_000, timeout=0.1, write_timeout=1) as port:
                samples, peak = record(port, args.output, sample_limit, lambda: interrupted, playback)
        print(f"Сохранено {samples} отсчётов ({samples / RATE:.3f} с) в {args.output}. "
              f"Пиковое время обработки блока {1000 * peak / CPU_HZ:.3f} мс.")
    except KeyboardInterrupt:
        sys.exit("Принудительная остановка")
    except (OSError, ValueError, RuntimeError, wave.Error) as error:
        sys.exit(f"Ошибка: {error}")
    finally:
        signal.signal(signal.SIGINT, previous)


if __name__ == "__main__":
    main()
