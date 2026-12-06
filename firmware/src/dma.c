#include "dma.h"
#include "soc.h"
#include "timer.h"

void dma_init(void)
{
	/* Enable DMA AHB clock gate & deassert reset (bit 6) */
	wr(CCU_BUS_GATE0, rd(CCU_BUS_GATE0) | (1u << 6));
	wr(CCU_BUS_RST0, rd(CCU_BUS_RST0) & ~(1u << 6));
	udelay(20u);
	wr(CCU_BUS_RST0, rd(CCU_BUS_RST0) | (1u << 6));
}

void dma_ndma_spi1_rx_start(uint32_t ch, uint32_t dst_addr, uint32_t len)
{
	/* Match stock app 0x8008550c + 0x800ADB6C verbatim:
	 *   PTY_CFG: bit 0 set, bit 16 cleared (the stock driver clears it unless continuous mode)
	 *   src = SPI1_RXD (0x01C06300), DRQ=5, fixed addr, 8-bit, burst=1
	 *   dst = DRAM (dst_addr), DRQ=0x11, linear addr, 8-bit (bits 25:24=0), burst=4 (bit 23=1)
	 *   bit 29 = 0 (normal mode, NOT continuous), bit 31 = 1 (enable) -> 0x80910025 */
	wr(DMA_IRQ_PEND, (3u << (ch * 2u)));
	wr(DMA_PTY_CFG, (rd(DMA_PTY_CFG) & ~(1u << 16)) | 1u);      /* stock 0x8008550C: bit 16 cleared (mode != 1) */
	wr(NDMA_CFG(ch), 0u);
	wr(NDMA_SRC(ch), SPI1_RXD);
	wr(NDMA_DST(ch), dst_addr);
	wr(NDMA_BC(ch), len);
	wr(NDMA_CFG(ch), 0x80910025u);
}

int dma_ndma_wait(uint32_t ch, uint32_t timeout_ms)
{
	uint32_t done_bit = (2u << (ch * 2u));
	uint32_t start = timer_ms();
	while ((rd(NDMA_CFG(ch)) & (1u << 31)) && !(rd(DMA_IRQ_PEND) & done_bit)) {
		if ((timer_ms() - start) >= timeout_ms)
			return -1;
	}
	wr(DMA_IRQ_PEND, done_bit);
	return 0;
}

void dma_ndma_stop(uint32_t ch)
{
	wr(NDMA_CFG(ch), rd(NDMA_CFG(ch)) & ~(1u << 31));
}
