#!/usr/bin/env python3
"""Run the upstream GTCRN graph or compare the native C port with its PCM output."""
import argparse
import hashlib
from pathlib import Path
import subprocess
import tempfile

import numpy as np
import onnxruntime as ort

from wav_io import HOP, RATE, aligned_blocks, read_wav, require_distinct_files, write_wav

MODEL = Path(__file__).with_name("gtcrn_simple.onnx")
MODEL_SHA256 = "b4718df6228e7bdf1a8a435cf98f838636eb2fd331acabf86ba87c5192ebcb87"


def as_pcm(samples):
    return np.clip(np.rint(samples * 32768.0), -32768, 32767).astype("<i2")


def enhance(pcm):
    if hashlib.sha256(MODEL.read_bytes()).hexdigest() != MODEL_SHA256:
        raise ValueError(f"Unexpected checksum for {MODEL}")
    opts = ort.SessionOptions()
    opts.inter_op_num_threads = opts.intra_op_num_threads = 1
    session = ort.InferenceSession(str(MODEL), opts, providers=["CPUExecutionProvider"])
    conv = np.zeros((2, 1, 16, 16, 33), np.float32)
    tra = np.zeros((2, 3, 1, 1, 16), np.float32)
    inter = np.zeros((2, 1, 33, 16), np.float32)
    frame = np.zeros(HOP * 2, np.float32)
    window = np.sin(np.arange(HOP * 2) * np.pi / (HOP * 2)).astype(np.float32)
    overlap = np.zeros(HOP, np.float32)
    result = []
    for i, block in enumerate(aligned_blocks(pcm)):
        frame[:HOP] = frame[HOP:]
        frame[HOP:] = block.astype(np.float32) / 32768.0
        freq = np.fft.rfft(frame * window)
        mix = np.stack([freq.real, freq.imag], axis=-1).astype(np.float32)[None, :, None, :]
        enh, conv, tra, inter = session.run(
            ["enh", "conv_cache_out", "tra_cache_out", "inter_cache_out"],
            {"mix": mix, "conv_cache": conv, "tra_cache": tra, "inter_cache": inter},
        )
        spectrum = enh[0, :, 0, 0] + 1j * enh[0, :, 0, 1]
        time_frame = np.fft.irfft(spectrum, n=HOP * 2) * window
        if not np.isfinite(time_frame).all():
            raise ValueError(f"Non-finite model output at hop {i}")
        if i:
            result.append(as_pcm(time_frame[:HOP] + overlap))
        overlap = time_frame[HOP:]
    return np.concatenate(result)[:len(pcm)]


def demo_signal():
    """Deterministic voiced harmonics, envelope and noise, with a partial final hop."""
    t = np.arange(21357) / RATE
    phase = 2 * np.pi * (156 * t - 3 * np.cos(2 * np.pi * t))
    envelope = np.maximum(0, np.sin(2 * np.pi * 1.5 * t))
    voiced = sum(np.sin(k * phase) / k for k in range(1, 10))
    noise = np.random.Generator(np.random.PCG64(731)).normal(size=t.size)
    return as_pcm(0.22 * envelope * voiced + 0.055 * noise)


def native_compare(binary, pcm, reference):
    with tempfile.TemporaryDirectory() as folder:
        src, dst = (Path(folder) / name for name in ("input.raw", "output.raw"))
        src.write_bytes(pcm.astype("<i2", copy=False).tobytes())
        subprocess.run([str(binary.resolve()), str(src), str(dst)], check=True)
        data = dst.read_bytes()
    if len(data) != pcm.size * 2:
        raise ValueError(f"Native output has {len(data)} bytes, expected {pcm.size * 2}")
    compare_pcm(np.frombuffer(data, dtype="<i2"), reference, "C")


def compare_pcm(actual, reference, label):
    if len(actual) != len(reference):
        raise ValueError(f"{label} has {len(actual)} samples, expected {len(reference)}")
    error = actual.astype(np.float64) - reference
    peak, rms = np.abs(error).max(), np.sqrt(np.mean(error**2))
    print(f"ONNX vs {label}: samples={len(error)}, peak={peak:.0f} LSB, RMS={rms:.4f} LSB")
    if peak > 8 or rms > 1.0:
        raise ValueError(f"{label} exceeds tolerance (8 LSB peak, 1 LSB RMS)")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    demo = commands.add_parser("demo", help="make a reproducible WAV pair and test ONNX")
    demo.add_argument("--out-dir", type=Path, default=Path("build/demo"))
    process = commands.add_parser("denoise", help="enhance a mono 16 kHz PCM16 WAV")
    process.add_argument("input", type=Path)
    process.add_argument("output", type=Path)
    check = commands.add_parser("compare", help="compare the host C program with ONNX")
    check.add_argument("--native", required=True, type=Path)
    check.add_argument("--input", type=Path, help="default: deterministic demo")
    verify = commands.add_parser("verify-wav", help="check a board output WAV against ONNX")
    verify.add_argument("input", type=Path)
    verify.add_argument("actual", type=Path)
    args = parser.parse_args()
    if args.command == "demo":
        pcm = demo_signal()
        out = enhance(pcm)
        # Sample a range of frames so bypass, silence and lost recurrent state fail.
        indices = [83, 531, 1192, 2390, 3511, 11321, 15998, 19663, 21157]
        expected = [-90, 1954, -4584, -532, -2324, 3013, 27, -9, -12]
        if len(out) != len(pcm) or np.max(np.abs(out[indices] - expected)) > 8:
            raise ValueError("Unexpected output on the fixed GTCRN demo")
        args.out_dir.mkdir(parents=True, exist_ok=True)
        write_wav(args.out_dir / "noisy.wav", pcm)
        write_wav(args.out_dir / "enhanced.wav", out)
        print(f"OK: {len(out)} samples at {RATE} Hz -> {args.out_dir}")
    elif args.command == "denoise":
        require_distinct_files(args.input, args.output)
        write_wav(args.output, enhance(read_wav(args.input)))
    elif args.command == "verify-wav":
        compare_pcm(read_wav(args.actual), enhance(read_wav(args.input)), "WAV")
    else:
        pcm = read_wav(args.input) if args.input else demo_signal()
        native_compare(args.native, pcm, enhance(pcm))


if __name__ == "__main__":
    main()
