#include "clk.h"
#include "soc.h"

uint32_t clk_cpu_hz(void)
{
	static const uint8_t ptab[4] = { 1, 2, 4, 4 };
	uint32_t cfg = rd(CCU_CPU_CFG);
	uint32_t src = (cfg >> 16) & 3u;
	if (src == 0u)
		return 32768u;
	if (src == 1u)
		return 24000000u;
	uint32_t p = rd(CCU_PLL_CPU);
	uint32_t n = ((p >> 8) & 0x1Fu) + 1u;
	uint32_t k = ((p >> 4) & 3u) + 1u;
	uint32_t m = (p & 3u) + 1u;
	return udiv32(24000000u * n * k, m * ptab[(p >> 16) & 3u]);
}

uint32_t clk_ahb_hz(void)
{
	uint32_t v = rd(CCU_AHB_APB);
	uint32_t src;
	switch ((v >> 12) & 3u) {
	case 0u: src = 32768u; break;
	case 1u: src = 24000000u; break;
	case 2u: src = clk_cpu_hz(); break;
	default: {
		uint32_t pp = rd(CCU_PLL_PERIPH);
		uint32_t n = ((pp >> 8) & 0x1Fu) + 1u;
		uint32_t k = ((pp >> 4) & 3u) + 1u;
		src = udiv32(24000000u * n * k, ((v >> 6) & 3u) + 1u);
		break;
	}
	}
	return src >> ((v >> 4) & 3u);
}

uint32_t clk_apb_hz(void)
{
	static const uint8_t t[4] = { 2, 2, 4, 8 };
	return udiv32(clk_ahb_hz(), t[(rd(CCU_AHB_APB) >> 8) & 3u]);
}

void clk_ensure_boot0_safe(void)
{
	/* Conservative stock boot0 clocks: CPU 408 MHz, AHB 204 MHz, APB 102 MHz, PERIPH 600 MHz */
	if (((rd(CCU_CPU_CFG) >> 16) & 3u) == 2u &&
	    (rd(CCU_PLL_CPU) & 0x8003FFFFu) == 0x80001000u &&
	    rd(CCU_AHB_APB) == 0x00012110u) {
		return;
	}
	wr(CCU_CPU_CFG, (rd(CCU_CPU_CFG) & ~0x30000u) | 0x10000u);
	wr(CCU_PLL_PERIPH, 0x80041800u);
	wr(CCU_AHB_APB, 0x00012110u);
	wr(CCU_PLL_CPU, (rd(CCU_PLL_CPU) & 0xFFFCE0CCu) | 0x80001000u);
	{
		uint32_t n = 2000000u;                          /* bounded: a PLL that never locks must not freeze the start */

		while (!(rd(CCU_PLL_CPU) & (1u << 28)) && --n)
			;
		if (!n)
			return;                                 /* stay on the 24 MHz source: slow, but alive */
	}
	wr(CCU_CPU_CFG, (rd(CCU_CPU_CFG) & ~0x30000u) | 0x20000u);
}

void clk_set_video_390m(void)
{
	/* Match stock bootloader & app: N=65 (0x40), M=4 (0x3) -> 24*65/4 = 390 MHz */
	wr(CCU_PLL_VIDEO, 0x83004003u);
	{
		uint32_t n = 2000000u;                          /* bounded; the LCD stays dark if the video PLL never locks */

		while (!(rd(CCU_PLL_VIDEO) & (1u << 28)) && --n)
			;
	}
}

int clk_set_cpu_mhz(uint32_t mhz)
{
	uint32_t n = mhz / 24u, k = 2000000u;

	if (n < 8u || n > 32u)
		return -2;
	wr(CCU_CPU_CFG, (rd(CCU_CPU_CFG) & ~0x30000u) | 0x10000u);           /* the CPU on the 24 MHz oscillator while the PLL relocks */
	wr(CCU_PLL_CPU, (rd(CCU_PLL_CPU) & 0xFFFCE0CCu) | 0x80000000u | ((n - 1u) << 8));
	while (!(rd(CCU_PLL_CPU) & (1u << 28)) && --k)
		;
	if (!k)
		return -1;
	wr(CCU_CPU_CFG, (rd(CCU_CPU_CFG) & ~0x30000u) | 0x20000u);
	return 0;
}
