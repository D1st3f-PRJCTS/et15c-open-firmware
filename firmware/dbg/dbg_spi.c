/* dbg_spi.c - OP_SPIFRAME: read one thermal frame over SPI1 exactly like the stock app
 * (analysis/hwspec/sec_sensor.md 1.2, 1.7; stock VAs: frame task 0x800ADB6C, SPI helpers
 * 0x800DF014 (PIO transfer), 0x800DF134 (DMA enables), 0x800DF24C (MBC/MTC/BCC), 0x800DF27C
 * (XCH), 0x800DF22C / 0x800DF110 (CS low / high), NDMA driver 0x8008550C):
 *
 *   PE7 CS, PE8 MOSI, PE9 CLK, PE10 MISO: function 4, drive 3, no pull
 *   SPI1 gate 0x01C20060 bit 21, reset 0x01C202C0 bit 21; DMA gate/reset bit 6
 *   CCR = 0x1000 | n; GCR |= 0x80000083; TCR |= 0x2047 (mode 3, SPOL, SS_OWNER); FCR |= 0x80008008;
 *   +0x1C |= 0x80408040 (stock writes it, harmless)
 *   frame: wait for the PE5 strobe (EINT pending bit), CS low (TCR &= ~0xB0), PIO 32 bytes
 *   E1 00 .. 00 (MBC = MTC = BCC = 32, XCH, wait RX count, discard), then MBC = len, MTC = 0,
 *   BCC = 0, FCR bit 8 = RX DMA request (stock 0x800DF134(1, tx = 0, rx = 1): bit 24 cleared,
 *   bit 8 set), NDMA ch1 cfg 0x80910025 (src SPI1_RXD DRQ 5 fixed 8 bit, dst DRAM DRQ 0x11
 *   linear), XCH, poll NDMA completion, stop, CS high (TCR |= 0x80).
 *
 * Arguments (dbg_op.a[]):
 *   a0 flags: bit0 DMA instead of PIO, bit1 do not wait for PE5, bit2 DMA with FCR bit 24
 *             (TX request, what fw/src/spi1.c did before this tool existed) instead of bit 8,
 *             bit3 skip the 32-byte E1 header phase, bit4 keep PE7-PE10 configured afterwards,
 *             bit5 keep PTY_CFG bit 16 set (fw/src/dma.c did; stock clears it)
 *   a1 length in bytes (0 = 0x31600, max 0x40000)
 *   a2 PE5 wait ms (0 = 500)
 *   a3 destination (0 = 0x80400000; DRAM >= 0x80200000, below 0x81E00000)
 *   a4 SPI divider n, SCLK = AHB / (2 (n + 1)); 0 = default: DMA first n >= 1 with <= 60 MHz,
 *      PIO 12 (~8 MHz, the CPU has to keep up with the FIFO)
 *   a5 receive timeout ms (0 = DMA 600, PIO 3000)
 *   a6 ms to wait between the PE5 strobe and CS low
 * R_SPIFRAME: u32 w[24] (see fill below), u8 hdr[32], u8 s0[64] (bytes 0..63), s1[32] (0x470..),
 * s2[16] (0x1600..), s3[16] (0x19600..).
 */
#include "mon.h"

#define CCU_BUS_GATE0   (CCU_BASE + 0x060u)
#define CCU_BUS_RST0    (CCU_BASE + 0x2C0u)
#define G0_DMA          (1u << 6)
#define G0_SPI1         (1u << 21)

#define SPI1_BASE       0x01C06000u
#define SPI1_GCR        (SPI1_BASE + 0x004u)
#define SPI1_TCR        (SPI1_BASE + 0x008u)
#define SPI1_ISR        (SPI1_BASE + 0x014u)
#define SPI1_FCR        (SPI1_BASE + 0x018u)
#define SPI1_FSR        (SPI1_BASE + 0x01Cu)
#define SPI1_CCR        (SPI1_BASE + 0x024u)
#define SPI1_MBC        (SPI1_BASE + 0x030u)
#define SPI1_MTC        (SPI1_BASE + 0x034u)
#define SPI1_BCC        (SPI1_BASE + 0x038u)
#define SPI1_TXD        (SPI1_BASE + 0x200u)
#define SPI1_RXD        (SPI1_BASE + 0x300u)

