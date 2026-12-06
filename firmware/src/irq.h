#ifndef ET15C_IRQ_H
#define ET15C_IRQ_H

#include <stdint.h>

typedef void (*irq_fn_t)(void);

void irq_init(void);
void irq_register(uint32_t irq, irq_fn_t fn);
void irq_enable(uint32_t irq);
void irq_disable(uint32_t irq);
void irq_global_enable(void);
void irq_global_disable(void);
void irq_dispatch(void);

#endif
