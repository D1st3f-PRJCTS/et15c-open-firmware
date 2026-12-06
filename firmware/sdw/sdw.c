/* sdw.c - FEL SD writer: brings up the F1C100s SD controller SMHC0 (card on PF0-PF5), initialises
 * the card and performs one parameter-block command (info / read / write+verify) in PIO mode
 * (no DMA, no IRQ), then returns to FEL (start.S). Run after Stage A (DRAM up).
 *
 * Where each fact comes from:
 *  - SMHC0 base 0x01C0F000 (suniv-f1c100s.dtsi mmc0: reg = <0x01c0f000>, "allwinner,sun7i-a20-mmc"
 *    fallback => A10/A20 register layout, Linux drivers/mmc/host/sunxi-mmc.c, u-boot
 *    drivers/mmc/sunxi_mmc.c). The layout, the CMD register bits, the RINT/STAR bits and the PIO
 *    FIFO address were additionally cross-checked against the stock application's own SD driver
 *    (analysis/hwspec/app.asm: command routine 0x800DE8BC, PIO FIFO routine 0x800D44C8, clock
 *    update 0x800D47F4, init 0x8008831C): FIFO = base + 0x200 (NOT 0x100), CMD flags
 *    0x80000000 start | 0x8000 init-seq | 0x2200 data (wait-pre-over + data-expect) | 0x400 write
 *    | 0x1000 auto-stop, RINT bit2 = command done, bit3 = data over, bit14 = auto-command done,
 *    error mask 0xBEC2-like, STAR bit2 = FIFO empty, bit3 = FIFO full, GCTL bit31 = FIFO by AHB.
 *  - pins: pinctrl-suniv-f1c100s.c: PF0 D1, PF1 D0, PF2 CLK, PF3 CMD, PF4 D3, PF5 D2, all function 2
 *    ("mmc0"); stock app: function 2, pull-up (0x8008831C).
 *  - CCU: ccu-suniv-f1c100s.c: bus gate 0x060 bit 8, bus reset 0x2C0 bit 8, module clock 0x088:
 *    M [3:0] (div M+1), P [17:16] (div 2^P), mux [25:24] (0 = OSC24M), sample phase [22:20],
 *    output phase [10:8], gate bit 31. Stock values: 400 kHz = 0x8002000E, 12 MHz = 0x80500001.
 *  - Linux sunxi-mmc.c sequences used here: clock change = CKCR clock off + "update clock"
 *    command (START | UPCLK_ONLY | WAIT_PRE_OVER = 0x80202000), new CCU rate, clock on + update;
 *    R2 response words come in RESP3..RESP0 order (RESP3 = bits 127:96).
 *  - SD protocol: CMD0, CMD8 (0x1AA), ACMD41 loop, CMD2, CMD3, CMD9, CMD7, CMD16, CMD17/18,
 *    CMD24/25, CMD13 (SD Physical Layer spec).
 * Never touched: SPI0, USB, INTC, CP15. All waits are bounded by Timer2 and by the exe budget.
 */
#include <stdint.h>
#include "sdw.h"

typedef uint32_t u32;
typedef uint8_t u8;

#define rd(a)    (*(volatile u32 *)(uintptr_t)(a))
#define wr(a, v) (*(volatile u32 *)(uintptr_t)(a) = (u32)(v))

#define CCU_BASE       0x01C20000u
#define CCU_BUS_GATE0  (CCU_BASE + 0x060u)
#define CCU_SMHC0_CLK  (CCU_BASE + 0x088u)
#define CCU_BUS_RST0   (CCU_BASE + 0x2C0u)
#define SMHC_GATE_BIT  (1u << 8)

#define PIO_BASE       0x01C20800u
#define PORT_F         5u
#define PORT_REG(p)    (PIO_BASE + (p) * 0x24u)

#define TMR2_CTRL      0x01C20C30u
#define TMR2_INTV      0x01C20C34u
#define TMR2_CUR       0x01C20C38u