#define DMA_BASE        0x01C02000u
#define DMA_PEND        (DMA_BASE + 0x04u)
#define DMA_PTY         (DMA_BASE + 0x08u)
#define NDMA1_CFG       (DMA_BASE + 0x120u)
#define NDMA1_SRC       (DMA_BASE + 0x124u)
#define NDMA1_DST       (DMA_BASE + 0x128u)
#define NDMA1_BC        (DMA_BASE + 0x12Cu)

#define EINT_CFG0       0x01C20A20u        /* PE EINT bank: CFG0..3, CTL 0x30, STA 0x34, DEB 0x38 */
#define EINT_CTL        0x01C20A30u
#define EINT_STA        0x01C20A34u
#define EINT_DEB        0x01C20A38u

#define SF_DMA          (1u << 0)
#define SF_NO_PE5       (1u << 1)
#define SF_TXBIT        (1u << 2)
#define SF_NO_HDR       (1u << 3)
#define SF_KEEP_PINS    (1u << 4)
#define SF_PTY16        (1u << 5)

#define T_PE5   1u
#define T_HDR   2u
#define T_RX    4u

static u32 rd8p(u32 a)
{
	return *(volatile u8 *)(uintptr_t)a;
}

static void pio_drv(u32 port, u32 pin, u32 drv)
{
	u32 a = PORT_REG(port) + 0x14u + (pin >> 4) * 4u, sh = (pin & 15u) * 2u;
	wr(a, (rd(a) & ~(3u << sh)) | ((drv & 3u) << sh));
}

static u32 pio_get_drv(u32 port, u32 pin)
{
	return (rd(PORT_REG(port) + 0x14u + (pin >> 4) * 4u) >> ((pin & 15u) * 2u)) & 3u;
}

static u32 ahb_hz(void)
{
	static const u8 t[4] = { 2, 2, 4, 8 };
	return clk_apb_hz() * t[(rd(CCU_AHB_APB) >> 8) & 3u];
}

