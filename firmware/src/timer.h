#ifndef ET15C_TIMER_H
#define ET15C_TIMER_H

#include <stdint.h>

void timer_init(void);
uint64_t timer_ticks_24m(void);
uint32_t timer_us(void);
uint32_t timer_ms(void);
void udelay(uint32_t us);
void mdelay(uint32_t ms);

#endif
