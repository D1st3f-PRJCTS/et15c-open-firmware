#ifndef ET15C_GPIO_H
#define ET15C_GPIO_H

#include <stdint.h>

void pio_cfg(uint32_t port, uint32_t pin, uint32_t func);
void pio_pull(uint32_t port, uint32_t pin, uint32_t pull);
void pio_drv(uint32_t port, uint32_t pin, uint32_t drv);
void pio_set(uint32_t port, uint32_t pin);
void pio_clr(uint32_t port, uint32_t pin);
void pio_write(uint32_t port, uint32_t pin, uint32_t val);
uint32_t pio_get(uint32_t port, uint32_t pin);

#endif
