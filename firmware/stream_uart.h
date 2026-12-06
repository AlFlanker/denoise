#ifndef GTCRN_STREAM_UART_H
#define GTCRN_STREAM_UART_H

#include <stdbool.h>
#include <stddef.h>

/* Call after stream_clock_init. Foreground only. USART3, PD8/PD9, 1 Mbaud 8N1. */
void stream_uart_init(void);
int stream_uart_rx(void);  /* byte, or -1 when empty or corrupted */

/* Copies up to 536 bytes into SRAM1, starts a normal-mode DMA transfer and
 * returns immediately. False for invalid length, busy transmitter or fault. */
bool stream_uart_send(const void *data, size_t bytes);

/* True after the last stop bit leaves PD8. DMA errors and stuck transfers
 * latch a fault, recoverable by stream_uart_init(). */
bool stream_uart_idle(void);
bool stream_uart_fault(void);

#endif