#define SD_BASE   0x01C0F000u
#define SD_GCTL   (SD_BASE + 0x00u)
#define SD_CKCR   (SD_BASE + 0x04u)
#define SD_TMOR   (SD_BASE + 0x08u)
#define SD_BWDR   (SD_BASE + 0x0Cu)
#define SD_BKSR   (SD_BASE + 0x10u)
#define SD_BYCR   (SD_BASE + 0x14u)
#define SD_CMDR   (SD_BASE + 0x18u)
#define SD_CAGR   (SD_BASE + 0x1Cu)
#define SD_RESP0  (SD_BASE + 0x20u)
#define SD_IMKR   (SD_BASE + 0x30u)
#define SD_RISR   (SD_BASE + 0x38u)
#define SD_STAR   (SD_BASE + 0x3Cu)
#define SD_FIFO   (SD_BASE + 0x200u)

#define GCTL_RESET_ALL   0x7u            /* soft reset | FIFO reset | DMA reset (self-clearing) */
#define GCTL_FIFO_RESET  0x2u
#define GCTL_AHB_ACCESS  (1u << 31)
#define CKCR_CLK_ON      (1u << 16)
#define CKCR_LOW_POWER   (1u << 17)

#define CMD_START        (1u << 31)
#define CMD_UPCLK_ONLY   (1u << 21)
#define CMD_WAIT_PRE     (1u << 13)
#define CMD_INIT_SEQ     (1u << 15)
#define CMD_AUTO_STOP    (1u << 12)
#define CMD_WRITE        (1u << 10)
#define CMD_DATA         (1u << 9)
#define CMD_CRC          (1u << 8)
#define CMD_LONG         (1u << 7)
#define CMD_RESP         (1u << 6)

#define R_NONE   0u
#define R_R1     (CMD_RESP | CMD_CRC)
#define R_R2     (CMD_RESP | CMD_LONG | CMD_CRC)
#define R_R3     (CMD_RESP)

#define RI_RESP_ERR  (1u << 1)
#define RI_CMD_DONE  (1u << 2)
#define RI_DATA_OVER (1u << 3)
#define RI_RESP_CRC  (1u << 6)
#define RI_DATA_CRC  (1u << 7)
#define RI_RESP_TMO  (1u << 8)
#define RI_DATA_TMO  (1u << 9)
#define RI_FIFO_ERR  (1u << 11)
#define RI_HW_LOCK   (1u << 12)
#define RI_START_ERR (1u << 13)
#define RI_AUTO_DONE (1u << 14)
#define RI_END_ERR   (1u << 15)
#define RI_ERRORS    (RI_RESP_ERR | RI_RESP_CRC | RI_DATA_CRC | RI_RESP_TMO | RI_DATA_TMO | RI_FIFO_ERR | \
                      RI_HW_LOCK | RI_START_ERR | RI_END_ERR)

#define ST_FIFO_EMPTY (1u << 2)
#define ST_FIFO_FULL  (1u << 3)
#define ST_DATA_BUSY  (1u << 9)

#define TICKS_US 24u

static struct sdw_status *const S = (struct sdw_status *)(uintptr_t)SDW_STATUS_ADDR;
static const struct sdw_params *const P = (const struct sdw_params *)(uintptr_t)SDW_PARAM_ADDR;

static u32 g_t0, g_deadline;             /* ticks since entry */
static u32 g_tmr_ctrl, g_tmr_intv;
static u32 g_ccs;

/* ------------------------------------------------------------------ time */
static u32 t_now(void)
{
	return g_t0 - rd(TMR2_CUR);
}

/* Timer2 counts down from INTV = 0xFFFFFFFF. A CUR sample taken before the reload has really
 * taken effect (stale value) made t_now() = g_t0 - CUR wrap to ~2^32 ticks (= 178927 ms) and
 * every wait expire at once ("controller reset timeout", device run). So: only accept g_t0 from
 * two consecutive reads that are near the reload value and strictly decreasing. */
