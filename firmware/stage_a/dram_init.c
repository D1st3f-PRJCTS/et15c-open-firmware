/* Stage A: Stock-faithful F1C100s DRAM + Clock bring-up for FEL.
 *
 * Reproduces the exact register sequence from stock boot0 (s1a.asm 0x1768 + 0x64c):
 *   - DRAM init: 156 MHz DDR1 (312 MHz PLL_DDR), 16-bit, auto-detect rows/cols, 128-word test
 *   - Clock init: CPU 408 MHz, AHB 204 MHz, APB 102 MHz, PLL_PERIPH 600 MHz, PLL_VIDEO 198 MHz
 *   - Enables BE/FE DRAM clock gates (CCU_DRAM_GATE |= 0x05000000)
 *
 * Runs strictly in SRAM 0x8800..0x9FFF, stores status at 0xA000, never accesses SPI0/flash.
 */
#include <stdint.h>

#define rd(a)      (*(volatile uint32_t *)(a))
#define wr(a, v)   (*(volatile uint32_t *)(a) = (uint32_t)(v))

/* CCU */
#define CCU_BASE        0x01C20000u
#define CCU_PLL_CPU     (CCU_BASE + 0x000u)
#define CCU_PLL_VIDEO   (CCU_BASE + 0x010u)
#define CCU_PLL_DDR     (CCU_BASE + 0x020u)
#define CCU_PLL_PERIPH  (CCU_BASE + 0x028u)
#define CCU_CPU_CFG     (CCU_BASE + 0x050u)
#define CCU_AHB_APB     (CCU_BASE + 0x054u)
#define CCU_BUS_GATE0   (CCU_BASE + 0x060u)
#define CCU_DRAM_GATE   (CCU_BASE + 0x100u)
#define CCU_PLL_LOCK0   (CCU_BASE + 0x200u)
#define CCU_PLL_LOCK1   (CCU_BASE + 0x204u)
#define CCU_BUS_RST0    (CCU_BASE + 0x2C0u)

/* PIO / SDR pad control */
#define PIO_PB_CFG0     0x01C20824u
#define SDR_PAD_PUL     0x01C20AC0u
#define SDR_PAD_DRV     0x01C20AC4u

/* DRAMC (suniv / F1C100s) */
#define DRAMC_BASE      0x01C01000u
#define DRAMC_SCONR     (DRAMC_BASE + 0x000u)
#define DRAMC_STMG0R    (DRAMC_BASE + 0x004u)
#define DRAMC_STMG1R    (DRAMC_BASE + 0x008u)
#define DRAMC_SCTLR     (DRAMC_BASE + 0x00Cu)
#define DRAMC_SREFR     (DRAMC_BASE + 0x010u)
#define DRAMC_SDLY      (DRAMC_BASE + 0x024u)
#define DRAMC_DDLY0     (DRAMC_BASE + 0x030u)

#define DRAM_BASE_ADDR  0x80000000u
#define RESULT_ADDR     0x0000A000u

struct stage_a_result {
	uint32_t magic;       /* 'D','R','A','M' = 0x4D415244 */
	uint32_t status;      /* 1 = OK, 0xAA = running, 2 = DRAM verify failed */
	uint32_t size_mb;     /* detected DRAM size in MiB (expected 32) */
	uint32_t sdr_ddr;     /* 1 = DDR, 0 = SDR */
	uint32_t col_width;
	uint32_t row_width;
	uint32_t bwidth;
	uint32_t verify_ok;   /* 1 if 128-word + pattern test passed */
	uint32_t pll_cpu;
	uint32_t pll_ddr;
	uint32_t pll_periph;
	uint32_t cpu_cfg;
	uint32_t ahb_apb;
	uint32_t dram_sconr;
	uint32_t dram_sctlr;
	uint32_t dram_srefr;
};

struct dram_para {
	uint32_t base;
	uint32_t size;
	uint32_t clk;
	uint32_t access_mode;
	uint32_t cs_num;
	uint32_t ddr8_remap;
	uint32_t sdr_ddr;
	uint32_t bwidth;
	uint32_t col_width;
	uint32_t row_width;
	uint32_t bank_size;
	uint32_t cas;
};

static void delay_cycles(uint32_t n)
{
	volatile uint32_t i;
	for (i = 0; i < n; i++)
		__asm__ volatile("nop");
}

static uint32_t udiv32(uint32_t n, uint32_t d)
{
	uint32_t q = 0, r = 0;
	int i;
	if (!d)
		return 0;
	for (i = 31; i >= 0; i--) {
		r = (r << 1) | ((n >> i) & 1u);
		if (r >= d) {
			r -= d;
			q |= (1u << i);
		}
	}
	return q;
}

