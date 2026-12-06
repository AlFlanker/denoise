"""Exercise the production Thumb ELF with modeled UART, RCC and SAI1 registers."""
import argparse
from collections import deque
from pathlib import Path
import struct
import zlib

from elftools.elf.elffile import ELFFile
from unicorn import Uc, UC_ARCH_ARM, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE, UC_MODE_THUMB
from unicorn.arm_const import UC_ARM_REG_FPEXC, UC_ARM_REG_SP, UC_CPU_ARM_MAX


FLASH = 0x08000000
RCC_CR = 0x58024400
RCC_APB2RSTR, RCC_APB2ENR = 0x58024498, 0x580244F0
SAI1_CLOCK = 1 << 22
GPIOE_MODER = 0x58021000
SAI_CR1, SAI_FRCR, SAI_SLOTR, SAI_SR, SAI_DR = (
    0x40015804, 0x4001580C, 0x40015810, 0x40015818, 0x40015820
)
USART_RDR, USART_TDR = 0x40004824, 0x40004828
PLL2ON, PLL2RDY = 1 << 26, 1 << 27
SAIEN = 1 << 16
CAPTURE, ERROR = 3, 0x7F
SAMPLES = 16000


def packet(magic, op, sequence, data):
    body = struct.pack("<BBH", op, sequence, len(data)) + data
    return magic + body + struct.pack("<I", zlib.crc32(body))


def microphone_word(frame, sequence):
    # Top 24 bits include both signs, extrema and nonzero discarded precision.
    # Change the low byte too (it may float at the end of the physical slot).
    samples = (0, 1, -1, 32767, -32768, 5555, -12345)
    sample = samples[(frame + sequence) % len(samples)]
    return ((sample & 0xFFFF) << 16) | ((137 * frame + 0xA55A) & 0xFFFF)