static int timer_start(void)
{
	u32 i, a, b;
	g_tmr_ctrl = rd(TMR2_CTRL);
	g_tmr_intv = rd(TMR2_INTV);
	wr(TMR2_CTRL, 0u);
	wr(TMR2_INTV, 0xFFFFFFFFu);
	wr(TMR2_CTRL, (1u << 2) | (1u << 1));
	for (i = 0; i < 100000u && (rd(TMR2_CTRL) & 2u); i++)
		;
	wr(TMR2_CTRL, (1u << 2) | 1u);
	for (i = 0; i < 200000u; i++) {
		a = rd(TMR2_CUR);
		b = rd(TMR2_CUR);
		if (a > 0xF0000000u && b < a && (a - b) < 0x1000u) {
			g_t0 = b;
			return 1;
		}
	}
	return 0;
}

static void timer_restore(void)
{
	wr(TMR2_CTRL, 0u);
	wr(TMR2_INTV, g_tmr_intv);
	wr(TMR2_CTRL, g_tmr_ctrl & ~1u);
	if (g_tmr_ctrl & 1u)
		wr(TMR2_CTRL, g_tmr_ctrl);
}

static void udelay(u32 us)
{
	u32 t = t_now(), n = us * TICKS_US, guard = 400000u;
	while ((t_now() - t) < n && --guard)
		;
}

/* 1 while time is left for a wait of "ms" (also bounded by the exe budget) */
static int within(u32 t_start, u32 ms)
{
	u32 now = t_now();
	return (now - t_start) < ms * 24000u && now < g_deadline;
}

/* ------------------------------------------------------------------ log */
static void step(u32 stage, u32 val)
{
	S->stage = stage;
	if (stage < ST_COUNT)
		S->step[stage] = val;
}

static u32 err(u32 type, u32 rint)
{
	return type | (rint << 8);
}

/* ------------------------------------------------------------------ controller */
static void pio_f_func2(void)
{
	u32 pin;
	for (pin = 0; pin < 6u; pin++) {
		u32 a = PORT_REG(PORT_F) + 0x00u;                 /* CFG0: 4 bit/pin */
		u32 sh = pin * 4u;
		wr(a, (rd(a) & ~(0xFu << sh)) | (2u << sh));
		a = PORT_REG(PORT_F) + 0x1Cu;                     /* PULL0: 2 bit/pin, 1 = up */
		sh = pin * 2u;
		wr(a, (rd(a) & ~(3u << sh)) | (1u << sh));
	}
}

static u32 ctl_reset(void)
{
	u32 t = t_now();
	wr(SD_GCTL, GCTL_RESET_ALL);
	while (rd(SD_GCTL) & GCTL_RESET_ALL) {
		if (!within(t, 20u))
			return err(E_RESET, 0);
	}
	return 0;
}

/* "update clock" command: latches CKCR into the card clock domain (Linux sunxi_mmc_oclk_onoff) */
static u32 update_clock(void)
{
	u32 t = t_now();
	wr(SD_RISR, 0xFFFFFFFFu);
	wr(SD_CMDR, CMD_START | CMD_UPCLK_ONLY | CMD_WAIT_PRE);
	while (rd(SD_CMDR) & CMD_START) {
		if (!within(t, 200u))
			return err(E_TIMEOUT, rd(SD_RISR));
	}
	wr(SD_RISR, 0xFFFFFFFFu);
	return 0;
}

static u32 set_card_clock(u32 ccu_val)
{
	u32 r;
	wr(SD_CKCR, rd(SD_CKCR) & ~CKCR_CLK_ON);
	r = update_clock();
	if (r)
		return r;
	wr(CCU_SMHC0_CLK, ccu_val);
	udelay(100);
	wr(SD_CKCR, rd(SD_CKCR) | CKCR_CLK_ON | CKCR_LOW_POWER);
	return update_clock();
}

