ENTRY(Reset_Handler)

MEMORY
{
    FLASH (rx)  : ORIGIN = 0x08000000, LENGTH = 2048K
    AXIRAM (rw) : ORIGIN = 0x24000000, LENGTH = 512K
    SRAM1 (rw)  : ORIGIN = 0x30000000, LENGTH = 128K
    DTCM (rw)   : ORIGIN = 0x20000000, LENGTH = 128K
}

_stack_top = ORIGIN(DTCM) + LENGTH(DTCM);

SECTIONS
{
    .isr_vector : { KEEP(*(.isr_vector)) } > FLASH
    .text : { *(.text*) *(.rodata*) } > FLASH
    .ARM.extab : { *(.ARM.extab*) } > FLASH
    .ARM.exidx : {
        __exidx_start = .;
        *(.ARM.exidx*)
        __exidx_end = .;
    } > FLASH
    .data : {
        . = ALIGN(4);
        _sdata = .;
        *(.data*)
        . = ALIGN(4);
        _edata = .;
    } > AXIRAM AT > FLASH
    _sidata = LOADADDR(.data);

    /* Stream DMA masters share SRAM1. stream_clock_init enables its clock
       and configures this 128 KiB region as normal non-cacheable memory. */
    .stream_dma (NOLOAD) : {
        . = ALIGN(32);
        _stream_dma_start = .;
        *(.stream_dma .stream_dma.*)
        . = ALIGN(32);
        _stream_dma_end = .;
    } > SRAM1

    .bss (NOLOAD) : {
        . = ALIGN(8);
        _sbss = .;
        *(.bss*) *(COMMON)
        . = ALIGN(8);
        _ebss = .;
    } > AXIRAM
}
