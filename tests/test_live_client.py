"""Serial protocol and file-publication tests without audio hardware."""
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch
import wave
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "pc_check"))
import live


def frame(kind, seq, cycles=0, payload=b""):
    header = struct.pack("<BBHII", 1, kind, len(payload), seq, cycles)
    return b"GTM1" + header + payload + struct.pack("<I", zlib.crc32(header + payload))


ACK = frame(1, 0, 400_000_000)
AUDIO = struct.pack("<256h", *range(-128, 128))


class Board:
    """Feed bytes in short reads; send the final packet in response to Q."""

    def __init__(self, start_packets, stop_packets=b""):
        self.start_packets = start_packets
        self.stop_packets = stop_packets
        self.buffer = bytearray(b"stale audio from an earlier connection")
        self.commands = []

    def write(self, cmd):
        self.commands.append(cmd)
        if cmd == b"S":
            self.buffer.extend(self.start_packets)
        elif cmd == b"Q" and b"S" in self.commands:
            self.buffer.extend(self.stop_packets)
        return 1

    def read(self, amount):
        count = min(amount, 17)
        data = self.buffer[:count]
        del self.buffer[:count]
        return bytes(data)


class StreamTest(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.dest = Path(scratch.name) / "out.wav"
        self.dest.write_bytes(b"previous recording")
        self.time = 0.0

    def clock(self):
        self.time += 0.001
        return self.time

    def run_session(self, board, limit=257, stopping=lambda: False, playback=None):
        with patch("live.time.monotonic", self.clock):
            return live.record(board, self.dest, limit, stopping, playback)

    def test_exact_duration_and_inflight_packet_after_stop(self):
        samples = frame(2, 0, 1_000_000, AUDIO) + frame(2, 1, 2_000_000, AUDIO)
        tail = frame(2, 2, 1_500_000, AUDIO) + frame(3, 3, 2_000_000)
        board = Board(ACK + samples, tail)
        played = []
        self.assertEqual(self.run_session(board, playback=played.append), (257, 2_000_000))
        self.assertEqual(board.commands, [b"Q", b"S", b"Q"])
        with wave.open(str(self.dest), "rb") as wav:
            self.assertEqual(wav.getparams()[:4], (1, 2, 16000, 257))
            self.assertEqual(wav.readframes(257), AUDIO + AUDIO[:2])
        self.assertEqual(played, [AUDIO, AUDIO[:2]])

    def test_graceful_user_stop(self):
        board = Board(ACK + frame(2, 0, 10, AUDIO), frame(3, 1, 10))
        # Ctrl+C after the first hop has been delivered.
        played = []
        self.assertEqual(self.run_session(board, live.MAX_SAMPLES, lambda: bool(played), played.append),
                         (256, 10))

    def test_errors_preserve_previous_file_and_remove_temporary(self):
        good = frame(2, 0, 20, AUDIO)
        crc_error = good[:-1] + bytes([good[-1] ^ 1])
        cases = {
            "missing ACK": (good, b""),
            "wrong clock": (frame(1, 0, 123), b""),
            "wrong seq": (ACK + frame(2, 1, 20, AUDIO), b""),
            "wrong magic": (ACK + b"BAD!", b""),
            "bad payload length": (ACK + frame(2, 0, 20, b"odd"), b""),
            "bad CRC": (ACK + crc_error, b""),
            "early end": (ACK + frame(3, 0), b""),
            "partial packet": (ACK + good[:24], b""),
            "start failure": (frame(4, 0, 0, b"\x01"), b""),
            "overrun": (ACK + good + frame(4, 1, 20, b"\x02"), b""),
            "missing END": (ACK + good, b""),
            "END sequence gap": (ACK + good, frame(3, 2)),
        }
        for name, (start, stop) in cases.items():
            with self.subTest(name=name):
                board = Board(start, stop)
                with self.assertRaises((OSError, ValueError)):
                    self.run_session(board, limit=256)
                self.assertEqual(self.dest.read_bytes(), b"previous recording")
                self.assertEqual(list(self.dest.parent.iterdir()), [self.dest])
                if name != "early end":
                    self.assertEqual(board.commands[-1], b"Q")


if __name__ == "__main__":
    unittest.main()
