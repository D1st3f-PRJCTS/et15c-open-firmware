#include "defe.h"
#include "soc.h"
#include "timer.h"

#define DEFE_REG(off) (DEFE_BASE + (off))

/* Exact 32-entry FIR scaling coefficient table extracted from stock 0x800ADF1C */
static const uint32_t defe_fir_coef[32] = {
	0x00004000u, 0x000140FFu, 0x00033FFEu, 0x00043FFDu,
	0x00063EFCu, 0xFF083DFCu, 0x000A3BFBu, 0xFF0D39FBu,
	0xFF0F37FBu, 0xFF1136FAu, 0xFE1433FBu, 0xFE1631FBu,
	0xFD192FFBu, 0xFD1C2CFBu, 0xFD1F29FBu, 0xFC2127FCu,
	0xFC2424FCu, 0xFC2721FCu, 0xFB291FFDu, 0xFB2C1CFDu,
	0xFB2F19FDu, 0xFB3116FEu, 0xFB3314FEu, 0xFA3611FFu,
	0xFB370FFFu, 0xFB390DFFu, 0xFB3B0A00u, 0xFC3D08FFu,
	0xFC3E0600u, 0xFD3F0400u, 0xFE3F0300u, 0xFF400100u,
};

void defe_init(void)
{
	/* Enable DEFE bus clock gate and deassert reset (bit 14 in BUS_GATE1/BUS_RST1) */
	wr(CCU_BUS_GATE1, rd(CCU_BUS_GATE1) | (1u << 14));
	wr(CCU_BUS_RST1, rd(CCU_BUS_RST1) & ~(1u << 14));
	udelay(20u);
	wr(CCU_BUS_RST1, rd(CCU_BUS_RST1) | (1u << 14));
	mdelay(1u);

	/* Enable DEFE module, clear reset/IRQ enables (matching 0x800858D0) */
	wr(DEFE_REG(0x004u), rd(DEFE_REG(0x004u)) & ~0x00010000u);
	wr(DEFE_REG(0x068u), rd(DEFE_REG(0x068u)) & ~0x0000D000u);
	wr(DEFE_REG(0x000u), (rd(DEFE_REG(0x000u)) | 1u) & ~0x80000000u);
}

/* Program the whole stock sequence (0x800ADF1C: input/output addresses, CSC, scale factors, FIR tables,
 * sizes) and start the write-back; does NOT wait. Completion: defe_busy() == 0. */
