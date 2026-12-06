#include "stream_uart.h"
#include "stream_clock.h"

#include <stdint.h>
#include <string.h>

/* STM32H743 RM0433. Normal-mode, byte-wide DMA; microphone owns stream 0.
 * This driver never resets the DMA controller or clears another stream's flags. */
#define REG32(address) (*(volatile uint32_t *)(address))
#define RCC_D2CCIP2R    REG32(0x58024454)
#define RCC_AHB1ENR     REG32(0x580244D8)
#define RCC_AHB4ENR     REG32(0x580244E0)
#define RCC_APB1LENR    REG32(0x580244E8)
#define GPIOD_MODER     REG32(0x58020C00)
#define GPIOD_OSPEEDR   REG32(0x58020C08)
#define GPIOD_PUPDR     REG32(0x58020C0C)
#define GPIOD_AFRH      REG32(0x58020C24)
#define USART3_CR1      REG32(0x40004800)
#define USART3_CR3      REG32(0x40004808)
#define USART3_BRR      REG32(0x4000480C)
#define USART3_ISR      REG32(0x4000481C)
#define USART3_ICR      REG32(0x40004820)
#define USART3_RDR      REG32(0x40004824)
#define USART3_TDR_ADDR 0x40004828U
#define DMA1_LISR       REG32(0x40020000)
#define DMA1_LIFCR      REG32(0x40020008)
#define DMA1_S1CR       REG32(0x40020028)
#define DMA1_S1NDTR     REG32(0x4002002C)
#define DMA1_S1PAR      REG32(0x40020030)
#define DMA1_S1M0AR     REG32(0x40020034)
#define DMA1_S1FCR      REG32(0x4002003C)
#define DMAMUX1_C1CR    REG32(0x40020804)

enum {
    DMA_EN = 1U,
    DMA_TX = (1U << 6) | (1U << 10),  /* memory to peripheral, MINC */
    DMA_ERRORS = (1U << 6) | (1U << 8) | (1U << 9), /* FE, DME, TE */
    DMA_DONE = 1U << 11,
    DMA_FLAGS = DMA_ERRORS | (1U << 10) | DMA_DONE,
    UART_TC = 1U << 6,
    UART_DMAT = 1U << 7,
    UART_ACK = (1U << 21) | (1U << 22),
    POLL_LIMIT = 65536,
    /* A 536-byte 8N1 packet takes 5.36 ms. DWT counts at 400 MHz. */
    TX_TIMEOUT_CYCLES = STREAM_CORE_HZ / 50
};

/* The stream linker and MPU place .stream_dma into noncacheable D2 SRAM1.
 * Caller storage may reside on the stack or change immediately after send. */
static uint8_t tx_frame[536] __attribute__((section(".stream_dma"), aligned(32)));
static enum { TX_FAULT, TX_IDLE, TX_ACTIVE } tx_state;
static uint32_t started;

void stream_uart_init(void)
{
    tx_state = TX_FAULT;
    RCC_AHB1ENR |= 1U;             /* DMA1 and its DMAMUX channels */
    (void)RCC_AHB1ENR;
    RCC_AHB4ENR |= 1U << 3;       /* GPIOD */
    (void)RCC_AHB4ENR;
    RCC_APB1LENR |= 1U << 18;     /* USART3 */
    (void)RCC_APB1LENR;

    USART3_CR3 = 0;
    DMA1_S1CR &= ~DMA_EN;
    unsigned tries = POLL_LIMIT;
    while ((DMA1_S1CR & DMA_EN) && --tries) {}
    if (DMA1_S1CR & DMA_EN)
        return;

    DMA1_LIFCR = DMA_FLAGS;
    DMA1_S1CR = DMA_TX;
    DMA1_S1FCR = 0;               /* direct mode */
    DMA1_S1PAR = USART3_TDR_ADDR;
    DMA1_S1M0AR = (uint32_t)(uintptr_t)tx_frame;
    DMAMUX1_C1CR = 46;            /* USART3_TX, no synchronization */

    USART3_CR1 = 0;
    RCC_D2CCIP2R &= ~7U;          /* USART2/3/4/5/7/8 select PCLK1 */
    GPIOD_AFRH = (GPIOD_AFRH & ~0xFFU) | 0x77U;
    GPIOD_PUPDR = (GPIOD_PUPDR & ~(15U << 16)) | (1U << 18);
    GPIOD_OSPEEDR = (GPIOD_OSPEEDR & ~(3U << 16)) | (1U << 16);
    GPIOD_MODER = (GPIOD_MODER & ~(15U << 16)) | (10U << 16);
    USART3_BRR = STREAM_PCLK_HZ / 1000000U; /* OVER8 = 0 */
    USART3_CR1 = (1U << 29) | (1U << 3) | (1U << 2); /* FIFOEN, TE, RE */
    USART3_CR1 |= 1U;             /* UE */
    for (unsigned i = 0; i < POLL_LIMIT; ++i) {
        if ((USART3_ISR & UART_ACK) == UART_ACK) {
            tx_state = TX_IDLE;
            return;
        }
    }
}

int stream_uart_rx(void)
{
    uint32_t isr = USART3_ISR;
    if (isr & 15U) {              /* parity, framing, noise or overrun */
        if (isr & (1U << 5))
            (void)USART3_RDR;
        USART3_ICR = isr & 15U;
        return -1;
    }
    return isr & (1U << 5) ? (int)(USART3_RDR & 0xFFU) : -1;
}

static void poll_tx(void)
{
    if (tx_state != TX_ACTIVE)
        return;
    uint32_t flags = DMA1_LISR;
    if (!(flags & DMA_ERRORS)) {
        if ((flags & DMA_DONE) && !(DMA1_S1CR & DMA_EN) && (USART3_ISR & UART_TC)) {
            USART3_CR3 &= ~UART_DMAT;
            DMA1_LIFCR = DMA_FLAGS;
            tx_state = TX_IDLE;
            return;
        }
        if ((uint32_t)(stream_cycles() - started) < TX_TIMEOUT_CYCLES)
            return;
    }
    /* Stop accepting requests. A subsequent init waits for EN to drop
     * before it reprograms the stream or permits the buffer to be reused. */
    USART3_CR3 &= ~UART_DMAT;
    DMA1_S1CR &= ~DMA_EN;
    tx_state = TX_FAULT;
}

bool stream_uart_idle(void)
{
    poll_tx();
    return tx_state == TX_IDLE && (USART3_ISR & UART_TC);
}

bool stream_uart_fault(void)
{
    poll_tx();
    return tx_state == TX_FAULT;
}

bool stream_uart_send(const void *data, size_t bytes)
{
    poll_tx();
    if (!data || !bytes || bytes > sizeof tx_frame || tx_state != TX_IDLE)
        return false;
    memcpy(tx_frame, data, bytes);
    __asm volatile ("dsb" ::: "memory");
    DMA1_LIFCR = DMA_FLAGS;
    DMA1_S1NDTR = (uint32_t)bytes;
    USART3_ICR = UART_TC;         /* clear stale TC before the first DMA byte */
    started = stream_cycles();
    tx_state = TX_ACTIVE;
    DMA1_S1CR = DMA_TX | DMA_EN;
    USART3_CR3 |= UART_DMAT;
    return true;
}