static void log_cmd(u32 idx, u32 flags, u32 arg, u32 resp0, u32 rint)
{
	u32 k = S->cmdlog_n++ & 15u;
	S->cmdlog[k][0] = idx | (flags << 8);
	S->cmdlog[k][1] = arg;
	S->cmdlog[k][2] = resp0;
	S->cmdlog[k][3] = rint;
}

/* One command. resp[4] filled for responses (R2: resp[0] = bits 127:96). busy: wait for the
 * card's DAT0 busy to end (R1b). Returns 0 or err(). */
static u32 sd_cmd(u32 idx, u32 arg, u32 flags, u32 *resp, int busy)
{
	u32 t = t_now(), rint;

	wr(SD_RISR, 0xFFFFFFFFu);
	wr(SD_CAGR, arg);
	wr(SD_CMDR, CMD_START | flags | idx);
	do {
		rint = rd(SD_RISR);
		if (rint & (RI_CMD_DONE | RI_ERRORS))
			break;
	} while (within(t, 300u));
	S->last_rint = rint;
	if (!(rint & (RI_CMD_DONE | RI_ERRORS))) {
		log_cmd(idx, flags >> 6, arg, 0, rint);
		return err(t_now() >= g_deadline ? E_BUDGET : E_TIMEOUT, rint);
	}
	if (resp && (flags & CMD_RESP)) {
		if (flags & CMD_LONG) {
			resp[0] = rd(SD_RESP0 + 12u);
			resp[1] = rd(SD_RESP0 + 8u);
			resp[2] = rd(SD_RESP0 + 4u);
			resp[3] = rd(SD_RESP0);
		} else {
			resp[0] = rd(SD_RESP0);
			resp[1] = resp[2] = resp[3] = 0;
		}
		S->last_resp0 = resp[0];
	}
	log_cmd(idx, flags >> 6, arg, rd(SD_RESP0), rint);
	if (rint & RI_ERRORS)
		return err(E_RINT, rint);
	wr(SD_RISR, rint & ~RI_DATA_OVER);
	if (busy) {
		t = t_now();
		while (rd(SD_STAR) & ST_DATA_BUSY) {
			if (!within(t, 1500u))
				return err(E_BUSY, rd(SD_STAR));
		}
	}
	return 0;
}

static u32 app_cmd(u32 rca, u32 idx, u32 arg, u32 flags, u32 *resp)
{
	u32 r = sd_cmd(55u, rca << 16, R_R1, resp, 0);
	if (r)
		return r;
	return sd_cmd(idx, arg, flags, resp, 0);
}

