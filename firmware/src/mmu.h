#ifndef ET15C_MMU_H
#define ET15C_MMU_H

#include <stdint.h>

void mmu_init_enable(void);
void dcache_clean_all(void);
void dcache_flush_all(void);                /* clean + invalidate the whole D-cache */
void dcache_clean_range(uint32_t addr, uint32_t len);
void dcache_inv_range(uint32_t addr, uint32_t len);

#endif
