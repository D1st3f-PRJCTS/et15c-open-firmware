#ifndef ET15C_DMA_H
#define ET15C_DMA_H

#include <stdint.h>

void dma_init(void);
void dma_ndma_spi1_rx_start(uint32_t ch, uint32_t dst_addr, uint32_t len);
int dma_ndma_wait(uint32_t ch, uint32_t timeout_ms);
void dma_ndma_stop(uint32_t ch);

#endif