/* ------------------------------------------------------------------ card init */
static u32 card_init(void)
{
	u32 r, resp[4], t;
	int v2 = 0;

	step(ST_PINS, 0xFFFFFFFFu);
	pio_f_func2();
	step(ST_PINS, 0);

	step(ST_RESET, 0xFFFFFFFFu);
	wr(CCU_BUS_GATE0, rd(CCU_BUS_GATE0) | SMHC_GATE_BIT);
	wr(CCU_BUS_RST0, rd(CCU_BUS_RST0) & ~SMHC_GATE_BIT);
	udelay(100);
	wr(CCU_BUS_RST0, rd(CCU_BUS_RST0) | SMHC_GATE_BIT);
	udelay(100);
	/* module clock: OSC24M / 4 / 15 = 400 kHz, as the stock app (0x8002000E) */
	wr(CCU_SMHC0_CLK, 0x8002000Eu);
	udelay(100);
	r = ctl_reset();
	if (r) {
		step(ST_RESET, r);
		return r;
	}
	wr(SD_GCTL, 0u);                          /* no card-detect debounce, no DMA, no AHB access yet */
	wr(SD_IMKR, 0u);                          /* polled */
	wr(SD_TMOR, 0xFFFFFFFFu);                 /* data timeout max, response timeout 0xFF */
	wr(SD_BWDR, 0u);                          /* 1-bit bus */
	wr(SD_BKSR, 512u);
	step(ST_RESET, 0);

	step(ST_CLK400, 0xFFFFFFFFu);
	wr(SD_CKCR, CKCR_CLK_ON | CKCR_LOW_POWER);
	step(ST_CLK400, 0);

	step(ST_UPCLK, 0xFFFFFFFFu);
	r = update_clock();
	step(ST_UPCLK, r);
	if (r)
		return r;

	step(ST_CMD0, 0xFFFFFFFFu);
	r = sd_cmd(0u, 0u, CMD_INIT_SEQ, 0, 0);
	step(ST_CMD0, r);
	if (r)
		return r;
	udelay(2000);

	step(ST_CMD8, 0xFFFFFFFFu);
	r = sd_cmd(8u, 0x1AAu, R_R1, resp, 0);
	if (!r && (resp[0] & 0xFFFu) == 0x1AAu)
		v2 = 1;
	else if (r && (r >> 8) & RI_RESP_TMO)
		v2 = 0;                           /* v1 card / MMC: no answer to CMD8 */
	else if (!r)
		r = err(E_CARD, resp[0]);
	step(ST_CMD8, (r && !((r >> 8) & RI_RESP_TMO)) ? r : 0);
	if (r && !((r >> 8) & RI_RESP_TMO))
		return r;

	step(ST_ACMD41, 0xFFFFFFFFu);
	t = t_now();
	for (;;) {
		r = app_cmd(0u, 41u, (v2 ? (1u << 30) : 0u) | 0x00FF8000u, R_R3, resp);
		if (r)
			break;
		if (resp[0] & 0x80000000u) {
			S->ocr = resp[0];
			g_ccs = (resp[0] >> 30) & 1u;
			S->ccs = g_ccs;
			break;
		}
		if (!within(t, 1500u)) {
			r = err(E_CARD, resp[0]);
			break;
		}
		udelay(5000);
	}
	step(ST_ACMD41, r);
	if (r)
		return r;

	step(ST_CMD2, 0xFFFFFFFFu);
	r = sd_cmd(2u, 0u, R_R2, resp, 0);
	if (!r) {
		S->cid[0] = resp[0]; S->cid[1] = resp[1]; S->cid[2] = resp[2]; S->cid[3] = resp[3];
	}
	step(ST_CMD2, r);
	if (r)
		return r;

	step(ST_CMD3, 0xFFFFFFFFu);
	r = sd_cmd(3u, 0u, R_R1, resp, 0);
	if (!r)
		S->rca = resp[0] >> 16;
	step(ST_CMD3, r);
	if (r)
		return r;

	step(ST_CMD9, 0xFFFFFFFFu);
	r = sd_cmd(9u, S->rca << 16, R_R2, resp, 0);
	if (!r) {
		S->csd[0] = resp[0]; S->csd[1] = resp[1]; S->csd[2] = resp[2]; S->csd[3] = resp[3];
		if ((resp[0] >> 30) == 1u) {      /* CSD v2: (C_SIZE + 1) * 512 KiB */
			u32 c_size = ((resp[1] & 0x3Fu) << 16) | (resp[2] >> 16);
			S->cap_blocks = (c_size + 1u) << 10;
		} else {                          /* CSD v1 */
			u32 c_size = ((resp[1] & 0x3FFu) << 2) | (resp[2] >> 30);
			u32 mult = (resp[2] >> 15) & 7u, bl = (resp[1] >> 16) & 0xFu;
			S->cap_blocks = ((c_size + 1u) << (mult + 2u)) << bl >> 9;
		}
	}
	step(ST_CMD9, r);
	if (r)
		return r;

	step(ST_CMD7, 0xFFFFFFFFu);
	r = sd_cmd(7u, S->rca << 16, R_R1, resp, 1);
	step(ST_CMD7, r);
	if (r)
		return r;

	step(ST_CMD16, 0xFFFFFFFFu);
	r = sd_cmd(16u, 512u, R_R1, resp, 0);
	step(ST_CMD16, r);
	if (r)
		return r;

	step(ST_CLKUP, 0xFFFFFFFFu);
	/* 12 MHz = OSC24M / 2, sample phase 5 (stock: 0x80500001); SLOW flag keeps 400 kHz */
	r = (P->flags & SDW_F_SLOW) ? 0 : set_card_clock(0x80500001u);
	step(ST_CLKUP, r);
	return r;
}

