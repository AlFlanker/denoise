#!/usr/bin/env python3
"""Обработка WAV (моно, 16 кГц, PCM16) на STM32 через USB–UART 3,3 В."""
import argparse
from pathlib import Path
import secrets
import struct
import zlib

import numpy as np
import serial

from wav_io import HOP, aligned_blocks, read_wav, require_distinct_files, write_wav

HEADER = struct.Struct("<BBH")
CRC = struct.Struct("<I")
RESET = 1
BLOCK = 2
CAPTURE = 3
ERRORS = {
    1: "bad request CRC",
    2: "invalid command or length",
    3: "reset/sequence mismatch",
    4: "microphone clock or capture failure",
}


def read_exact(port, size):
    data = port.read(size)
    if len(data) != size:
        raise TimeoutError(f"Serial response timed out ({len(data)}/{size} bytes)")
    return data


def request(port, op, seq, payload=b"", *, expected_length=None):
    if expected_length is None:
        expected_length = len(payload)
    body = HEADER.pack(op, seq, len(payload)) + payload
    packet = b"GTC1" + body + CRC.pack(zlib.crc32(body))
    if port.write(packet) != len(packet):
        raise IOError("Incomplete serial write")
    if read_exact(port, 4) != b"GTR1":
        raise IOError("Invalid response magic")
    header = read_exact(port, HEADER.size)
    resp_op, resp_seq, length = HEADER.unpack(header)
    if not ((resp_op == op and length == expected_length) or (resp_op == 0x7F and length == 1)):
        raise IOError(f"Unexpected response op={resp_op}, length={length}")
    data = read_exact(port, length)
    (checksum,) = CRC.unpack(read_exact(port, CRC.size))
    if checksum != zlib.crc32(header + data):
        raise IOError("Bad response CRC")
    if resp_seq != seq:
        raise IOError(f"Expected sequence {seq}, got {resp_seq}")
    if resp_op == 0x7F:
        raise IOError(f"Board rejected request: {ERRORS.get(data[0], data[0])}")
    return data


def process(port_name, pcm):
    with serial.Serial(port_name, 115200, timeout=15, write_timeout=5) as port:
        port.reset_input_buffer()
        seq = secrets.randbelow(256)
        request(port, RESET, seq)
        result = []
        for i, block in enumerate(aligned_blocks(pcm)):
            seq = (seq + 1) & 0xFF
            reply = request(port, BLOCK, seq, block.astype("<i2", copy=False).tobytes())
            if i:
                result.append(np.frombuffer(reply, dtype="<i2", count=HOP))
        return np.concatenate(result)[:len(pcm)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, help="порт USB–UART из списка python -m serial.tools.list_ports -v")
    parser.add_argument("input", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    require_distinct_files(args.input, args.output)
    pcm = read_wav(args.input)
    out = process(args.port, pcm)
    write_wav(args.output, out)
    print(f"OK: {len(out)} samples -> {args.output}")


if __name__ == "__main__":
    main()
