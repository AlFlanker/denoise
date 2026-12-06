"""Exercise the live ELF's USART3 DMA driver with modeled peripheral flags."""
import argparse
from pathlib import Path
import struct

from unicorn import UC_HOOK_MEM_WRITE
from unicorn.arm_const import UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0, UC_ARM_REG_R1

from arm_boot import boot


DMA = 0x40020000
LISR, LIFCR = DMA, DMA + 8
S0CR, S1CR, S1NDTR, S1PAR, S1M0AR = (DMA + n for n in (0x10, 0x28, 0x2C, 0x30, 0x34))
UART = 0x40004800
ISR, ICR, RDR, TDR = (UART + n for n in (0x1C, 0x20, 0x24, 0x28))
ACK, TC, DMA_TC = (3 << 21), (1 << 6), (1 << 11)
CYCCNT = 0xE0001004


def exercise(elf):
    cpu, symbols = boot(elf)
    cpu.mem_map(DMA, 0x1000)
    cpu.mem_map(0xE0001000, 0x1000)

    def get(addr):
        return int.from_bytes(cpu.mem_read(addr, 4), "little")

    def put(addr, value):
        cpu.mem_write(addr, struct.pack("<I", value))

    def clear_flags(_cpu, _access, addr, _size, value, _data):
        status = LISR if addr == LIFCR else ISR
        put(status, get(status) & ~value)

    for reg in (LIFCR, ICR):
        cpu.hook_add(UC_HOOK_MEM_WRITE, clear_flags, begin=reg, end=reg)

    # Return to the known breakpoint at main instead of executing its clock
    # and microphone setup. The UART API uses at most two word arguments.
    stop = symbols["main"] & ~1

    def call(name, *args):
        for reg, value in zip((UC_ARM_REG_R0, UC_ARM_REG_R1), args):
            cpu.reg_write(reg, value)
        cpu.reg_write(UC_ARM_REG_LR, stop | 1)
        cpu.emu_start(symbols["stream_uart_" + name] | 1, stop, timeout=1_000_000)
        assert cpu.reg_read(UC_ARM_REG_PC) == stop, f"UART {name} stalled"
        return cpu.reg_read(UC_ARM_REG_R0)

    # Stream 0 is simultaneously recording; its mode and pending flags belong to SAI.
    put(S0CR, 0x123401)
    put(LISR, 0x3D)
    put(ISR, 0)
    call("init")
    assert call("fault"), "missing USART ACK must fail boundedly"
    put(ISR, ACK | TC)
    call("init")
    assert call("idle") and not call("fault")
    assert get(UART + 0x0C) == 100 and get(DMA + 0x804) == 46 and get(S1PAR) == TDR
    buf = get(S1M0AR)
    payload = bytes(i % 251 for i in range(536))
    assert 0x30000000 <= symbols["_stream_dma_start"] <= buf
    assert buf % 32 == 0 and buf + len(payload) <= symbols["_stream_dma_end"] <= 0x30020000

    caller = 0x20000100  # DTCM, inaccessible to DMA1
    assert not call("send", caller, len(payload) + 1)

    def launch():
        cpu.mem_write(caller, payload)
        assert call("send", caller, len(payload))
        assert get(S1CR) == 0x441 and get(S1NDTR) == len(payload) and get(UART + 8) & (1 << 7)
        cpu.mem_write(caller, bytes(len(payload)))
        assert cpu.mem_read(buf, len(payload)) == payload
        assert not call("idle") and not call("send", caller, 16)

    launch()
    put(LISR, get(LISR) | DMA_TC)
    put(S1CR, get(S1CR) & ~1)
    assert not call("idle"), "DMA completion precedes the final UART stop bit"
    put(ISR, ACK | TC)
    assert call("idle")

    for flag in (1 << 6, 1 << 8, 1 << 9):  # stream 1 FE, DME, TE
        launch()
        put(LISR, get(LISR) | flag)
        assert call("fault") and not call("send", caller, 16)
        put(ISR, ACK | TC)
        call("init")
        assert not call("fault") and call("idle")

    put(CYCCNT, 0xFFFF0000)
    launch()
    put(CYCCNT, (0xFFFF0000 + 8_000_000) & 0xFFFFFFFF)
    assert call("fault"), "20 ms DMA stall across cycle-counter wrap"
    call("init")
    put(ISR, ACK | TC | (1 << 5))
    put(RDR, ord("Q"))
    assert not call("fault") and call("rx") == ord("Q")
    put(ISR, get(ISR) | 8)  # overrun
    assert call("rx") == 0xFFFFFFFF and not get(ISR) & 8
    assert get(S0CR) == 0x123401 and get(LISR) == 0x3D
    print("OK: SRAM1 DMA TX, stop-bit completion, errors, timeout/recovery, RX and SAI stream isolation")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", nargs="?", type=Path, default=Path("build/gtcrn-stream-h743.elf"))
    exercise(parser.parse_args().elf)
