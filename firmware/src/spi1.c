#include "spi1.h"
#include "soc.h"
#include "clk.h"
#include "gpio.h"
#include "dma.h"
#include "timer.h"

void spi1_init(void)
{
	uint32_t p;
	uint32_t ahb = clk_ahb_hz();
	uint32_t n;

	/* PE7..PE10 = SPI1 (func4), drv=3, no pull */
	for (p = 7u; p <= 10u; p++) {
		pio_cfg(PORT_E, p, 4u);
		pio_drv(PORT_E, p, 3u);
		pio_pull(PORT_E, p, 0u);
	}

	/* Gate & reset SPI1 (bit 21) */
	wr(CCU_BUS_GATE0, rd(CCU_BUS_GATE0) | (1u << 21));
	wr(CCU_BUS_RST0, rd(CCU_BUS_RST0) & ~(1u << 21));
	udelay(20u);
	wr(CCU_BUS_RST0, rd(CCU_BUS_RST0) | (1u << 21));

	/* Target <= 60 MHz (0x03938700): AHB/(2*(n+1)) <= 60 MHz. The stock app searches n = 2..9
	 * because its AHB is 300 MHz (n = 2 -> 50 MHz); with our 204 MHz AHB the equivalent is n = 1
	 * (51 MHz): n = 2 gives only 34 MHz, 0x31600 bytes then take 47 ms > the 40 ms frame period. */
	for (n = 1u; n < 9u; n++) {
		if (udiv32(ahb, 2u * (n + 1u)) <= 60000000u)
			break;
	}
	wr(SPI1_CCR, 0x1000u | n);

	/* Soft reset + TP_EN + Master + Enable */
	wr(SPI1_GCR, rd(SPI1_GCR) | 0x80000083u);
	{
		uint32_t k = 100000u;
		while ((rd(SPI1_GCR) & (1u << 31)) && --k)
			;
	}

	/* Mode 3 (CPOL=1, CPHA=1), SPOL=1, SS_OWNER=1, bit 13 */
	wr(SPI1_TCR, rd(SPI1_TCR) | 0x2047u);
	wr(SPI1_FCR, rd(SPI1_FCR) | 0x80008008u);
	wr(SPI1_FSR, rd(SPI1_FSR) | 0x80408040u);
}

/* M14: after a timeout the exchange may still be set up (XCH) and stale bytes sit in the FIFOs: soft reset, same register set-up as spi1_init
 * (the clock divider survives the reset like in init), chip select released */
static void spi1_recover(void)
{
	uint32_t k = 100000u;

	wr(SPI1_GCR, rd(SPI1_GCR) | 0x80000083u);
	while ((rd(SPI1_GCR) & (1u << 31)) && --k)
		;
	wr(SPI1_TCR, rd(SPI1_TCR) | 0x2047u);
	wr(SPI1_FCR, rd(SPI1_FCR) | 0x80008008u);
	wr(SPI1_FSR, rd(SPI1_FSR) | 0x80408040u);
	wr(SPI1_TCR, (rd(SPI1_TCR) & ~0xB0u) | 0x80u);
}

void spi1_cs_low(void)
{
	wr(SPI1_TCR, rd(SPI1_TCR) & ~0xB0u);
}

void spi1_cs_high(void)
{
	wr(SPI1_TCR, (rd(SPI1_TCR) & ~0xB0u) | 0x80u);
}

static struct spi1_diag diag;

void spi1_get_diag(struct spi1_diag *d)
{
	*d = diag;
}

static void diag_capture(uint32_t stage)
{
	diag.stage = stage;
	diag.dma_pend = rd(DMA_IRQ_PEND);
	diag.ndma_cfg = rd(NDMA_CFG(1u));
	diag.ndma_bc = rd(NDMA_BC(1u));
	diag.fsr = rd(SPI1_FSR);
	diag.isr = rd(SPI1_ISR);
	diag.tcr = rd(SPI1_TCR);
	diag.fcr = rd(SPI1_FCR);
}

