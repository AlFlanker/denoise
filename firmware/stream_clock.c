#include "stream_clock.h"
#include "ics52000.h"

/* STM32H743 RM0433 §§5,6,8; Cortex-M7 PM0253 (SCB, MPU, DWT). */
#define REG32(addr) (*(volatile uint32_t *)(addr))
#define RCC_CR         REG32(0x58024400)
#define RCC_CFGR       REG32(0x58024410)
#define RCC_D1CFGR     REG32(0x58024418)
#define RCC_D2CFGR     REG32(0x5802441C)
#define RCC_D3CFGR     REG32(0x58024420)
#define RCC_PLLCKSELR  REG32(0x58024428)
#define RCC_PLLCFGR    REG32(0x5802442C)
#define RCC_PLL1DIVR   REG32(0x58024430)
#define RCC_AHB2ENR    REG32(0x580244DC)
#define FLASH_ACR      REG32(0x52002000)
#define PWR_CSR1       REG32(0x58024804)
#define PWR_D3CR       REG32(0x58024818)
#define SCB_CCR        REG32(0xE000ED14)
#define SCB_CCSIDR     REG32(0xE000ED80)
#define SCB_CSSELR     REG32(0xE000ED84)
#define SCB_ICIALLU    REG32(0xE000EF50)
#define SCB_DCISW      REG32(0xE000EF60)
#define MPU_CTRL       REG32(0xE000ED94)
#define MPU_RNR        REG32(0xE000ED98)
#define MPU_RBAR       REG32(0xE000ED9C)
#define MPU_RASR       REG32(0xE000EDA0)
#define DEMCR          REG32(0xE000EDFC)
#define DWT_CTRL       REG32(0xE0001000)
#define DWT_CYCCNT     REG32(0xE0001004)
#define DWT_LAR        REG32(0xE0001FB0)
#define DSB()          __asm volatile ("dsb sy" ::: "memory")
#define ISB()          __asm volatile ("isb sy" ::: "memory")

extern uint32_t _stream_dma_start, _stream_dma_end;

static bool wait_bits(volatile uint32_t *reg, uint32_t mask, uint32_t expected)
{
    for (unsigned i = 0; i < 1000000; ++i) {
        if ((*reg & mask) == expected)
            return true;
    }
    return false;
}

static void enable_memory(void)
{
    RCC_AHB2ENR |= 1U << 29;                  /* D2 SRAM1 clock */
    (void)RCC_AHB2ENR;
    DSB();

    /* MPU region 0: XN, full access, normal non-cacheable (TEX/C/B=1/0/0),
       shareable, 128 KiB. Use the default memory map everywhere else. */
    MPU_CTRL = 0;
    MPU_RNR = 0;
    MPU_RBAR = 0x30000000U;
    MPU_RASR = (1U << 28) | (3U << 24) | (1U << 19) | (1U << 18) | (16U << 1) | 1U;
    MPU_CTRL = (1U << 2) | 1U;               /* PRIVDEFENA | ENABLE */
    DSB();
    ISB();
    for (volatile uint32_t *p = &_stream_dma_start; p < &_stream_dma_end; ++p)
        *p = 0;

    /* Cold reset entry only. Invalidate I-cache and every D-cache set and
       way before enabling caches. M7 L1 data cache is four-way, 32 B/line. */
    SCB_CSSELR = 0;                           /* L1 data/unified */
    DSB();
    const uint32_t ccsidr = SCB_CCSIDR;
    const unsigned last_set = (ccsidr >> 13) & 0x7FFFU;
    const unsigned last_way = (ccsidr >> 3) & 0x3FFU;
    for (unsigned set = 0; set <= last_set; ++set)
        for (unsigned way = 0; way <= last_way; ++way)
            SCB_DCISW = (set << 5) | (way << 30);
    SCB_ICIALLU = 0;
    DSB();
    SCB_CCR |= (1U << 17) | (1U << 16);    /* IC | DC */
    DSB();
    ISB();
}

bool stream_clock_init(void)
{
    /* HSI64, default HSI divider and PLL1 off, after hardware reset. */
    if ((RCC_CR & ((3U << 3) | (3U << 24))) || (RCC_CFGR & 0x3FU))
        return false;

    const uint32_t vos1 = 3U << 14;
    PWR_D3CR = (PWR_D3CR & ~vos1) | vos1;
    if (!wait_bits(&PWR_CSR1, vos1 | (1U << 13), vos1 | (1U << 13)))
        return false;

    /* RM0433 rev 8 table 17: VOS1, 185 < AXI clock <= 210 MHz. */
    const uint32_t flash_timing = (2U << 4) | 2U;
    FLASH_ACR = (FLASH_ACR & ~0x3FU) | flash_timing;
    if (!wait_bits(&FLASH_ACR, 0x3FU, flash_timing))
        return false;

    /* HSI64 / 10 * 125 / 2: 6.4 MHz reference, 800 MHz wide VCO,
       PLL1P=400 MHz. PLL2 can subsequently use the same HSI source. */
    RCC_PLLCKSELR = (RCC_PLLCKSELR & ~((63U << 4) | 3U)) | (10U << 4);
    RCC_PLLCFGR = (RCC_PLLCFGR & ~((7U << 16) | 15U)) | (1U << 16) | (2U << 2);
    RCC_PLL1DIVR = (125U - 1U) | (1U << 9) | (1U << 16) | (1U << 24);
    RCC_CR |= 1U << 24;
    if (!wait_bits(&RCC_CR, 1U << 25, 1U << 25))
        return false;

    /* Set bus dividers before switching SYSCLK: CPU /1, HCLK /2,
       all four APB domains /2. This image starts from reset defaults. */
    RCC_D1CFGR = (4U << 4) | 8U;
    RCC_D2CFGR = (4U << 8) | (4U << 4);
    RCC_D3CFGR = 4U << 4;
    RCC_CFGR = (RCC_CFGR & ~7U) | 3U;      /* SYSCLK = PLL1P */
    if (!wait_bits(&RCC_CFGR, 7U << 3, 3U << 3))
        return false;
    DSB();
    ISB();

    enable_memory();
    DEMCR |= 1U << 24;                       /* TRCENA */
    DWT_LAR = 0xC5ACCE55U;                   /* unlock Cortex-M7 DWT */
    DWT_CYCCNT = 0;
    DWT_CTRL |= 1U;                           /* CYCCNTENA */
    return wait_bits(&DWT_CTRL, 1U, 1U) && DWT_CYCCNT != 0;
}

uint32_t stream_cycles(void)
{
    return DWT_CYCCNT;
}

/* Override startup.c's weak vector only in the streaming image. */
void DMA1_Stream0_IRQHandler(void)
{
    ics52000_stream_irq();
}
