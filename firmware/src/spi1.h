#ifndef ET15C_SPI1_H
#define ET15C_SPI1_H

#include <stdint.h>

void spi1_init(void);
void spi1_cs_low(void);
void spi1_cs_high(void);
int spi1_tx_pio(const uint8_t *tx, uint32_t len);
struct spi1_diag {
	uint32_t stage;     /* 0 none, 1 header PIO wait timed out, 2 NDMA wait timed out */
	uint32_t dma_pend, ndma_cfg, ndma_bc, fsr, isr, tcr, fcr;
};

/* state captured at the last failure */
void spi1_get_diag(struct spi1_diag *d);
void spi1_rx_dma_begin(uint32_t dst_addr, uint32_t len);
int spi1_rx_dma_done(void);
void spi1_rx_dma_end(int ok);
int spi1_rx_dma(uint32_t dst_addr, uint32_t len, uint32_t timeout_ms);

#endif