s32 op_spiframe(const struct dbg_op *op)
{
	u32 f = op->a[0];
	u32 len = op->a[1] ? op->a[1] : 0x31600u;
	u32 pe5_ms = op->a[2] ? op->a[2] : 500u;
	u32 dst = op->a[3] ? op->a[3] : 0x80400000u;
	u32 n = op->a[4];
	u32 rx_ms = op->a[5] ? op->a[5] : ((f & SF_DMA) ? 600u : 3000u);
	u32 pre_ms = op->a[6];
	u32 ahb = ahb_hz();
	u32 sv_cfg[5], sv_pull[5], sv_drv[5];
	u32 sv_eint_cfg, sv_eint_deb;
	u32 w[24];
	u8 hdr[32];
	u32 got = 0, tmo = 0, i, p, t_op = t_now(), t_edge = 0, t_cs, t_hdr = 0, t_x, t_end = 0;
	volatile u8 *d8;
	u8 *rec;
	s32 res = RES_OK;
	static const u8 pins[5] = { 5, 7, 8, 9, 10 };

	if (len > 0x40000u || dst < 0x80200000u || dst + len > 0x81E00000u || (dst & 3u) ||
	    pe5_ms > 5000u || rx_ms > 7000u || pre_ms > 1000u || n > 255u)
		return RES_BAD_ARGS;
	if (!n) {
		if (f & SF_DMA) {
			for (n = 1; n < 9u && udiv(ahb, 2u * (n + 1u)) > 60000000u; n++)
				;
		} else {
			n = 12u;
		}
	}
	for (i = 0; i < 24u; i++)
		w[i] = 0;
	for (i = 0; i < 32u; i++)
		hdr[i] = 0;
	d8 = (volatile u8 *)(uintptr_t)dst;

	for (i = 0; i < 5u; i++) {
		sv_cfg[i] = pio_get_cfg(PORT_E, pins[i]);
		sv_pull[i] = pio_get_pull(PORT_E, pins[i]);
		sv_drv[i] = pio_get_drv(PORT_E, pins[i]);
	}
	sv_eint_cfg = rd(EINT_CFG0);
	sv_eint_deb = rd(EINT_DEB);

	/* ---- stock bring-up (spi1_init / dma_init in fw/src) */
	for (p = 7u; p <= 10u; p++) {
		pio_cfg(PORT_E, p, 4u);
		pio_drv(PORT_E, p, 3u);
		pio_pull(PORT_E, p, 0u);
	}
	wr(CCU_BUS_GATE0, rd(CCU_BUS_GATE0) | G0_SPI1 | G0_DMA);
	wr(CCU_BUS_RST0, rd(CCU_BUS_RST0) & ~(G0_SPI1 | G0_DMA));
	udelay(20u);
	wr(CCU_BUS_RST0, rd(CCU_BUS_RST0) | G0_SPI1 | G0_DMA);
	udelay(20u);
	wr(SPI1_CCR, 0x1000u | n);
	wr(SPI1_GCR, rd(SPI1_GCR) | 0x80000083u);
	for (i = 0; i < 100000u && (rd(SPI1_GCR) & (1u << 31)); i++)
		;
	wr(SPI1_TCR, rd(SPI1_TCR) | 0x2047u);
	wr(SPI1_FCR, rd(SPI1_FCR) | 0x80008008u);
	wr(SPI1_FSR, rd(SPI1_FSR) | 0x80408040u);
	log_regblk(SPI1_BASE, 16u);                        /* state before the frame */

	/* ---- PE5 as EINT input (rising edge); the pending bit catches the ~15 us strobe */
	pio_cfg(PORT_E, 5u, 6u);
	pio_pull(PORT_E, 5u, 0u);
	wr(EINT_CFG0, rd(EINT_CFG0) & ~(0xFu << 20));
	wr(EINT_DEB, rd(EINT_DEB) | 1u);
	wr(EINT_STA, 1u << 5);
	if (!(f & SF_NO_PE5)) {
		u32 t = t_now();
		while (!(rd(EINT_STA) & (1u << 5))) {
			if (!budget_left_ms(10u) || (t_now() - t) > pe5_ms * 24000u) {
				tmo |= T_PE5;
				break;
			}
		}
		wr(EINT_STA, 1u << 5);
		t_edge = t_now() - t_op;
	}
	if (tmo & T_PE5) {
		log_err(0x71, 0, 0);                           /* no frame strobe: nothing to read */
		res = RES_FAIL;
		goto out;
	}
	if (pre_ms)
		mdelay(pre_ms);

	/* ---- CS low, 32-byte PIO header E1 00 .. 00 */
	wr(SPI1_TCR, rd(SPI1_TCR) & ~0xB0u);
	t_cs = t_now();
	if (!(f & SF_NO_HDR)) {
		u32 t = t_now();
		wr(SPI1_MBC, 32u);
		wr(SPI1_MTC, 32u);
		wr(SPI1_BCC, 32u);
		for (i = 0; i < 32u; i++)
			*(volatile u8 *)(uintptr_t)SPI1_TXD = i ? 0u : 0xE1u;
		wr(SPI1_TCR, rd(SPI1_TCR) | (1u << 31));
		while ((rd(SPI1_FSR) & 0xFFu) < 32u) {
			if ((t_now() - t) > 20u * 24000u) {
				tmo |= T_HDR;
				break;
			}
		}
		for (i = 0; i < 32u && (rd(SPI1_FSR) & 0xFFu); i++)
			hdr[i] = (u8)rd8p(SPI1_RXD);
		t_hdr = t_now() - t_cs;
	}

	/* ---- payload */
	t_x = t_now();
	if (f & SF_DMA) {
		u32 pty = rd(DMA_PTY);
		wr(DMA_PEND, 3u << 2);                          /* clear ch1 pending */
		pty = (f & SF_PTY16) ? (pty | (1u << 16)) : (pty & ~(1u << 16));
		wr(DMA_PTY, pty | 1u);
		wr(NDMA1_CFG, 0u);
		wr(NDMA1_SRC, SPI1_RXD);
		wr(NDMA1_DST, dst);
		wr(NDMA1_BC, len);
		wr(NDMA1_CFG, 0x80910025u);
		wr(SPI1_MBC, len);
		wr(SPI1_MTC, 0u);
		wr(SPI1_BCC, 0u);
		wr(SPI1_FCR, (rd(SPI1_FCR) & ~((1u << 8) | (1u << 24))) | ((f & SF_TXBIT) ? (1u << 24) : (1u << 8)));
		wr(SPI1_TCR, rd(SPI1_TCR) | (1u << 31));
		{
			u32 t = t_now();
			while ((rd(NDMA1_CFG) & (1u << 31)) && !(rd(DMA_PEND) & (2u << 2))) {
				if (!budget_left_ms(10u) || (t_now() - t) > rx_ms * 24000u) {
					tmo |= T_RX;
					break;
				}
			}
		}
		t_end = t_now() - t_x;
		got = (tmo & T_RX) ? 0u : len;                  /* DMA reports completion, not a count */
	} else {
		u32 t = t_now();
		wr(SPI1_MBC, len);
		wr(SPI1_MTC, 0u);
		wr(SPI1_BCC, 0u);
		wr(SPI1_FCR, rd(SPI1_FCR) & ~((1u << 8) | (1u << 24)));
		wr(SPI1_TCR, rd(SPI1_TCR) | (1u << 31));
		while (got < len) {
			u32 cnt = rd(SPI1_FSR) & 0xFFu;
			if (!cnt) {
				if (!(rd(SPI1_TCR) & (1u << 31))) {     /* transfer finished */
					cnt = rd(SPI1_FSR) & 0xFFu;
					if (!cnt)
						break;
				} else if ((t_now() - t) > rx_ms * 24000u || !budget_left_ms(10u)) {
					tmo |= T_RX;
					break;
				}
				continue;
			}
			while (cnt-- && got < len)
				d8[got++] = (u8)rd8p(SPI1_RXD);
		}
		if (got < len)
			tmo |= T_RX;
		t_end = t_now() - t_x;
	}

	/* ---- state after, CS high, stop DMA */
	w[10] = rd(DMA_PEND);
	w[11] = rd(NDMA1_CFG);
	w[12] = rd(NDMA1_BC);
	w[13] = rd(SPI1_FSR);
	w[14] = rd(SPI1_ISR);
	w[15] = rd(SPI1_TCR);
	w[16] = rd(SPI1_FCR);
	w[17] = rd(SPI1_GCR);
	w[18] = rd(SPI1_CCR);
	log_regblk(SPI1_BASE, 16u);
	log_regblk(DMA_BASE, 3u);
	log_regblk(NDMA1_CFG, 4u);
	wr(SPI1_TCR, (rd(SPI1_TCR) & ~0xB0u) | 0x80u);
	wr(NDMA1_CFG, rd(NDMA1_CFG) & ~(1u << 31));
	wr(SPI1_FCR, rd(SPI1_FCR) & ~((1u << 8) | (1u << 24)));
	if (tmo)
		res = RES_FAIL;

out:
	w[0] = f;
	w[1] = len;
	w[2] = got;
	w[3] = n;
	w[4] = udiv(ahb, 2u * (n + 1u));
	w[5] = udiv(t_edge, TICKS_PER_US);
	w[6] = (u32)(rd(SPI1_FSR) & 0xFFu);
	w[7] = udiv(t_hdr, TICKS_PER_US);
	w[8] = udiv(t_end, TICKS_PER_US);
	w[9] = tmo;
	w[19] = dst;
	w[20] = ahb;
	rec = log_rec(R_SPIFRAME, 24u * 4u + 32u + 64u + 32u + 16u + 16u);
	if (rec) {
		u32 *wp = (u32 *)rec;
		static const u32 off[4] = { 0u, 0x470u, 0x1600u, 0x19600u };
		static const u32 cnt[4] = { 64u, 32u, 16u, 16u };
		u32 k, o = 96u;
		for (i = 0; i < 24u; i++)
			wp[i] = w[i];
		for (i = 0; i < 32u; i++)
			rec[o++] = hdr[i];
		for (k = 0; k < 4u; k++)
			for (i = 0; i < cnt[k]; i++)
				rec[o++] = (off[k] + i < got) ? d8[off[k] + i] : 0u;
	}
	if (!(f & SF_KEEP_PINS)) {
		for (i = 0; i < 5u; i++) {
			pio_pull(PORT_E, pins[i], sv_pull[i]);
			pio_drv(PORT_E, pins[i], sv_drv[i]);
			pio_cfg(PORT_E, pins[i], sv_cfg[i]);
		}
	} else {
		pio_cfg(PORT_E, 5u, sv_cfg[0]);
	}
	wr(EINT_CFG0, sv_eint_cfg);
	wr(EINT_DEB, sv_eint_deb);
	wr(EINT_STA, 1u << 5);
	return res;
}