def run(elf_path):
    cpu = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
    # MAX implements Thumb and double-precision VFP used by Cortex-M7 newlib.
    cpu.ctl_set_cpu_model(UC_CPU_ARM_MAX)
    cpu.reg_write(UC_ARM_REG_FPEXC, 1 << 30)
    for address, length in (
        (FLASH, 0x200000), (0x20000000, 0x20000), (0x24000000, 0x80000),
        (0xE000E000, 0x1000), (0x58020000, 0x5000), (0x5C001000, 0x1000),
        (0x51008000, 0x1000), (0x40004000, 0x1000), (0x40015000, 0x1000),
    ):
        cpu.mem_map(address, length)
    with elf_path.open("rb") as file:
        for segment in ELFFile(file).iter_segments():
            if segment["p_type"] == "PT_LOAD" and segment["p_filesz"]:
                cpu.mem_write(segment["p_paddr"], segment.data())

    def get(address):
        return int.from_bytes(cpu.mem_read(address, 4), "little")

    def put(address, value):
        cpu.mem_write(address, struct.pack("<I", value))

    def on_read(address, callback):
        cpu.hook_add(UC_HOOK_MEM_READ, callback, begin=address, end=address)

    put(RCC_CR, 5)  # HSI enabled and ready
    put(0x58024428, 0x02020200)  # PLLCKSELR reset
    put(0x58024804, 1 << 13)  # ACTVOSRDY
    put(0x5C001000, 0x2000 << 16)
    put(0x4000481C, (1 << 22) | (1 << 21) | (1 << 7) | (1 << 5))
    cpu.mem_write(0x24000000, b"\xCC" * 0x80000)

    rx = deque()
    expected, actual = bytearray(), bytearray()

    def queue(op, seq, data, reply_op, reply_data):
        rx.extend((seq, byte) for byte in packet(b"GTC1", op, seq, data))
        expected.extend(packet(b"GTR1", reply_op, seq, reply_data))

    # Command errors, recovery and independent CAPTURE sessions on a single boot.
    queue(CAPTURE, 10, b"?", ERROR, b"\x02")
    queue(CAPTURE, 8, b"", ERROR, b"\x04")  # PLL never locks
    queue(CAPTURE, 9, b"", ERROR, b"\x04")  # stalled FIFO
    queue(CAPTURE, 11, b"", ERROR, b"\x04")  # injected FIFO overrun
    for seq in (12, 13):
        pcm = b"".join(struct.pack("<H", microphone_word(i, seq) >> 16) for i in range(SAMPLES))
        queue(CAPTURE, seq, b"", CAPTURE, pcm)
    queue(1, 14, b"", 1, b"")  # original RESET interface still responds

    sequence = 0
    # Count separately while PE4 isolates WS and after WS becomes visible.
    before_ws, after_ws = 0, 0

    def receive(_cpu, _access, address, _size, _value, _data):
        nonlocal sequence, before_ws, after_ws
        if not rx:
            cpu.emu_stop()
            return
        next_seq, byte = rx.popleft()
        if next_seq != sequence:
            if sequence in (8, 9, 11, 12, 13):
                assert not (get(SAI_CR1) & SAIEN), "SAI left running after a reply"
                assert not (get(RCC_APB2ENR) & SAI1_CLOCK or get(RCC_CR) & PLL2ON)
                assert (get(GPIOE_MODER) >> 8) & 15 == 5, "WS and SCK must return to GPIO"
            if sequence == 11:
                assert before_ws == 37 and after_ws == 0
            if sequence in (12, 13):
                assert before_ws >= 160 and after_ws == 4096 + SAMPLES, (before_ws, after_ws)
            before_ws = after_ws = 0
        sequence = next_seq
        put(address, byte)

    def read_rcc(_cpu, _access, address, _size, _value, _data):
        control = get(address)
        ready = PLL2RDY if control & PLL2ON and sequence != 8 else 0
        put(address, (control & ~PLL2RDY) | ready)

    def read_status(_cpu, _access, address, _size, _value, _data):
        # FIFO contains a word; trigger overrun partway through one capture.
        if sequence == 9:
            put(address, 0)
            return
        overrun = sequence == 11 and before_ws + after_ws >= 37
        put(address, (1 << 16) | (1 << 3) | int(overrun))

    def read_slot(_cpu, _access, address, _size, _value, _data):
        nonlocal before_ws, after_ws
        assert sequence in (11, 12, 13), "unexpected SAI access"
        if before_ws == 0 and after_ws == 0:
            cr1, frcr, slotr = get(SAI_CR1), get(SAI_FRCR), get(SAI_SLOTR)
            assert cr1 & SAIEN and cr1 & 3 == 1, "master receiver"
            assert (cr1 >> 5) & 7 == 7, "32-bit data"
            assert not cr1 & (1 << 8) and cr1 & (1 << 9), "MSB first, rising-edge sampling"
            assert frcr == 63 | (3 << 17), "64 clocks, 1-clock active-high WS before MSB"
            assert slotr == (1 << 16) | (1 << 8) | (2 << 6), "2 x 32 bits, only slot 0"
            assert (get(GPIOE_MODER + 0x20) >> 16) & 0xFFF == 0x666
            assert (get(GPIOE_MODER) >> 10) & 15 == 10, "PE5 and PE6 in AF mode"
            assert get(0x58024450) & 7 == 1 and get(RCC_CR) & PLL2RDY, "PLL2P selected"
            assert get(0x5802442C) & (1 << 19), "PLL2P output enabled"
            assert get(RCC_APB2ENR) & SAI1_CLOCK and get(0x580244E0) & (1 << 4), "SAI1/GPIOE clocks"
            assert not (cr1 & ((1 << 19) | (1 << 26))), "MCLK ratio 256"
            pll, div = get(0x58024428), get(0x58024438)
            m, n, p = (pll >> 12) & 63, (div & 511) + 1, ((div >> 9) & 127) + 1
            mckdiv = (cr1 >> 20) & 63
            assert m and mckdiv and 64_000_000 * n == 16_000 * m * p * mckdiv * 256
        if (get(GPIOE_MODER) >> 8) & 3 == 2:
            # The first 4096 active frames carry invalid startup data.
            word = 0xBAD00000 if after_ws < 4096 else microphone_word(after_ws - 4096, sequence)
            after_ws += 1
        else:
            assert (get(GPIOE_MODER) >> 8) & 3 == 1, "WS held in GPIO output mode"
            word = 0xDEAD0000
            before_ws += 1
        put(address, word)

    def transmit(_cpu, _access, _address, _size, value, _data):
        actual.append(value & 0xFF)

    def reset_peripheral(_cpu, _access, _address, _size, value, _data):
        if value & SAI1_CLOCK:
            cpu.mem_write(SAI_CR1, bytes(32))

    cpu.hook_add(UC_HOOK_MEM_WRITE, reset_peripheral, begin=RCC_APB2RSTR, end=RCC_APB2RSTR)
    on_read(RCC_CR, read_rcc)
    on_read(USART_RDR, receive)
    on_read(SAI_SR, read_status)
    on_read(SAI_DR, read_slot)
    cpu.hook_add(UC_HOOK_MEM_WRITE, transmit, begin=USART_TDR, end=USART_TDR)

    stack, entry = struct.unpack("<II", cpu.mem_read(FLASH, 8))
    cpu.reg_write(UC_ARM_REG_SP, stack)
    cpu.emu_start(entry, FLASH + 0x200000, timeout=30_000_000)
    assert not rx, f"firmware stalled before completing requests (active seq={sequence})"
    if actual != expected:
        mismatch = next((i for i, (a, b) in enumerate(zip(actual, expected)) if a != b),
                        min(len(actual), len(expected)))
        raise AssertionError(f"UART mismatch at byte {mismatch}; received {len(actual)}, expected {len(expected)}")
    print("OK: rejected malformed CAPTURE, PLL and FIFO timeouts, overrun recovery, returned 2 × 16000 exact PCM samples with CRC, acknowledged RESET")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path, nargs="?", default=Path("build/gtcrn-h743.elf"))
    run(parser.parse_args().elf)
