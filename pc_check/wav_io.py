"""PCM format common to the firmware, the native executable and the ONNX demo."""
import wave
from pathlib import Path

import numpy as np

RATE = 16000
HOP = 256


def read_wav(path):
    with wave.open(str(path), "rb") as src:
        if (src.getframerate(), src.getnchannels(), src.getsampwidth(), src.getcomptype()) != (
            RATE, 1, 2, "NONE"
        ):
            raise ValueError("Expected an uncompressed mono WAV, 16000 Hz, signed 16-bit PCM")
        count = src.getnframes()
        pcm = np.frombuffer(src.readframes(count), dtype="<i2")
    if not count or pcm.size != count:
        raise ValueError("Empty or truncated WAV")
    return pcm


def write_wav(path, pcm):
    with wave.open(str(path), "wb") as dst:
        dst.setparams((1, 2, RATE, 0, "NONE", "not compressed"))
        dst.writeframes(np.asarray(pcm, dtype="<i2").tobytes())


def aligned_blocks(pcm):
    """Pad the last hop and send one extra hop to flush the synthesis overlap."""
    for offset in range(0, len(pcm), HOP):
        block = pcm[offset:offset + HOP]
        if len(block) != HOP:
            block = np.pad(block, (0, HOP - len(block)))
        yield block
    yield np.zeros(HOP, dtype="<i2")


def require_distinct_files(source, destination):
    if Path(source).resolve() == Path(destination).resolve():
        raise ValueError("Choose an output file different from the input WAV")
