#ifndef GTCRN_USART3_H
#define GTCRN_USART3_H
#include <stdint.h>

void serial_init(void);
/* Returns -1 on a receive error or an inter-byte timeout. */
int serial_receive(void);
void serial_send(uint8_t byte);
#endif
