"""Start the production STM32H743 Thumb ELF, enforcing the cold-start power sequence."""
import struct

from elftools.elf.elffile import ELFFile
from unicorn import Uc, UC_ARCH_ARM, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE, UC_MODE_THUMB
from unicorn.arm_const import UC_ARM_REG_FPEXC, UC_ARM_REG_PC, UC_ARM_REG_SP, UC_CPU_ARM_MAX

FLASH = 0x08000000


def boot(elf_path):
    cpu = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
    # MAX implements Thumb and double-precision VFP used by Cortex-M7 newlib.
    cpu.ctl_set_cpu_model(UC_CPU_ARM_MAX)
    cpu.reg_write(UC_ARM_REG_FPEXC, 1 << 30)
    for address, length in (
        (FLASH, 0x200000), (0x20000000, 0x20000), (0x24000000, 0x80000),
        (0x30000000, 0x20000),
        (0xE000E000, 0x1000), (0x58020000, 0x5000), (0x5C001000, 0x1000),
        (0x51008000, 0x1000), (0x40004000, 0x1000), (0x40015000, 0x1000),
    ):
        cpu.mem_map(address, length)
    with elf_path.open("rb") as file:
        elf = ELFFile(file)
        symbols = {s.name: s["st_value"] for s in elf.get_section_by_name(".symtab").iter_symbols()}
        main = symbols["main"] & ~1
        initialized = []
        for name in (".data", ".bss"):
            section = elf.get_section_by_name(name)
            if section is not None:
                content = bytes(section["sh_size"]) if name == ".bss" else section.data()
                initialized.append((section["sh_addr"], content))
        for segment in elf.iter_segments():
            if segment["p_type"] == "PT_LOAD" and segment["p_filesz"]:
                cpu.mem_write(segment["p_paddr"], segment.data())

    def get(address):
        return int.from_bytes(cpu.mem_read(address, 4), "little")

    def put(address, value):
        cpu.mem_write(address, struct.pack("<I", value))

    put(0x58024400, 5)  # HSI enabled and ready
    put(0x58024428, 0x02020200)  # PLLCKSELR reset
    put(0x5C001000, 0x2000 << 16)
    cpu.mem_write(0x24000000, b"\xCC" * 0x80000)

    # RM0433, Run*: even exception/stack pushes into DTCM are forbidden
    # until the supply configuration is accepted. Delay readiness for 3 polls.
    power_polls = 0
    power_ready = False

    def supply_status(_cpu, _access, address, _size, _value, _data):
        nonlocal power_polls, power_ready
        if get(0x5802480C) & 7 == 2:  # internal LDO, bypass off
            power_polls += 1
            power_ready = power_polls >= 3
        put(address, 1 << 13 if power_ready else 0)

    def guard_ram(_cpu, _access, address, _size, _value, _data):
        if not power_ready:
            raise AssertionError(f"CPU wrote to RAM at {address:#x} before ACTVOSRDY")

    supply_guard = cpu.hook_add(UC_HOOK_MEM_READ, supply_status, begin=0x58024804, end=0x58024804)
    ram_guard = cpu.hook_add(UC_HOOK_MEM_WRITE, guard_ram, begin=0x20000000, end=0x3FFFFFFF)
    # Stop before the first instruction of main to check startup independently
    # of UART/SAI and of any higher clock selected by that application.
    stack, entry = struct.unpack("<II", cpu.mem_read(FLASH, 8))
    cpu.reg_write(UC_ARM_REG_SP, stack)
    cpu.emu_start(entry, main, timeout=5_000_000)
    assert cpu.reg_read(UC_ARM_REG_PC) == main and power_ready, "reset did not reach main"
    assert all(cpu.mem_read(addr, len(data)) == data for addr, data in initialized), ".data/.bss"
    cpu.hook_del(ram_guard)
    cpu.hook_del(supply_guard)
    return cpu, symbols