static int dram_initial(void)
{
	uint32_t time = 0xffffffu;
	wr(DRAMC_SCTLR, rd(DRAMC_SCTLR) | 0x1u);
	while ((rd(DRAMC_SCTLR) & 0x1u) && --time)
		;
	return time == 0 ? 0 : 1;
}

static int dram_delay_scan(void)
{
	uint32_t time = 0xffffffu;
	wr(DRAMC_SDLY, rd(DRAMC_SDLY) | 0x1u);
	while ((rd(DRAMC_SDLY) & 0x1u) && --time)
		;
	return time == 0 ? 0 : 1;
}

static void dram_set_autofresh_cycle(uint32_t clk)
{
	uint32_t val = 0;
	uint32_t sz = (rd(DRAMC_SCONR) >> 5) & 0x0Fu;
	if (sz == 0xCu) {
		if (clk >= 1000000u)
			val = udiv32(clk + (clk >> 3) + (clk >> 4) + (clk >> 5), 156250u);
		else
			val = (clk * 499u) >> 6;
	} else if (sz == 0xBu) {
		if (clk >= 1000000u)
			val = udiv32(clk + (clk >> 3) + (clk >> 4) + (clk >> 5), 78125u);
		else
			val = (clk * 499u) >> 5;
	}
	wr(DRAMC_SREFR, val);
}

static void dram_para_setup(const struct dram_para *para)
{
	uint32_t val = 0;
	val = (para->ddr8_remap)
	    | (0x1u << 1)
	    | ((para->bank_size >> 2) << 3)
	    | ((para->cs_num >> 1) << 4)
	    | ((para->row_width - 1u) << 5)
	    | ((para->col_width - 1u) << 9)
	    | ((para->sdr_ddr ? (para->bwidth >> 4) : (para->bwidth >> 5)) << 13)
	    | (para->access_mode << 15)
	    | (para->sdr_ddr << 16);
	wr(DRAMC_SCONR, val);
	wr(DRAMC_SCTLR, rd(DRAMC_SCTLR) | (1u << 19));
	dram_initial();
}

static uint32_t dram_check_delay(uint32_t bwidth)
{
	uint32_t i, j;
	uint32_t dsize = (bwidth == 16u) ? 4u : 2u;
	uint32_t dflag = 0;

	for (i = 0; i < dsize; i++) {
		uint32_t d = rd(DRAMC_DDLY0 + i * 4u);
		for (j = 0; j < 32u; j++) {
			if (d & 1u)
				dflag++;
			d >>= 1;
		}
	}
	return dflag;
}

static uint32_t sdr_readpipe_select(void)
{
	uint32_t value = 0, i;
	for (i = 0; i < 8u; i++) {
		wr(DRAMC_SCTLR, (rd(DRAMC_SCTLR) & (~(0x7u << 6))) | (i << 6));
		delay_cycles(4);
		/* Read/write check at DRAM_BASE_ADDR */
		{
			uint32_t k, ok = 1;
			for (k = 0; k < 32u; k++)
				wr(DRAM_BASE_ADDR + k * 4u, k);
			for (k = 0; k < 32u; k++) {
				if (rd(DRAM_BASE_ADDR + k * 4u) != k) {
					ok = 0;
					break;
				}
			}
			if (ok) {
				value = i;
				return value;
			}
		}
	}
	return value;
}

static void dram_check_type(struct dram_para *para)
{
	uint32_t i, times = 0;
	for (i = 0; i < 8u; i++) {
		wr(DRAMC_SCTLR, (rd(DRAMC_SCTLR) & (~(0x7u << 6))) | (i << 6));
		dram_delay_scan();
		if (rd(DRAMC_SDLY) & 0x30u)
			times++;
	}
	para->sdr_ddr = (times == 8u) ? 0u : 1u;
}

static void dram_scan_readpipe(struct dram_para *para)
{
	uint32_t i, rp_best = 0, rp_val = 0;
	if (para->sdr_ddr == 1u) {
		for (i = 0; i < 8u; i++) {
			uint32_t val = 0;
			wr(DRAMC_SCTLR, (rd(DRAMC_SCTLR) & (~(0x7u << 6))) | (i << 6));
			dram_delay_scan();
			if ((rd(DRAMC_SDLY) & 0x30u) == 0u)
				val = dram_check_delay(para->bwidth);
			if (val > rp_val) {
				rp_val = val;
				rp_best = i;
			}
		}
		wr(DRAMC_SCTLR, (rd(DRAMC_SCTLR) & (~(0x7u << 6))) | (rp_best << 6));
		dram_delay_scan();
	} else {
		wr(DRAMC_SCONR, rd(DRAMC_SCONR) & (~((1u << 16) | (3u << 13))));
		rp_best = sdr_readpipe_select();
		wr(DRAMC_SCTLR, (rd(DRAMC_SCTLR) & (~(0x7u << 6))) | (rp_best << 6));
	}
}

