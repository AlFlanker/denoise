#include "ics52000.h"
#include "stream_clock.h"

/* STM32H743 RM0433: RCC, GPIOE, SAI1 block A. Reset Handler leaves HSI
 * undivided (64 MHz); both system clock profiles reserve PLL2 for SAI. */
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

static bool microphone_available(void)
{
    return !(RCC_PLLCKSELR & 3U) && !(RCC_CR & (PLL2_ON | PLL2_READY));
}

static bool warm_up_microphone(void)
{
    configure_pins(); /* WS remains GPIO low while SCK starts */
    if (!start_audio_clock())
        return false;
    start_sai();
    if (!read_frames(NULL, CLOCK_ONLY_FRAMES))
        return false;
    /* Slot 0 has just finished. Route WS during the idle second slot
       so the microphone sees a full first pulse at the next frame. */
    GPIOE_MODER = (GPIOE_MODER & ~(3U << (2 * FS_PIN))) |
                  (GPIO_AF << (2 * FS_PIN));
    return read_frames(NULL, SETTLING_FRAMES);
}

static bool stop_microphone(void)
{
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
            return true;
    }
    return false;
}

bool ics52000_capture(int16_t *samples, size_t count)
{
    if (samples == NULL || !count || !microphone_available())
        return false;
    bool ready = warm_up_microphone() && read_frames(samples, count);
    return stop_microphone() && ready;
}

/* Continuous image: DMA1 stream 0 receives SAI1_A through DMAMUX1 channel 0.
 * Direct mode, one 32-bit peripheral/memory transfer per active TDM slot.
 * Stream 1 on the same controller is reserved for the separate UART sender. */
#define RCC_AHB1ENR      REG32(0x580244D8)
#define DMA1_LISR        REG32(0x40020000)
#define DMA1_LIFCR       REG32(0x40020008)
#define DMA1_S0CR        REG32(0x40020010)
#define DMA1_S0NDTR      REG32(0x40020014)
#define DMA1_S0PAR       REG32(0x40020018)
#define DMA1_S0M0AR      REG32(0x4002001C)
#define DMA1_S0FCR       REG32(0x40020024)
#define DMAMUX1_C0CR     REG32(0x40020800)
#define DWT_CYCCNT       REG32(0xE0001004)
#define NVIC_ISER0       REG32(0xE000E100)
#define NVIC_ICER0       REG32(0xE000E180)
#define NVIC_ICPR0       REG32(0xE000E280)

enum {
    HOP = ICS52000_HOP,
    QUEUE_HOPS = 8,
    STALL_CYCLES = STREAM_CORE_HZ / 16U, /* 62.5 ms at the stream CPU clock */
    DMA_IRQ = 1U << 11,
    DMA_HALF = 1U << 4,
    DMA_FULL = 1U << 5,
    DMA_FLAGS = 0x3DU, /* FEIF0, DMEIF0, TEIF0, HTIF0, TCIF0 */
    SAI_DMA_ENABLE = 1U << 17,
    SAI_ERRORS = (1U << 2) | 1U /* WCKCFG, OVRUDR */
};

/* Linker places this in D2 SRAM1, mapped Normal non-cacheable by the
 * continuous image's MPU. CPU never writes this ring. The PCM queue is
 * private to the CPU, so it can live in ordinary cacheable application RAM. */
static volatile uint32_t slots[2][HOP] __attribute__((section(".stream_dma"), aligned(32)));
static int16_t queue[QUEUE_HOPS][HOP];
static volatile uint32_t produced, consumed, last_boundary_cycles;
static volatile bool stream_failed;
static bool streaming;

static inline void barrier(void)
{
    __asm volatile ("dmb" ::: "memory");
}

