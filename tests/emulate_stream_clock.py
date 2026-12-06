"""Check the actual stream clock/MPU/cache setup in the ARM image, up to main's UART startup."""
import argparse
from pathlib import Path
import struct

from unicorn import UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE
from unicorn.arm_const import UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0

from arm_boot import FLASH, boot


RCC = 0x58024400
PWR = 0x58024800
FLASH_ACR = 0x52002000
SCB_CCR = 0xE000ED14
DCISW = 0xE000EF60
DWT = 0xE0001000


def check(elf, pll_locks):
    cpu, symbols = boot(elf)
    cpu.mem_map(FLASH_ACR, 0x1000)
    cpu.mem_map(DWT, 0x1000)

    def reg(addr):
        return int.from_bytes(cpu.mem_read(addr, 4), "little")

    def store(addr, value):
        cpu.mem_write(addr, struct.pack("<I", value))

    def read_hook(addr, fn):
        def read(_cpu, _access, address, _size, _value, _user):
            store(address, fn(reg(address)))
        cpu.hook_add(UC_HOOK_MEM_READ, read, begin=addr, end=addr)

    def write_hook(addr, fn):
        def write(_cpu, _access, _address, _size, value, _user):
            fn(value)
        cpu.hook_add(UC_HOOK_MEM_WRITE, write, begin=addr, end=addr)

    dma_start = symbols["_stream_dma_start"]
    dma_end = symbols["_stream_dma_end"]
    assert 0x30000000 <= dma_start < dma_end <= 0x30020000
    cpu.mem_write(dma_start, b"\xA5" * (dma_end - dma_start))
    store(FLASH_ACR, 7)
    store(0xE000ED80, (127 << 13) | (3 << 3) | 1)  # H743 L1D, 128 sets, 4 ways, 32 B
    store(PWR + 0x18, 1 << 14)  # VOS3 at reset
    read_hook(PWR + 4, lambda value: value | (reg(PWR + 0x18) & 0xC000))

    pll_was_started = False
    sysclk_switched = False
    invalidated = set()

    def start_pll(value):
        nonlocal pll_was_started
        if value & (1 << 24):
            assert reg(PWR + 4) & 0xE000 == 0xE000, "VOS1 must be ready"
            sel, div, cfg = reg(RCC + 0x28), reg(RCC + 0x30), reg(RCC + 0x2C)
            assert sel & 3 == 0 and (cfg & 15) == 8, "HSI, integer wide VCO, input 4–8 MHz"
            m, n, p = (sel >> 4) & 63, (div & 511) + 1, ((div >> 9) & 127) + 1
            assert 4_000_000 * m <= 64_000_000 <= 8_000_000 * m
            assert 64_000_000 * n == 400_000_000 * m * p and cfg & (1 << 16)
            pll_was_started = True

    def switch_sysclk(value):
        nonlocal sysclk_switched
        if value & 7 == 3:
            assert reg(RCC) & (1 << 25), "PLL1 must be locked before switch"
            assert reg(FLASH_ACR) & 63 == 0x22, "VOS1/200 MHz flash latency and delay"
            assert reg(RCC + 0x18) & 0xF7F == 0x48, "CPU /1, AHB /2, APB3 /2"
            assert reg(RCC + 0x1C) & 0x770 == 0x440 and reg(RCC + 0x20) & 0x70 == 0x40
            sysclk_switched = True

    def enable_caches(value):
        if value & 0x30000:
            assert reg(RCC + 0xDC) & (1 << 29), "D2 SRAM1 clock"
            assert reg(0xE000ED94) == 5 and reg(0xE000ED9C) == 0x30000000
            assert reg(0xE000EDA0) == 0x130C0021, "SRAM1: 128 KiB, RW, XN, normal non-cacheable"
            assert invalidated == {way << 30 | s << 5 for way in range(4) for s in range(128)}

    write_hook(RCC, start_pll)
    if pll_locks:
        read_hook(RCC, lambda value: value | (1 << 25) if value & (1 << 24) else value)
    write_hook(RCC + 0x10, switch_sysclk)
    read_hook(RCC + 0x10, lambda value: (value & ~0x38) | ((value & 7) << 3))
    write_hook(DCISW, invalidated.add)
    write_hook(SCB_CCR, enable_caches)
    read_hook(DWT + 4, lambda value: value + int(bool(reg(DWT) & 1)))

    # Call production stream_clock_init after the ordinary reset handler has
    # returned control to main's entry point. Neither the clock math nor the
    # cache setup functions are replaced by host stubs.
    end = FLASH + 0x1FF000
    cpu.reg_write(UC_ARM_REG_LR, end | 1)
    cpu.emu_start(symbols["stream_clock_init"] | 1, end, timeout=5_000_000)
    assert cpu.reg_read(UC_ARM_REG_PC) == end and pll_was_started
    assert bool(cpu.reg_read(UC_ARM_REG_R0)) == pll_locks and sysclk_switched == pll_locks
    if pll_locks:
        assert reg(SCB_CCR) & 0x30000 == 0x30000
        assert cpu.mem_read(dma_start, dma_end - dma_start) == bytes(dma_end - dma_start)
        assert reg(0xE000EDFC) & (1 << 24) and reg(DWT + 0xFB0) == 0xC5ACCE55 and reg(DWT) & 1


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", nargs="?", type=Path, default=Path("build/gtcrn-stream-h743.elf"))
    path = parser.parse_args().elf
    check(path, True)
    check(path, False)
    print("OK: cold reset, PLL1 success/timeout, 400/200/100 MHz configuration, DMA MPU, L1 caches and DWT")