/* ------------------------------------------------------------------ data */
static u32 data_fail(u32 e)
{
	u32 resp[4];
	(void)ctl_reset();
	wr(SD_GCTL, 0u);
	wr(SD_CKCR, CKCR_CLK_ON | CKCR_LOW_POWER);
	(void)update_clock();
	(void)sd_cmd(12u, 0u, R_R1, resp, 1);      /* leave the data state if the card is still in it */
	return e;
}

static u32 wait_rint(u32 mask, u32 ms)
{
	u32 t = t_now(), rint;
	do {
		rint = rd(SD_RISR);
		if (rint & RI_ERRORS)
			return err(E_DATA, rint);
		if ((rint & mask) == mask)
			return 0;
	} while (within(t, ms));
	return err(t_now() >= g_deadline ? E_BUDGET : E_TIMEOUT, rint);
}

static u32 xfer(int write, u32 lba, u32 n, u32 *buf)
{
	u32 resp[4], r, words = n * 128u, i, t, flags, idx, arg;

	/* PIO: FIFO accessed by the AHB bus (GCTL bit 31, as the stock app, 0x800D44C8), FIFO flushed */
	wr(SD_GCTL, GCTL_AHB_ACCESS | GCTL_FIFO_RESET);
	t = t_now();
	while (rd(SD_GCTL) & GCTL_FIFO_RESET)
		if (!within(t, 20u))
			return err(E_RESET, 0);
	wr(SD_BKSR, 512u);
	wr(SD_BYCR, n * 512u);
	arg = g_ccs ? lba : lba << 9;
	if (write)
		idx = (n > 1u) ? 25u : 24u;
	else
		idx = (n > 1u) ? 18u : 17u;
	flags = R_R1 | CMD_DATA | CMD_WAIT_PRE | (write ? CMD_WRITE : 0u) | ((n > 1u) ? CMD_AUTO_STOP : 0u);
	r = sd_cmd(idx, arg, flags, resp, 0);
	if (r)
		return data_fail(r);

	if (!write) {
		for (i = 0; i < words; i++) {
			t = t_now();
			while (rd(SD_STAR) & ST_FIFO_EMPTY) {
				u32 rint = rd(SD_RISR);
				if (rint & RI_ERRORS)
					return data_fail(err(E_DATA, rint));
				if (!within(t, 500u))
					return data_fail(err(t_now() >= g_deadline ? E_BUDGET : E_TIMEOUT, rint));
			}
			buf[i] = rd(SD_FIFO);
			if ((i & 127u) == 127u)
				S->blocks_done = (i >> 7) + 1u;
		}
	} else {
		for (i = 0; i < words; i++) {
			t = t_now();
			while (rd(SD_STAR) & ST_FIFO_FULL) {
				u32 rint = rd(SD_RISR);
				if (rint & RI_ERRORS)
					return data_fail(err(E_DATA, rint));
				if (!within(t, 500u))
					return data_fail(err(t_now() >= g_deadline ? E_BUDGET : E_TIMEOUT, rint));
			}
			wr(SD_FIFO, buf[i]);
		}
	}
	r = wait_rint(RI_DATA_OVER, 1000u);
	if (!r && n > 1u)
		r = wait_rint(RI_AUTO_DONE, 500u);
	S->last_rint = rd(SD_RISR);
	if (r)
		return data_fail(r);
	wr(SD_RISR, 0xFFFFFFFFu);
	if (write) {
		/* programming: DAT0 busy, then CMD13 until READY_FOR_DATA (bit 8) and state != prg (7) */
		step(ST_PROG, 0xFFFFFFFFu);
		t = t_now();
		for (;;) {
			r = sd_cmd(13u, S->rca << 16, R_R1, resp, 0);
			if (r)
				return err(E_BUSY, r);
			if ((resp[0] & (1u << 8)) && ((resp[0] >> 9) & 0xFu) != 7u)
				break;
			if (!within(t, 2500u))
				return err(t_now() >= g_deadline ? E_BUDGET : E_BUSY, resp[0]);
			udelay(500);
		}
		step(ST_PROG, 0);
	}
	S->blocks_done = n;
	return 0;
}

