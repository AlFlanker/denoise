#include <stdint.h>

#define REG32(address) (*(volatile uint32_t *)(address))
extern uint32_t _stack_top, _sidata, _sdata, _edata, _sbss, _ebss;
extern int main(void);

void Reset_Handler(void);
static void Default_Handler(void)
{
    for (;;) {
        __asm volatile ("wfi");
    }
}

/* Core exceptions plus all 150 external interrupt slots of STM32H743. */
__attribute__((used, section(".isr_vector")))
const uintptr_t vectors[166] = {
    [0] = (uintptr_t)&_stack_top,
    [1] = (uintptr_t)Reset_Handler,
    [2 ... 165] = (uintptr_t)Default_Handler
};

void Reset_Handler(void)
{
    REG32(0xE000ED08) = 0x08000000;        /* SCB VTOR */
    REG32(0xE000ED88) |= 0xFU << 20;       /* CP10, CP11: FPU */
    __asm volatile ("dsb\nisb" ::: "memory");

    /* Both supported H743 boards use the internal LDO; wait for supply validation
       before writing application state in AXI SRAM. */
    REG32(0x5802480C) = (REG32(0x5802480C) & ~7U) | (1U << 1); /* LDO */
    while (!(REG32(0x58024804) & (1U << 13))) {} /* ACTVOSRDY */

    /* ST's STM32H743 rev. Y workaround for AXI SRAM read corruption. */
    if ((REG32(0x5C001000) >> 16) < 0x2000U)
        REG32(0x51008108) = 1;

    const uint32_t *src = &_sidata;
    for (volatile uint32_t *p = &_sdata; p < &_edata; ++p)
        *p = *src++;
    for (volatile uint32_t *p = &_sbss; p < &_ebss; ++p)
        *p = 0;

    main();
    Default_Handler();
}