void ics52000_stream_irq(void)
{
    uint32_t flags = DMA1_LISR & DMA_FLAGS;
    DMA1_LIFCR = flags;  /* clear only the observed flags of this stream */
    if (flags == 0)
        return;

    uint32_t now = DWT_CYCCNT;
    uint32_t index = produced;
    unsigned half = index & 1U;
    /* HT then TC must alternate; both pending means DMA has already
       resumed writing the older half. Never return such a block. */
    if (flags == (half ? DMA_FULL : DMA_HALF) && !(SAI_ASR & SAI_ERRORS) &&
        index - consumed < QUEUE_HOPS && now - last_boundary_cycles <= STALL_CYCLES) {
        barrier();
        for (unsigned i = 0; i < HOP; ++i)
            queue[index % QUEUE_HOPS][i] = (int16_t)(slots[half][i] >> 16);
        barrier();
        /* If a new boundary occurred during the copy, discard the
           uncommitted queue slot. The foreground hasn't seen it yet. */
        if (!(DMA1_LISR & DMA_FLAGS)) {
            last_boundary_cycles = now;
            produced = index + 1U;
            return;
        }
    }
    stream_failed = true;
    NVIC_ICER0 = DMA_IRQ;
    __asm volatile ("dsb" ::: "memory");
}

static void stop_dma(void)
{
    NVIC_ICER0 = DMA_IRQ;
    __asm volatile ("dsb\nisb" ::: "memory");
    DMA1_S0CR &= ~1U;
    for (unsigned i = 0; i < POLL_LIMIT && (DMA1_S0CR & 1U); ++i) {}
    DMA1_LIFCR = DMA_FLAGS;
    NVIC_ICPR0 = DMA_IRQ;
}

bool ics52000_stream_start(void)
{
    if (streaming || !microphone_available())
        return false;
    RCC_AHB1ENR |= 1U; /* DMA1 / DMAMUX1 clock; shared with UART DMA */
    (void)RCC_AHB1ENR;
    if (DMA1_S0CR & 1U)
        return false;

    produced = consumed = 0;
    stream_failed = false;
    DMAMUX1_C0CR = 87U;
    DMA1_S0PAR = (uint32_t)(uintptr_t)&SAI_ADR;
    DMA1_S0M0AR = (uint32_t)(uintptr_t)slots;
    DMA1_S0NDTR = 2U * HOP;
    DMA1_S0FCR = 0; /* direct mode; no FIFO packing */
    DMA1_LIFCR = DMA_FLAGS;
    NVIC_ICPR0 = DMA_IRQ;
    DMA1_S0CR = (2U << 16) | (2U << 13) | (2U << 11) | /* high priority, 32-bit */
                (1U << 10) | (1U << 8) | 0x1EU; /* MINC, CIRC, TC/HT/TE/DME IRQ */
    NVIC_ISER0 = DMA_IRQ;
    barrier();
    DMA1_S0CR |= 1U;

    /* The poll-to-DMA handoff keeps SCK and FS running. No inference,
       UART I/O, or peripheral reset between the last settling slot and
       the first slot accepted by the armed DMA stream. */
    if (!warm_up_microphone()) {
        stop_dma();
        stop_microphone();
        return false;
    }
    last_boundary_cycles = DWT_CYCCNT; /* counter enabled by the stream clock setup */
    streaming = true;
    SAI_ACR1 |= SAI_DMA_ENABLE;
    return true;
}

int ics52000_stream_read(int16_t out[HOP])
{
    if (!streaming || !out || stream_failed || (SAI_ASR & SAI_ERRORS))
        return -1;
    /* Sample the IRQ timestamp before reading CYCCNT. An intervening IRQ
       cannot leave a newer timestamp subtracted from an older counter. */
    uint32_t last = last_boundary_cycles;
    if ((uint32_t)(DWT_CYCCNT - last) > STALL_CYCLES)
        return -1;
    uint32_t index = consumed;
    if (index == produced)
        return 0;
    barrier();
    for (unsigned i = 0; i < HOP; ++i)
        out[i] = queue[index % QUEUE_HOPS][i];
    barrier(); /* release this slot only after the last read */
    consumed = index + 1U;
    return stream_failed ? -1 : 1;
}

void ics52000_stream_stop(void)
{
    if (streaming) {
        SAI_ACR1 &= ~SAI_DMA_ENABLE;
        stop_dma();
        stop_microphone();
        streaming = false;
    }
}