/* ------------------------------------------------------------------ main */
void sdw_main(void)
{
	u32 i, r = 0, n, budget;
	u32 *a, *b;

	for (i = 0; i < sizeof(*S) / 4u; i++)
		((volatile u32 *)S)[i] = 0;
	S->magic = SDW_STATUS_MAGIC;
	S->version = SDW_VERSION;
	for (i = 0; i < 24u; i++)
		S->step[i] = 0xFFFFFFFFu;
	S->result = 0xFFFFFFFFu;

#define BUF_OK(x, nb) (!((x) & 3u) && (x) >= 0x80200000u && (x) + (nb) * 512u <= 0x81E00000u)
	if (P->magic != SDW_PARAM_MAGIC || P->op > SDW_OP_WRITE || P->nblocks > SDW_MAX_BLOCKS ||
	    (P->op != SDW_OP_INFO && (P->nblocks == 0u || !BUF_OK(P->buf_a, P->nblocks))) ||
	    (P->op == SDW_OP_WRITE && (P->confirm != SDW_WRITE_CONFIRM || !BUF_OK(P->buf_b, P->nblocks)))) {
		S->result = E_PARAMS;
		S->done_magic = SDW_STATUS_MAGIC;
		return;
	}
	S->op = P->op;
	S->lba = P->lba;
	S->nblocks = P->nblocks;
	budget = P->budget_ms ? P->budget_ms : SDW_BUDGET_DEF;
	if (budget > SDW_BUDGET_MAX)
		budget = SDW_BUDGET_MAX;

	step(ST_TIMER, 0xFFFFFFFFu);
	if (!timer_start()) {
		step(ST_TIMER, err(E_TIMEOUT, 0));
		S->result = (ST_TIMER << 24) | E_TIMEOUT;
		timer_restore();
		S->done_magic = SDW_STATUS_MAGIC;
		return;
	}
	step(ST_TIMER, 0);
	g_deadline = budget * 24000u;

	r = card_init();
	if (r) {
		S->result = (S->stage << 24) | (r & 0xFFu);
		goto out;
	}

	a = (u32 *)(uintptr_t)P->buf_a;
	b = (u32 *)(uintptr_t)P->buf_b;
	n = P->nblocks;
	if (P->op == SDW_OP_READ) {
		step(ST_DATA, 0xFFFFFFFFu);
		r = xfer(0, P->lba, n, a);
		step(ST_DATA, r);
	} else if (P->op == SDW_OP_WRITE) {
		step(ST_DATA, 0xFFFFFFFFu);
		r = xfer(1, P->lba, n, a);
		step(ST_DATA, r);
		if (!r) {
			step(ST_READBACK, 0xFFFFFFFFu);
			r = xfer(0, P->lba, n, b);
			step(ST_READBACK, r);
		}
		if (!r) {
			u32 mism = 0, first = 0xFFFFFFFFu;
			step(ST_COMPARE, 0xFFFFFFFFu);
			for (i = 0; i < n * 128u; i++) {
				if (a[i] != b[i]) {
					if (!mism)
						first = i * 4u;
					mism++;
				}
			}
			S->mismatches = mism;
			S->first_mismatch = first;
			r = mism ? err(E_DATA, 0) : 0;
			step(ST_COMPARE, r);
		}
	}
	if (r)
		S->result = (S->stage << 24) | (r & 0xFFu);
	else
		S->result = 0;
out:
	S->last_star = rd(SD_STAR);
	S->elapsed_us = t_now() / TICKS_US;
	wr(SD_IMKR, 0u);
	timer_restore();
	S->done_magic = SDW_STATUS_MAGIC;
}