void defe_start(uint32_t src_yuv422, uint32_t dst_argb, uint32_t out_w, uint32_t out_h)
{
	const uint32_t in_w = 192u;
	const uint32_t in_h = 256u;
	uint32_t i;

	/* Input YUV422 interleaved (192x256, stride 384 B = 0x180) */
	wr(DEFE_REG(0x040u), in_w * 2u);
	wr(DEFE_REG(0x044u), 0u);
	wr(DEFE_REG(0x048u), 0u);
	wr(DEFE_REG(0x020u), src_yuv422);
	wr(DEFE_REG(0x024u), 0u);
	wr(DEFE_REG(0x028u), 0u);

	wr(DEFE_REG(0x04Cu), 0x00000112u); /* interleaved YUV422, ps=2 */
	wr(DEFE_REG(0x100u), ((in_h - 1u) << 16) | (in_w - 1u));         /* 0x00FF00BF */
	wr(DEFE_REG(0x200u), ((in_h - 1u) << 16) | ((in_w / 2u) - 1u));  /* 0x00FF005F */
	wr(DEFE_REG(0x0E0u), 0u);

	/* Output write-back ARGB8888 (out_w x out_h, stride out_w * 4 B) */
	wr(DEFE_REG(0x0D4u), out_w * 4u);
	wr(DEFE_REG(0x0D8u), 0u);
	wr(DEFE_REG(0x0DCu), 0u);
	wr(DEFE_REG(0x050u), dst_argb);
	wr(DEFE_REG(0x054u), 0u);
	wr(DEFE_REG(0x058u), 0u);

	wr(DEFE_REG(0x004u), rd(DEFE_REG(0x004u)) | 0x00000004u);

	/* BT.601 YUV->RGB CSC matrix */
	wr(DEFE_REG(0x070u), 0x000004A8u);
	wr(DEFE_REG(0x080u), 0x000004A8u);
	wr(DEFE_REG(0x090u), 0x000004A8u);
	wr(DEFE_REG(0x074u), 0x00001E70u);
	wr(DEFE_REG(0x084u), 0x00000812u);
	wr(DEFE_REG(0x094u), 0x00000000u);
	wr(DEFE_REG(0x078u), 0x00001CBFu);
	wr(DEFE_REG(0x088u), 0x00000000u);
	wr(DEFE_REG(0x098u), 0x00000662u);
	wr(DEFE_REG(0x07Cu), 0x00000878u);
	wr(DEFE_REG(0x08Cu), 0x00002EB1u);
	wr(DEFE_REG(0x09Cu), 0x00003211u);

	wr(DEFE_REG(0x008u), 0u);
	wr(DEFE_REG(0x00Cu), 0u);

	/* Scale factors: (in << 16) / out */
	wr(DEFE_REG(0x108u), udiv32(in_w << 16, out_w));        /* 0x9999 for 192->320 */
	wr(DEFE_REG(0x10Cu), udiv32(in_h << 16, out_h));        /* 0x997A for 256->427 */
	wr(DEFE_REG(0x208u), udiv32((in_w / 2u) << 16, out_w)); /* 0x4CCC for 96->320 */
	wr(DEFE_REG(0x20Cu), udiv32(in_h << 16, out_h));        /* 0x997A */

	wr(DEFE_REG(0x05Cu), 0x00000101u); /* ARGB8888 output */
	wr(DEFE_REG(0x02Cu), 0u);
	wr(DEFE_REG(0x110u), 0u);
	wr(DEFE_REG(0x210u), 0u);
	wr(DEFE_REG(0x114u), 0u);
	wr(DEFE_REG(0x118u), 0u);
	wr(DEFE_REG(0x214u), 0u);
	wr(DEFE_REG(0x218u), 0u);

	/* Load FIR filter coefficient RAM. Stock 0x800850D8..0x80085100: set bit 23 (coefficient access),
	 * then poll reg 0x68 bit 11 (access granted, at most 20 reads) before writing the tables. */
	wr(DEFE_REG(0x004u), rd(DEFE_REG(0x004u)) | 0x00800000u);
	{
		uint32_t t0 = (uint32_t)timer_ticks_24m();
		while (!(rd(DEFE_REG(0x068u)) & 0x800u) &&
		       ((uint32_t)timer_ticks_24m() - t0) < 24000u * 2u)
			;
	}
	for (i = 0u; i < 32u; i++) {
		uint32_t c = defe_fir_coef[i];
		wr(DEFE_REG(0x400u + i * 4u), c);
		wr(DEFE_REG(0x500u + i * 4u), c);
		wr(DEFE_REG(0x600u + i * 4u), c);
		wr(DEFE_REG(0x700u + i * 4u), c);
	}
	wr(DEFE_REG(0x004u), rd(DEFE_REG(0x004u)) & ~0x00800000u);

	wr(DEFE_REG(0x104u), ((out_h - 1u) << 16) | (out_w - 1u));
	wr(DEFE_REG(0x204u), ((out_h - 1u) << 16) | (out_w - 1u));

	/* Commit registers, enable write-back, and start frame */
	wr(DEFE_REG(0x004u), rd(DEFE_REG(0x004u)) | 0x00000800u);
	wr(DEFE_REG(0x004u), rd(DEFE_REG(0x004u)) | 0x00000001u);
	wr(DEFE_REG(0x004u), rd(DEFE_REG(0x004u)) | 0x00010000u);
}

int defe_busy(void)
{
	return (rd(DEFE_REG(0x004u)) & 0x00010000u) ? 1 : 0;
}

void defe_scale_yuv422_to_argb(uint32_t src_yuv422, uint32_t dst_argb,
                                uint32_t out_w, uint32_t out_h)
{
	defe_start(src_yuv422, dst_argb, out_w, out_h);
	/* Wait for frame write-back completion (bit 16 self-clears) with 30 ms timeout */
	{
		uint32_t t0 = (uint32_t)timer_ticks_24m();
		while (rd(DEFE_REG(0x004u)) & 0x00010000u) {
			if (((uint32_t)timer_ticks_24m() - t0) >= 30u * 24000u)
				break;
		}
	}
}