static void dram_get_size(struct dram_para *para)
{
	uint32_t i, col_flag = 10u, row_flag = 13u;
	uint32_t count = 0;
	uint32_t addr1, addr2;

	para->col_width = col_flag;
	para->row_width = row_flag;
	dram_para_setup(para);
	dram_scan_readpipe(para);

	for (i = 0; i < 32u; i++) {
		wr(DRAM_BASE_ADDR + 0x200u + i * 4u, 0x11111111u);
		wr(DRAM_BASE_ADDR + 0x600u + i * 4u, 0x22222222u);
	}
	for (i = 0; i < 32u; i++) {
		if (rd(DRAM_BASE_ADDR + 0x200u + i * 4u) == 0x22222222u)
			count++;
	}
	col_flag = (count == 32u) ? 9u : 10u;

	count = 0;
	para->col_width = col_flag;
	para->row_width = row_flag;
	dram_para_setup(para);

	addr1 = (col_flag == 10u) ? (DRAM_BASE_ADDR + 0x400000u) : (DRAM_BASE_ADDR + 0x200000u);
	addr2 = (col_flag == 10u) ? (DRAM_BASE_ADDR + 0xC00000u) : (DRAM_BASE_ADDR + 0x600000u);
	for (i = 0; i < 32u; i++) {
		wr(addr1 + i * 4u, 0x33333333u);
		wr(addr2 + i * 4u, 0x44444444u);
	}
	for (i = 0; i < 32u; i++) {
		if (rd(addr1 + i * 4u) == 0x44444444u)
			count++;
	}
	row_flag = (count == 32u) ? 12u : 13u;

	para->col_width = col_flag;
	para->row_width = row_flag;
	if (row_flag != 13u)
		para->size = 16u;
	else if (col_flag == 10u)
		para->size = 64u;
	else
		para->size = 32u;

	dram_set_autofresh_cycle(para->clk);
	para->access_mode = 0u;
	dram_para_setup(para);
}

static uint32_t stock_dram_init(struct dram_para *para)
{
	uint32_t i, val;

	wr(PIO_PB_CFG0, rd(PIO_PB_CFG0) | 0x7000u);
	delay_cycles(300u);

	if ((para->cas >> 3) & 1u)
		wr(SDR_PAD_DRV, rd(SDR_PAD_DRV) | 0x00C00000u);
	if (para->clk >= 144u && para->clk <= 180u)
		wr(SDR_PAD_PUL, 0x00000AAAu);
	if (para->clk >= 180u)
		wr(SDR_PAD_PUL, 0x00000FFFu);

	if (para->clk <= 96u)
		val = ((udiv32(para->clk * 2u, 12u) - 1u) << 8) | (1u << 0) | (1u << 31);
	else
		val = ((udiv32(para->clk * 2u, 24u) - 1u) << 8) | (1u << 31);

	/* Stock boot0 checks upper nibble of cas byte for SSC/sigma-delta */
	if (para->cas & 0x10u)
		wr(0x01C20290u, 0xD1303333u);
	else if (para->cas & 0x20u)
		wr(0x01C20290u, 0xCCE06666u);
	else if (para->cas & 0x40u)
		wr(0x01C20290u, 0xC8909999u);
	else if (para->cas & 0x80u)
		wr(0x01C20290u, 0xC440CCCCu);
	if (para->cas & 0xF0u)
		val |= (1u << 24);

	wr(CCU_PLL_DDR, val);
	wr(CCU_PLL_DDR, rd(CCU_PLL_DDR) | (1u << 20));
	while (!(rd(CCU_PLL_DDR) & (1u << 28)))
		;
	delay_cycles(300u);

	wr(CCU_BUS_GATE0, rd(CCU_BUS_GATE0) | (1u << 14));
	wr(CCU_BUS_RST0, rd(CCU_BUS_RST0) & ~(1u << 14));
	delay_cycles(20u);
	wr(CCU_BUS_RST0, rd(CCU_BUS_RST0) | (1u << 14));

	if (para->sdr_ddr == 1u)
		wr(SDR_PAD_DRV, rd(SDR_PAD_DRV) | (1u << 16));
	else
		wr(SDR_PAD_DRV, rd(SDR_PAD_DRV) & ~(1u << 16));

	wr(DRAMC_STMG0R, 0xB7CEEDC2u);
	wr(DRAMC_STMG1R, 0x00A70008u);
	dram_para_setup(para);
	dram_check_type(para);

	if (para->sdr_ddr == 1u)
		wr(SDR_PAD_DRV, rd(SDR_PAD_DRV) | (1u << 16));
	else
		wr(SDR_PAD_DRV, rd(SDR_PAD_DRV) & ~(1u << 16));

	dram_set_autofresh_cycle(para->clk);
	dram_scan_readpipe(para);
	dram_get_size(para);

	for (i = 0; i < 128u; i++)
		wr(para->base + i * 4u, para->base + i * 4u);
	for (i = 0; i < 128u; i++) {
		if (rd(para->base + i * 4u) != (para->base + i * 4u))
			return 0u;
	}
	return 1u;
}

