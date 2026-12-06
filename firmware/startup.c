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

/* The packet image uses the default handler. The stream image supplies the
 * DMA1 stream 0 interrupt for the microphone ring. */
void DMA1_Stream0_IRQHandler(void) __attribute__((weak, alias("Default_Handler")));

/* Core exceptions plus all 150 external interrupt slots of STM32H743. */
__attribute__((used, section(".isr_vector")))
const uintptr_t vectors[166] = {
    [0] = (uintptr_t)&_stack_top,
    [1] = (uintptr_t)Reset_Handler,
    [2 ... 26] = (uintptr_t)Default_Handler,
    [27] = (uintptr_t)DMA1_Stream0_IRQHandler,
    [28 ... 165] = (uintptr_t)Default_Handler
};

/* RM0433 §6.4.1: immediately after power-on, writes to RAM (including
 * the stack) are forbidden until ACTVOSRDY. Naked basic asm prevents an
 * implicit compiler-generated push before the supply handshake. */
__attribute__((naked)) void Reset_Handler(void)
{
    __asm volatile (
        "ldr r0, =0x58024800\n" /* PWR */
        "ldr r1, [r0, #12]\n"
        "bic r1, r1, #7\n"
        "orr r1, r1, #2\n"      /* internal LDO on both boards */
        "str r1, [r0, #12]\n"
        "1: ldr r1, [r0, #4]\n"
        "tst r1, #0x2000\n"     /* PWR_CSR1.ACTVOSRDY */
        "beq 1b\n"
        "b reset_after_supply\n"
    );
}

__attribute__((used)) static void reset_after_supply(void)
{
    REG32(0xE000ED08) = 0x08000000;        /* SCB VTOR */
    REG32(0xE000ED88) |= 0xFU << 20;       /* CP10, CP11: FPU */
    __asm volatile ("dsb\nisb" ::: "memory");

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
