#!/usr/bin/env python3
"""Запись одной секунды с ICS-52000 на STM32 через USB–UART 3,3 В и обработка GTCRN."""
import argparse
import math
from pathlib import Path
import secrets
import sys

import numpy as np
import serial

from board_wav import CAPTURE, process, request
from wav_io import RATE, require_distinct_files, write_wav


def capture(port_name):
    with serial.Serial(port_name, 115200, timeout=15, write_timeout=5) as port:
        port.reset_input_buffer()
        print("Скажите несколько слов. Запись длится одну секунду.", flush=True)
        data = request(port, CAPTURE, secrets.randbelow(256), expected_length=RATE * 2)
    return np.frombuffer(data, dtype="<i2")


def report_levels(pcm):
    samples = pcm.astype(np.float64)
    peak = int(np.max(np.abs(samples)))
    rms = np.sqrt(np.mean(samples**2))
    rms_dbfs = 20 * math.log10(rms / 32768) if rms else -math.inf
    print(f"Пик {peak} PCM16, RMS {rms:.1f} PCM16 ({rms_dbfs:.1f} dBFS)")
    if np.all(pcm == pcm[0]):
        print("Уровень постоянный. Проверьте питание и подключение SD, SCK и WS микрофона.")
    elif rms_dbfs < -65:
        print("Слабый сигнал. Попробуйте говорить ближе к микрофону и повторите запись.")
    elif np.any((pcm == -32768) | (pcm == 32767)):
        print("Достигнут предел PCM16. Попробуйте отодвинуть микрофон от источника.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, help="порт USB–UART из списка python -m serial.tools.list_ports -v")
    parser.add_argument("raw", type=Path, help="выходной WAV с исходной записью")
    parser.add_argument("--enhanced", type=Path, help="дополнительно обработать запись на плате и сохранить WAV")
    args = parser.parse_args()
    try:
        if args.enhanced is not None:
            require_distinct_files(args.raw, args.enhanced)
        pcm = capture(args.port)
        write_wav(args.raw, pcm)
        print(f"Записано {len(pcm)} отсчётов в {args.raw}")
        report_levels(pcm)
        if args.enhanced is not None:
            print("Плата обрабатывает сохранённую запись...", flush=True)
            write_wav(args.enhanced, process(args.port, pcm))
            print(f"GTCRN: {args.enhanced}")
    except (OSError, ValueError) as error:
        sys.exit(f"Ошибка: {error}")


if __name__ == "__main__":
    main()