/* stock 0x800DF014: MBC = MTC = BCC = chunk, bytes to TXD, XCH, wait until the RX FIFO holds
 * chunk bytes, read (discard) them. Returns -1 when the RX FIFO never filled (20 ms). */
int spi1_tx_pio(const uint8_t *tx, uint32_t len)
{
	uint32_t off = 0u;
	{                                                    /* start from clean FIFOs */
		uint32_t n = 100000u;

		wr(SPI1_FCR, rd(SPI1_FCR) | (1u << 15) | (1u << 31));
		while ((rd(SPI1_FCR) & ((1u << 15) | (1u << 31))) && --n)
			;
	}
	while (off < len) {
		uint32_t chunk = len - off;
		uint32_t i, t0;
		if (chunk > 64u)
			chunk = 64u;

		wr(SPI1_MBC, chunk);
		wr(SPI1_MTC, chunk);
		wr(SPI1_BCC, chunk);
		for (i = 0; i < chunk; i++)
			wr8(SPI1_TXD, tx[off + i]);

		wr(SPI1_TCR, rd(SPI1_TCR) | (1u << 31));
		t0 = (uint32_t)timer_ticks_24m();
		while ((rd(SPI1_FSR) & 0xFFu) < chunk) {
			if (((uint32_t)timer_ticks_24m() - t0) > 20u * 24000u) {
				diag_capture(1u);
				spi1_recover();
				return -1;
			}
		}
		for (i = 0; i < chunk; i++)
			(void)rd8(SPI1_RXD);

		off += chunk;
	}
	return 0;
}

/* start the payload transfer and return at once (frame capture from the PE5 interrupt) */
void spi1_rx_dma_begin(uint32_t dst_addr, uint32_t len)
{
	/* Reset RX FIFO before starting DMA */
	wr(SPI1_FCR, rd(SPI1_FCR) | (1u << 15) | (1u << 31));
	{
		uint32_t n = 100000u;
		while ((rd(SPI1_FCR) & ((1u << 15) | (1u << 31))) && --n)
			;
	}

	dma_ndma_spi1_rx_start(1u, dst_addr, len);
	wr(SPI1_MBC, len);
	wr(SPI1_MTC, 0u);
	wr(SPI1_BCC, 0u);
	/* RX DMA request = FCR bit 8, TX DMA request = bit 24 (Linux spi-sun6i.c RF_DRQ_EN / TF_DRQ_EN;
	 * stock 0x800DF134(spi 1, tx 0, rx 1) clears bit 24 and sets bit 8). This used to be the other
	 * way round, so NDMA never got its request and every frame timed out. */
	wr(SPI1_FCR, (rd(SPI1_FCR) & ~(1u << 24)) | (1u << 8));
	wr(SPI1_TCR, rd(SPI1_TCR) | (1u << 31));
}

/* 1 when NDMA channel 1 has moved all bytes (stock 0x800856F0: DMA_IRQ_PEND end bit) */
int spi1_rx_dma_done(void)
{
	return !(rd(NDMA_CFG(1u)) & (1u << 31)) || (rd(DMA_IRQ_PEND) & (2u << 2));
}

void spi1_rx_dma_end(int ok)
{
	if (!ok)
		diag_capture(2u);
	wr(DMA_IRQ_PEND, 2u << 2);
	dma_ndma_stop(1u);
	wr(SPI1_FCR, rd(SPI1_FCR) & ~(1u << 8));
	if (!ok)
		spi1_recover();
}

int spi1_rx_dma(uint32_t dst_addr, uint32_t len, uint32_t timeout_ms)
{
	int rc;

	spi1_rx_dma_begin(dst_addr, len);
	rc = dma_ndma_wait(1u, timeout_ms);
	if (rc < 0)
		diag_capture(2u);
	dma_ndma_stop(1u);
	wr(SPI1_FCR, rd(SPI1_FCR) & ~(1u << 8));
	return rc;
}
