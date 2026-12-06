"""Check the live ELF's session loop and DSP with deterministic microphone/UART drivers."""
import argparse
from pathlib import Path
import struct
import subprocess
import tempfile
import zlib

from unicorn import UC_HOOK_CODE
from unicorn.arm_const import UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0, UC_ARM_REG_R1

from arm_boot import FLASH, boot


HOP = 256
CORE_HZ = 400_000_000
HOP_CYCLES = CORE_HZ * HOP // 16_000
HEADER = struct.Struct("<BBHII")


def exercise(elf, native):
    cpu, symbols = boot(elf)
    # Run the actual foreground loop and audio/GTCRN from flash. Replace only
    # the explicitly named hardware entry points. Pseudo-time is in cycles.
    cases = iter(("start-failure", "immediate-stop", "normal", "overrun", "deadline", "tx-failure", "normal"))
    case = None
    frames = []
    samples = []
    sessions = []
    tick = 0xFFFF0000
    wrapped_during_hop = False
    empty_fifo_poll = True
    active = False
    stopped = False
    ready_to_stop = False
    tx_fault = False

    def read_command():
        nonlocal case, active, stopped, ready_to_stop, empty_fifo_poll
        if case is None:
            case = next(cases, None)
            if case is None:
                cpu.emu_stop()
                return -1
            active = stopped = False
            ready_to_stop = case == "immediate-stop"
            empty_fifo_poll = True
            frames.clear()
            samples.clear()
            return ord("S")
        if active and ready_to_stop:
            return ord("Q")
        return -1

    def mic_start():
        nonlocal active
        active = case != "start-failure"
        return active

    def mic_read(addr):
        nonlocal empty_fifo_poll
        assert active and not ready_to_stop, "consumed input while stop command pending"
        if empty_fifo_poll:  # no input at the first poll after DMA startup
            empty_fifo_poll = False
            return 0
        if case == "overrun" and len(samples) == HOP:
            return -1
        first = len(samples)
        assert first < 4 * HOP, f"{case}: unexpected extra input hop"
        block = [((i * 18541 + i * i * 19 + 1234) & 65535) - 32768 for i in range(first, first + HOP)]
        samples.extend(block)
        cpu.mem_write(addr, struct.pack("<256h", *block))
        return 1

    def mic_stop():
        nonlocal active, stopped
        stopped = True
        active = False
        return 0

    def uart_init():
        nonlocal tx_fault
        tx_fault = False
        return 0

    def send(addr, size):
        nonlocal case, tx_fault
        raw = bytes(cpu.mem_read(addr, size))
        assert raw[:4] == b"GTM1" and len(raw) >= 20
        version, kind, length, seq, cycles = HEADER.unpack_from(raw, 4)
        assert version == 1 and size == 20 + length
        assert struct.unpack_from("<I", raw, size - 4)[0] == zlib.crc32(raw[4:-4])
        assert not tx_fault, "terminal frame attempted without UART error recovery"
        if case == "tx-failure" and kind == 2:
            tx_fault = True
            return 0
        frames.append((kind, seq, cycles, raw[16:-4]))
        if kind in (3, 4):
            assert stopped or case == "start-failure", f"{case}: terminal packet while mic running"
            sessions.append((case, samples.copy(), frames.copy()))
            case = None
        return 1

    def clock():
        nonlocal tick
        tick += 1000
        return tick

    def work(_cpu, _addr, _size, _data):
        nonlocal tick, ready_to_stop, wrapped_during_hop
        previous = tick
        tick += HOP_CYCLES if case == "deadline" else 150000
        wrapped_during_hop |= previous >> 32 != tick >> 32
        if case == "normal" and len(samples) == 4 * HOP:
            ready_to_stop = True   # Q arrives while the fourth hop is processed

    def substitute(name, function, args=()):
        def invoke(_cpu, _addr, _size, _data):
            value = function(*(cpu.reg_read(reg) for reg in args))
            cpu.reg_write(UC_ARM_REG_R0, value & 0xFFFFFFFF)
            cpu.reg_write(UC_ARM_REG_PC, cpu.reg_read(UC_ARM_REG_LR))
        address = symbols[name] & ~1
        cpu.hook_add(UC_HOOK_CODE, invoke, begin=address, end=address)

    substitute("stream_clock_init", lambda: 1)
    substitute("stream_cycles", clock)
    substitute("stream_uart_init", uart_init)
    substitute("stream_uart_rx", read_command)
    substitute("stream_uart_send", send, (UC_ARM_REG_R0, UC_ARM_REG_R1))
    substitute("stream_uart_idle", lambda: 1)
    substitute("stream_uart_fault", lambda: tx_fault)
    substitute("ics52000_stream_start", mic_start)
    substitute("ics52000_stream_read", mic_read, (UC_ARM_REG_R0,))
    substitute("ics52000_stream_stop", mic_stop)
    address = symbols["audio_process"] & ~1
    cpu.hook_add(UC_HOOK_CODE, work, begin=address, end=address)

    cpu.emu_start(symbols["main"] | 1, FLASH + 0x200000, timeout=25_000_000)
    assert len(sessions) == 7, f"firmware stalled in {case}, completed {len(sessions)} sessions"
    assert wrapped_during_hop, "test must cross DWT_CYCCNT wrap during inference"
    errors = {"start-failure": 1, "overrun": 2, "deadline": 3, "tx-failure": 4}
    for name, pcm, packets in sessions:
        if name != "start-failure":
            assert packets.pop(0) == (1, 0, CORE_HZ, b""), name
        kind, seq, peak, payload = packets.pop()
        if name in errors:
            assert kind == 4 and payload == bytes([errors[name]]) and not packets and seq == 0, name
            if name == "deadline":
                assert peak > HOP_CYCLES, name
            continue
        assert kind == 3 and not payload and seq == len(packets) == len(pcm) // HOP
        if not pcm:
            assert peak == 0
            continue
        output = bytearray()
        for index, (kind, seq, cycles, data) in enumerate(packets):
            assert kind == 2 and len(data) == 2 * HOP and seq == index and 0 < cycles <= peak <= HOP_CYCLES
            output.extend(data)
        with tempfile.TemporaryDirectory() as directory:
            src, dest = Path(directory) / "in.pcm", Path(directory) / "out.pcm"
            src.write_bytes(struct.pack(f"<{len(pcm)}h", *pcm))
            subprocess.run([native, src, dest], check=True)
            reference = dest.read_bytes()
        assert len(output) == len(reference) == len(pcm) * 2
        actual = struct.unpack(f"<{len(pcm)}h", output)
        expected = struct.unpack(f"<{len(pcm)}h", reference)
        assert any(expected), "silent reference cannot validate aligned streaming output"
        error = max(abs(a - b) for a, b in zip(actual, expected))
        assert error <= 3, f"{name}: peak error {error} PCM16 LSB"
    print("OK: live ARM reset, start failure, immediate stop, mic overrun, UART error, deadline and two aligned GTCRN sessions")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("--native", type=Path, default=Path("build/denoise-host"))
    args = parser.parse_args()
    exercise(args.elf, args.native)
