#include "ics52000.h"

/* STM32H743 RM0433: RCC, GPIOE, SAI1 block A. Reset Handler leaves HSI
 * undivided (64 MHz) and all PLLs off. USART3 uses an independent clock. */
#define REG32(addr) (*(volatile uint32_t *)(addr))
#define RCC_CR          REG32(0x58024400)
#define RCC_PLLCKSELR   REG32(0x58024428)
#define RCC_PLLCFGR     REG32(0x5802442C)
#define RCC_PLL2DIVR    REG32(0x58024438)
#define RCC_D2CCIP1R    REG32(0x58024450)
#define RCC_APB2RSTR    REG32(0x58024498)
#define RCC_AHB4ENR     REG32(0x580244E0)
#define RCC_APB2ENR     REG32(0x580244F0)
#define GPIOE_MODER     REG32(0x58021000)
#define GPIOE_OSPEEDR   REG32(0x58021008)
#define GPIOE_BSRR      REG32(0x58021018)
#define GPIOE_AFRL      REG32(0x58021020)
#define SAI_ACR1        REG32(0x40015804)
#define SAI_AFRCR       REG32(0x4001580C)
#define SAI_ASLOTR      REG32(0x40015810)
#define SAI_ASR         REG32(0x40015818)
#define SAI_ADR         REG32(0x40015820)

enum {
    PLL2_ON = 1U << 26,
    PLL2_READY = 1U << 27,
    SAI1_CLOCK = 1U << 22,
    SAI_ENABLE = 1U << 16,
    GPIO_OUTPUT = 1,
    GPIO_AF = 2,
    FS_PIN = 4,
    SCK_PIN = 5,
    SD_PIN = 6,
    CLOCK_ONLY_FRAMES = 192,    /* 12 ms > DS-000121 minimum 10 ms */
    SETTLING_FRAMES = 4096,     /* 262144 SCK cycles / 64 per frame */
    POLL_LIMIT = 65536
};

static void configure_pins(void)
{
    RCC_AHB4ENR |= 1U << 4;
    (void)RCC_AHB4ENR;
    /* Output latch = 0 for WS and SCK whenever switched to GPIO output. */
    GPIOE_BSRR = (1U << (16 + FS_PIN)) | (1U << (16 + SCK_PIN));
    GPIOE_AFRL = (GPIOE_AFRL & ~(0xFFFU << 16)) | (0x666U << 16);
    GPIOE_OSPEEDR = (GPIOE_OSPEEDR & ~(15U << 8)) | (5U << 8);
    GPIOE_MODER = (GPIOE_MODER & ~(63U << 8)) |
                  (GPIO_OUTPUT << (2 * FS_PIN)) |
                  (GPIO_AF << (2 * SCK_PIN)) | (GPIO_AF << (2 * SD_PIN));
}

static bool start_audio_clock(void)
{
    /* HSI64 / M2=10 = 6.4 MHz, wide VCO N2=64 = 409.6 MHz,
       P2=50 => 8.192 MHz SAI kernel clock. All dividers are integral. */
    RCC_PLLCKSELR = (RCC_PLLCKSELR & ~(63U << 12)) | (10U << 12);
    RCC_PLLCFGR = (RCC_PLLCFGR & ~((15U << 4) | (7U << 19))) |
                  (2U << 6) | (1U << 19); /* VCI 4..8 MHz, DIVP2EN */
    RCC_PLL2DIVR = (64U - 1) | ((50U - 1) << 9) |
                   (1U << 16) | (1U << 24); /* Q2=R2=2, unused */
    RCC_CR |= PLL2_ON;
    for (unsigned i = 0; i < POLL_LIMIT; ++i) {
        if (RCC_CR & PLL2_READY)
            return true;
    }
    return false;
}

static void start_sai(void)
{
    RCC_D2CCIP1R = (RCC_D2CCIP1R & ~7U) | 1U; /* SAI1SEL = PLL2P */
    RCC_APB2ENR |= SAI1_CLOCK;
    (void)RCC_APB2ENR;
    RCC_APB2RSTR |= SAI1_CLOCK;
    RCC_APB2RSTR &= ~SAI1_CLOCK;

    /* Master receive, 32-bit MSB-first, capture on rising edge.
       Internal MCLK = 8.192 MHz / 2 = 256 x 16 kHz. No MCLK pin.
       64-bit frame at 16 kHz gives SCK = 1.024 MHz. */
    SAI_ACR1 = 1U | (7U << 5) | (1U << 9) | (2U << 20);
    /* DS-000121 Fig. 11: WS high on edge A, first MSB captured on
       the next rising edge B. Generate 1-clock active-high FS, offset
       one bit before slot 0, then keep FS low for 63 clocks. */
    SAI_AFRCR = 63U | (1U << 17) | (1U << 18);
    SAI_ASLOTR = (2U << 6) | (1U << 8) | (1U << 16); /* 2 x 32; slot 0 */
    SAI_ACR1 |= SAI_ENABLE;
}

static bool read_frames(int16_t *samples, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        unsigned remaining = POLL_LIMIT;
        uint32_t status;
        do {
            status = SAI_ASR;
            if ((status & 1U) || --remaining == 0) /* RX overrun / stalled */
                return false;
        } while (!(status & (7U << 16))); /* FIFO level != empty */

        uint32_t slot = SAI_ADR;
        if (samples != NULL) {
            /* Bits 31..8 are signed 24-bit microphone data; 7..0 float.
               Keep the 16 most significant bits at unity gain. */
            samples[i] = (int16_t)(slot >> 16);
        }
    }
    return true;
}

bool ics52000_capture(int16_t *samples, size_t count)
{
    if (samples == NULL || count == 0 || (RCC_PLLCKSELR & 3U) != 0 ||
        (RCC_CR & (PLL2_ON | PLL2_READY)))
        return false;

    configure_pins(); /* WS remains GPIO low while SCK starts */
    bool ready = start_audio_clock();
    if (ready) {
        start_sai();
        ready = read_frames(NULL, CLOCK_ONLY_FRAMES);
        if (ready) {
            /* Only slot 0 feeds the FIFO. On its completion we are halfway
               through the frame and the SAI FS output is low. Route WS
               now so the first visible leading edge is a full pulse. */
            GPIOE_MODER = (GPIOE_MODER & ~(3U << (2 * FS_PIN))) |
                          (GPIO_AF << (2 * FS_PIN));
            ready = read_frames(NULL, SETTLING_FRAMES) && read_frames(samples, count);
        }
    }

    /* Return to microphone standby with both clocks held low. The next
       capture resets the SAI, including its FIFO and sticky error bits. */
    GPIOE_MODER = (GPIOE_MODER & ~(15U << 8)) |
                  (GPIO_OUTPUT << (2 * FS_PIN)) | (GPIO_OUTPUT << (2 * SCK_PIN));
    if (RCC_APB2ENR & SAI1_CLOCK) {
        RCC_APB2RSTR |= SAI1_CLOCK;
        RCC_APB2RSTR &= ~SAI1_CLOCK;
        RCC_APB2ENR &= ~SAI1_CLOCK;
    }
    RCC_CR &= ~PLL2_ON;
    for (unsigned i = 0; i < POLL_LIMIT; ++i) {
        if (!(RCC_CR & PLL2_READY))
            return ready;
    }
    return false;
}