static void stock_clock_init_408m(void)
{
	/* Match s1a.asm 0x64c(408000000): PLL_CPU 408 MHz, AHB 204 MHz, APB 102 MHz */
	wr(CCU_PLL_LOCK0, 0x1FFu);
	wr(CCU_PLL_LOCK1, 0x1FFu);

	/* Temporarily switch CPU clock source to OSC24M */
	wr(CCU_CPU_CFG, (rd(CCU_CPU_CFG) & ~0x30000u) | 0x10000u);
	delay_cycles(300u);

	wr(CCU_PLL_VIDEO, 0x81004107u);
	delay_cycles(300u);

	wr(CCU_PLL_PERIPH, 0x80041800u);   /* 600 MHz */
	delay_cycles(300u);

	wr(CCU_AHB_APB, 0x00012110u);      /* AHB = CPU/2, APB = AHB/2 */
	delay_cycles(300u);

	wr(CCU_PLL_DDR, rd(CCU_PLL_DDR) | 0x80100000u);
	delay_cycles(300u);

	wr(CCU_DRAM_GATE, rd(CCU_DRAM_GATE) | 0x05000000u);   /* DEBE + DEFE DRAM clock */
	delay_cycles(300u);

	/* PLL_CPU = 24M * 17 = 408 MHz -> N=16 (0x10<<8), K=1 (0), M=1 (0) */
	wr(CCU_PLL_CPU, (rd(CCU_PLL_CPU) & 0xFFFCE0CCu) | 0x80001000u);
	while (!(rd(CCU_PLL_CPU) & (1u << 28)))
		;

	/* Switch CPU clock source to PLL_CPU */
	wr(CCU_CPU_CFG, (rd(CCU_CPU_CFG) & ~0x30000u) | 0x20000u);
	delay_cycles(300u);
}

void dram_stage_main(void)
{
	volatile struct stage_a_result *res = (volatile struct stage_a_result *)RESULT_ADDR;
	struct dram_para para = {
		.base = DRAM_BASE_ADDR,
		.size = 0u,
		.clk = 156u,
		.access_mode = 1u,
		.cs_num = 1u,
		.ddr8_remap = 0u,
		.sdr_ddr = 1u,
		.bwidth = 16u,
		.col_width = 10u,
		.row_width = 13u,
		.bank_size = 4u,
		.cas = 3u,
	};

	res->magic = 0x4D415244u; /* "DRAM" */
	res->status = 0xAAu;

	uint32_t ok = stock_dram_init(&para);
	stock_clock_init_408m();

	/* Secondary check at 0x80080000 (where m1 will be loaded) */
	if (ok) {
		wr(0x80080000u, 0xCAFEBABEu);
		wr(0x80080004u, 0x55AA1234u);
		if (rd(0x80080000u) != 0xCAFEBABEu || rd(0x80080004u) != 0x55AA1234u)
			ok = 0u;
	}

	res->size_mb = para.size;
	res->sdr_ddr = para.sdr_ddr;
	res->col_width = para.col_width;
	res->row_width = para.row_width;
	res->bwidth = para.bwidth;
	res->verify_ok = ok;
	res->pll_cpu = rd(CCU_PLL_CPU);
	res->pll_ddr = rd(CCU_PLL_DDR);
	res->pll_periph = rd(CCU_PLL_PERIPH);
	res->cpu_cfg = rd(CCU_CPU_CFG);
	res->ahb_apb = rd(CCU_AHB_APB);
	res->dram_sconr = rd(DRAMC_SCONR);
	res->dram_sctlr = rd(DRAMC_SCTLR);
	res->dram_srefr = rd(DRAMC_SREFR);
	res->status = ok ? 1u : 2u;
}
