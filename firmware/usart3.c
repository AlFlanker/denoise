#include "usart3.h"

/* STM32H743, RM0433. Entry point assumes a hardware reset: HSI 64 MHz,
   SYSCLK/HCLK/APB1 prescalers at one, USART3 kernel clock = PCLK1. */
#define REG32(address) (*(volatile uint32_t *)(address))
#define RCC_AHB4ENR    REG32(0x580244E0)
#define RCC_APB1LENR   REG32(0x580244E8)
#define GPIOD_MODER    REG32(0x58020C00)
#define GPIOD_PUPDR    REG32(0x58020C0C)
#define GPIOD_AFRH     REG32(0x58020C24)
#define USART3_CR1     REG32(0x40004800)
#define USART3_BRR     REG32(0x4000480C)
#define USART3_ISR     REG32(0x4000481C)
#define USART3_ICR     REG32(0x40004820)
#define USART3_RDR     REG32(0x40004824)
#define USART3_TDR     REG32(0x40004828)
#define SYSTICK_CTRL   REG32(0xE000E010)
#define SYSTICK_LOAD   REG32(0xE000E014)
#define SYSTICK_VAL    REG32(0xE000E018)
#define CLOCK_HZ       64000000U
#define BAUD_RATE      115200U

void serial_init(void)
{
    RCC_AHB4ENR |= 1U << 3;
    (void)RCC_AHB4ENR;              /* peripheral clock enable readback */
    RCC_APB1LENR |= 1U << 18;
    (void)RCC_APB1LENR;

    GPIOD_AFRH = (GPIOD_AFRH & ~0xFFU) | 0x77U; /* PD8/PD9 = AF7 */
    GPIOD_PUPDR = (GPIOD_PUPDR & ~(15U << 16)) | (1U << 18); /* RX pull-up */
    GPIOD_MODER = (GPIOD_MODER & ~(15U << 16)) | (10U << 16);
    USART3_BRR = (CLOCK_HZ + BAUD_RATE / 2) / BAUD_RATE;
    USART3_CR1 = (1U << 3) | (1U << 2) | 1U; /* TE, RE, UE. Reset format 8N1 */
    const uint32_t ready = (1U << 21) | (1U << 22); /* TEACK/REACK */
    while ((USART3_ISR & ready) != ready) {}

    /* 250 ms between bytes before discarding an incomplete packet.
       Use the core clock with no interrupts. */
    SYSTICK_LOAD = CLOCK_HZ / 4 - 1;
    SYSTICK_VAL = 0;
    SYSTICK_CTRL = 5;
}

int serial_receive(void)
{
    SYSTICK_VAL = 0;
    do {
        uint32_t status = USART3_ISR;
        if (status & 0xFU) {       /* parity, framing, noise, or overrun */
            if (status & (1U << 5))
                (void)USART3_RDR;
            USART3_ICR = status & 0xFU;
            return -1;
        }
        if (status & (1U << 5))   /* RXNE */
            return USART3_RDR & 0xFF;
    } while (!(SYSTICK_CTRL & (1U << 16)));
    return -1;
}

void serial_send(uint8_t byte)
{
    while (!(USART3_ISR & (1U << 7))) {} /* TXE */
    USART3_TDR = byte;
}
