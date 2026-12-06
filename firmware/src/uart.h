#ifndef ET15C_UART_H
#define ET15C_UART_H

#include <stdint.h>

void uart0_init(uint32_t baud);
void uart0_putc(uint8_t c);
void uart0_write(const uint8_t *buf, uint32_t len);
int uart0_getc(uint8_t *out);
void uart0_stats(uint32_t *irqs, uint32_t *overruns, uint32_t *drops, uint32_t *errors, uint32_t *polled);

void uart1_init_tx(uint32_t baud);
void uart1_putc(char c);
void uart1_puts(const char *s);
void uart1_put_hex32(uint32_t v);

#endif
