"""Exercise the live ELF's SAI startup, DMA RX interrupt and PCM queue."""
import argparse
from collections import deque
from pathlib import Path
import struct

from unicorn import UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE
from unicorn.arm_const import UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0

from arm_boot import FLASH, boot


RCC_CR = 0x58024400
GPIOE_MODER = 0x58021000
SAI_CR1, SAI_SR, SAI_DR = 0x40015804, 0x40015818, 0x40015820
DMA_STATUS, DMA_CLEAR = 0x40020000, 0x40020008
DMA_CR, DMA_NDTR, DMA_PAR, DMA_M0AR = 0x40020010, 0x40020014, 0x40020018, 0x4002001C
DWT_CYCCNT = 0xE0001004
HOP = 256
# Reserve a foreground destination in unused DTCM below the stack.
DESTINATION = 0x20001000


def exercise(elf):
    cpu, symbols = boot(elf)
    cpu.mem_map(0x40020000, 0x1000)
    cpu.mem_map(0xE0001000, 0x1000)
    main = symbols["main"] & ~1
    irq = int.from_bytes(cpu.mem_read(FLASH + (16 + 11) * 4, 4), "little")
    assert irq == symbols["DMA1_Stream0_IRQHandler"] and irq != symbols["Default_Handler"]

    def get(address):
        return int.from_bytes(cpu.mem_read(address, 4), "little")

    def put(address, value):
        cpu.mem_write(address, struct.pack("<I", value & 0xFFFFFFFF))

    def call(entry, arg=0):
        address = symbols[entry] if isinstance(entry, str) else entry
        cpu.reg_write(UC_ARM_REG_LR, main | 1)
        cpu.reg_write(UC_ARM_REG_R0, arg)
        cpu.emu_start(address | 1, main, timeout=3_000_000)
        assert cpu.reg_read(UC_ARM_REG_PC) == main, f"{entry} stalled"
        return cpu.reg_read(UC_ARM_REG_R0)

    def pll_ready(_cpu, _access, address, _size, _value, _data):
        value = get(address)
        put(address, (value & ~(1 << 27)) | ((value & (1 << 26)) << 1))

    def clear(_cpu, _access, _address, _size, value, _data):
        put(DMA_STATUS, get(DMA_STATUS) & ~value)

    warmup = [0, 0]

    def read_warmup(_cpu, _access, _address, _size, _value, _data):
        assert not (get(SAI_CR1) & (1 << 17)), "CPU drained SAI after enabling RX DMA"
        ws_connected = ((get(GPIOE_MODER) >> 8) & 3) == 2
        warmup[int(ws_connected)] += 1

    cpu.hook_add(UC_HOOK_MEM_READ, pll_ready, begin=RCC_CR, end=RCC_CR)
    cpu.hook_add(UC_HOOK_MEM_WRITE, clear, begin=DMA_CLEAR, end=DMA_CLEAR)
    cpu.hook_add(UC_HOOK_MEM_READ, read_warmup, begin=SAI_DR, end=SAI_DR)

    def start():
        warmup[:] = [0, 0]
        put(SAI_SR, 1 << 16)  # FIFO contains one active slot
        put(DWT_CYCCNT, 0xFFFF0000)  # the first completed hop wraps CYCCNT
        assert call("ics52000_stream_start") == 1
        assert warmup == [192, 4096], warmup
        assert get(0x40020800) == 87 and get(DMA_PAR) == SAI_DR
        assert get(DMA_NDTR) == 2 * HOP and get(SAI_CR1) & (1 << 17)
        config = get(DMA_CR)
        assert config & 0x1F == 0x1F and config & (1 << 8) and config & (1 << 10)
        assert (config >> 11) & 15 == 10 and (config >> 6) & 3 == 0
        assert 0x30000000 <= get(DMA_M0AR) <= 0x30020000 - 8 * HOP
        assert call("ics52000_stream_read", DESTINATION) == 0

    def complete(index, flags=None):
        half = index % 2
        expected = [((index * 127 + j * 541 + 31) & 65535) - 32768 for j in range(HOP)]
        # The low byte may float; top 16 determine audio polarity and level.
        words = b"".join(struct.pack("<Hh", 0xBEEF, sample) for sample in expected)
        cpu.mem_write(get(DMA_M0AR) + 4 * HOP * half, words)
        put(DWT_CYCCNT, get(DWT_CYCCNT) + 6_400_000)
        put(DMA_STATUS, flags if flags is not None else (0x10 << half))
        call(irq)
        return struct.pack("<256h", *expected)

    def stop():
        call("ics52000_stream_stop")
        assert not (get(DMA_CR) & 1 or get(RCC_CR) & (1 << 26))
        assert ((get(GPIOE_MODER) >> 8) & 15) == 5  # PE4/5 return to GPIO output
        assert call("ics52000_stream_read", DESTINATION) == 0xFFFFFFFF

    start()
    pending = deque()
    for i in range(32):
        pending.append(complete(i))
        if len(pending) == 8:  # delayed foreground consumes eight ordered hops
            while pending:
                assert call("ics52000_stream_read", DESTINATION) == 1
                assert cpu.mem_read(DESTINATION, 2 * HOP) == pending.popleft()
            assert call("ics52000_stream_read", DESTINATION) == 0
    stop()

    start()
    for i in range(9):
        complete(i)
    assert call("ics52000_stream_read", DESTINATION) == 0xFFFFFFFF
    stop()

    for flags in (0x30, 0x20, 8, 4, 1):  # missed boundary, wrong half, TE/DME/FE
        start()
        complete(0, flags)
        assert call("ics52000_stream_read", DESTINATION) == 0xFFFFFFFF, flags
        stop()

    start()
    # DMA reaches the next boundary while the ISR is copying the old half.
    middle = get(DMA_M0AR) + 4 * (HOP // 2)
    def advance_dma(*_args):
        put(DMA_STATUS, 0x20)
    hook = cpu.hook_add(UC_HOOK_MEM_READ, advance_dma, begin=middle, end=middle)
    complete(0)
    cpu.hook_del(hook)
    assert call("ics52000_stream_read", DESTINATION) == 0xFFFFFFFF, "torn block accepted"
    stop()

    for address, value in ((DWT_CYCCNT, 30_000_000), (SAI_SR, 1)):
        start()
        put(address, value)
        assert call("ics52000_stream_read", DESTINATION) == 0xFFFFFFFF, address
        stop()
    print("OK: live ARM SAI warmup, 32 ordered DMA hops, queue/wrap errors, mid-copy boundary, stall and SAI overrun")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path, nargs="?", default=Path("build/gtcrn-stream-h743.elf"))
    exercise(parser.parse_args().elf)
