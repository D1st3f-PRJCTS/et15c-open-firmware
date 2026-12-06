/* dbg_i2c.c - OP_TWI (hardware TWI0) and OP_BB (GPIO bit-bang) on PE11 = SCL, PE12 = SDA.
 *
 * TWI0 register semantics (all cross-checked, see fw/AUDIT_TWI.md §2 for the full table):
 *  - offsets ADDR 0, XADDR 4, DATA 8, CNTR 0xC, STAT 0x10, CCR 0x14, SRST 0x18, EFR 0x1C,
 *    LCR 0x20: Linux i2c-mv64xxx.c mv64xxx_i2c_regs_sun4i + xboot mach-f1c100s i2c-f1c100s.c.
 *  - CNTR: INT_EN 7, BUS_EN 6, M_STA 5, M_STP 4, INT_FLAG 3, A_ACK 2 (i2c-mv64xxx.c).
 *  - INT_FLAG clear: F1C200s manual, stock app (CNTR &= ~8) and xboot write 0; Linux treats
 *    the "allwinner,sun6i-a31-i2c" compatible (which suniv-f1c100s.dtsi uses) as
 *    irq_clear_inverted = write 1. Both are selectable (flag TWI_F_IFLG_W1); default write 0.
 *  - M_STA self-clears once the START is on the bus and cannot be cancelled by writing 0;
 *    a START that never happens therefore stays pending -> we soft-reset the block after a
 *    START timeout (AUDIT_TWI.md F1) unless TWI_F_NO_ABORT.
 *  - CCR: CLK_M bits 6:3, CLK_N bits 2:0, F = APB / (10 * (M+1) * 2^N)
 *    (Linux mv64xxx_calc_freq with clk_n_base_0 for sun6i-a31, xboot f1c100s_i2c_set_rate).
 *  - LCR: bit0 SDA_CTL_EN, bit1 SDA_CTL, bit2 SCL_CTL_EN, bit3 SCL_CTL, bit4 SDA_STATE,
 *    bit5 SCL_STATE (F1C200s manual TWI_LCR; reset value 0x3A, i.e. 0x0A + both lines high).
 */
#include "mon.h"

#define C_ACK  (1u << 2)
#define C_INT  (1u << 3)
#define C_STP  (1u << 4)
#define C_STA  (1u << 5)
#define C_EN   (1u << 6)

/* OP_TWI a0 flags */
#define TWI_F_SKIP_INIT  (1u << 0)
#define TWI_F_LCR_TEST   (1u << 1)
#define TWI_F_PROBE      (1u << 2)
#define TWI_F_SCAN       (1u << 3)
#define TWI_F_SCRIPT     (1u << 4)
#define TWI_F_IFLG_W1    (1u << 5)
#define TWI_F_START_ONE  (1u << 6)
#define TWI_F_NO_STOPINI (1u << 7)
#define TWI_F_NO_ABORT   (1u << 8)
#define TWI_F_KEEP_PINS  (1u << 9)

/* OP_BB a0 flags */
#define BB_F_RECOVER     (1u << 0)
#define BB_F_SCAN        (1u << 1)
#define BB_F_SCRIPT      (1u << 2)
#define BB_F_PULL_OFF    (1u << 3)
#define BB_F_KEEP_PINS   (1u << 4)

/* R_XFER status */
#define XS_OK          0u
#define XS_ADDR_NACK   1u
#define XS_DATA_NACK   2u
#define XS_BUS_BUSY    3u   /* SDA low before START: bus not free */
#define XS_SCL_STUCK   4u   /* SCL held low longer than the stretch timeout */
#define XS_START_FAIL  5u   /* hw: M_STA never cleared */
#define XS_TIMEOUT     6u   /* hw: INT_FLAG never set */
#define XS_MISMATCH    7u   /* bb: SDA read 0 while we released it -> someone else drives it */
#define XS_HW_STAT     8u   /* hw: unexpected STAT code */

struct xres {
	u8 status, n_done, hw_start, hw_addr;
	u32 nack_mask, stretch_us;
};

/* ================================================================== hardware TWI0 */
static struct {
	u32 w1, single, abort, ccr, log, lcr_fail;
} tw;

static void tw_step(u32 step, u32 wait_ticks, u32 flags)
{
	u32 *p;
	if (!tw.log)
		return;
	p = log_rec(R_TWI_STEP, 40u);
	if (!p)
		return;
	p[0] = step;
	p[1] = rd(TWI_CNTR);
	p[2] = rd(TWI_STAT);
	p[3] = rd(TWI_LCR);
	p[4] = rd(TWI_CCR);
	p[5] = rd(TWI_EFR);
	p[6] = rd(PE_DAT);
	p[7] = rd(PE_CFG1);
	p[8] = wait_ticks;
	p[9] = flags;
}

/* a CNTR value that acknowledges (clears) INT_FLAG under the selected convention */
static u32 tw_ackint(u32 c)
{
	return tw.w1 ? (c | C_INT) : (c & ~C_INT);
}

/* wait until (CNTR & bit) == (want ? bit : 0); 5 ms timeout */
static int tw_wait(u32 bit, u32 want, u32 *ticks)
{
	u32 t0 = t_now(), guard = 5u * 24000u * 4u, dt = 0;
	while (--guard) {
		u32 c = rd(TWI_CNTR);
		dt = t_now() - t0;
		if (((c & bit) != 0u) == (want != 0u)) {
			*ticks = dt;
			return 0;
		}
		if (dt >= 5u * 24000u)
			break;
	}
	*ticks = dt;
	return -1;
}

static void tw_abort(void)
{
	u32 n = 100000u;
	wr(TWI_SRST, 1u);
	while ((rd(TWI_SRST) & 1u) && --n)
		;
	wr(TWI_CCR, tw.ccr);
	wr(TWI_EFR, 0u);
	wr(TWI_CNTR, C_EN);
	tw_step(0x24u, 0u, n ? 0u : 1u);
}

static void tw_stop(void)
{
	u32 tk;
	int r;
	wr(TWI_CNTR, tw_ackint(rd(TWI_CNTR) | C_STP));
	r = tw_wait(C_STP, 0u, &tk);
	tw_step(0x23u, tk, r < 0 ? 1u : 0u);
}

/* returns STAT after START, or 0xEE (M_STA stuck) / 0xEF (INT never set) */
static u32 tw_start(void)
{
	u32 tk = 0, tk2 = 0, st;
	if (tw.single) {
		wr(TWI_CNTR, C_EN | C_STA | C_ACK);
	} else {                                   /* fw/src/twi.c + stock app 0x8009FB44 */
		wr(TWI_CNTR, rd(TWI_CNTR) | C_STA);
		wr(TWI_CNTR, tw_ackint(rd(TWI_CNTR)));
	}
	tw_step(0x20u, 0u, 0u);
	if (tw_wait(C_STA, 0u, &tk) < 0) {
		tw.lcr_fail = rd(TWI_LCR);
		tw_step(0x21u, tk, 1u);              /* LCR at the moment of the failure */
		if (tw.abort)
			tw_abort();
		else
			tw_stop();
		return 0xEEu;
	}
	if (tw_wait(C_INT, 1u, &tk2) < 0) {
		tw.lcr_fail = rd(TWI_LCR);
		tw_step(0x21u, tk + tk2, 2u);
		if (tw.abort)
			tw_abort();
		else
			tw_stop();
		return 0xEFu;
	}
	st = rd(TWI_STAT);
	tw_step(0x21u, tk + tk2, 0u);
	return st;
}

/* write one byte (address or data), returns STAT or 0xEF on INT timeout */
static u32 tw_send(u8 b, u32 step)
{
	u32 tk;
	wr(TWI_DATA, b);
	wr(TWI_CNTR, tw_ackint(rd(TWI_CNTR)));
	if (tw_wait(C_INT, 1u, &tk) < 0) {
		tw_step(step, tk, 2u);
		return 0xEFu;
	}
	tw_step(step, tk, 0u);
	return rd(TWI_STAT);
}

static void tw_xfer(u32 addr7, u32 rw, u8 *buf, u32 n, struct xres *x)
{
	u32 st, i;
	st = tw_start();
	x->hw_start = (u8)st;
	if (st != 0x08u && st != 0x10u) {
		x->status = (st == 0xEEu) ? XS_START_FAIL : (st == 0xEFu) ? XS_TIMEOUT : XS_HW_STAT;
		if (st != 0xEEu && st != 0xEFu)
			tw_stop();
		return;
	}
	st = tw_send((u8)((addr7 << 1) | rw), 0x22u);
	x->hw_addr = (u8)st;
	if (st != (rw ? 0x40u : 0x18u)) {
		x->status = (st == 0x20u || st == 0x48u) ? XS_ADDR_NACK :
			    (st == 0xEFu) ? XS_TIMEOUT : XS_HW_STAT;
		tw_stop();
		return;
	}
	for (i = 0; i < n; i++) {
		if (!rw) {
			st = tw_send(buf[i], 0x25u);
			if (st != 0x28u) {
				if (i < 32u)
					x->nack_mask |= 1u << i;
				x->status = (st == 0x30u) ? XS_DATA_NACK :
					    (st == 0xEFu) ? XS_TIMEOUT : XS_HW_STAT;
				break;
			}
		} else {
			u32 tk, c = rd(TWI_CNTR);
			c = (i + 1u == n) ? (c & ~C_ACK) : (c | C_ACK);
			wr(TWI_CNTR, tw_ackint(c));
			if (tw_wait(C_INT, 1u, &tk) < 0) {
				tw_step(0x26u, tk, 2u);
				x->status = XS_TIMEOUT;
				break;
			}
			st = rd(TWI_STAT);
			tw_step(0x26u, tk, 0u);
			if (st != ((i + 1u == n) ? 0x58u : 0x50u)) {
				x->status = XS_HW_STAT;
				break;
			}
			buf[i] = (u8)rd(TWI_DATA);
		}
		x->n_done = (u8)(i + 1u);
	}
	tw_stop();
}

/* ================================================================== bit-bang */
static struct {
	u32 cp, cn, dp, dn;           /* SCL port/pin, SDA port/pin */
	u32 half, stretch;            /* us, ticks */
	u32 max_stretch;              /* ticks, reset per transaction */
} bb;

static void scl_lo(void) { pio_out(bb.cp, bb.cn, 0u); pio_cfg(bb.cp, bb.cn, 1u); }
static void sda_lo(void) { pio_out(bb.dp, bb.dn, 0u); pio_cfg(bb.dp, bb.dn, 1u); }
static void sda_rel(void) { pio_cfg(bb.dp, bb.dn, 0u); }
static u32 sda_in(void) { return pio_in(bb.dp, bb.dn); }
static u32 scl_in(void) { return pio_in(bb.cp, bb.cn); }

/* release SCL and wait for it to go high (clock stretching); -1 = stuck low */
static int scl_rel(void)
{
	u32 t0, dt = 0, guard;
	pio_cfg(bb.cp, bb.cn, 0u);
	t0 = t_now();
	guard = bb.stretch * 2u + 64u;
	while (!scl_in()) {
		dt = t_now() - t0;
		if (dt >= bb.stretch || !--guard) {
			if (dt > bb.max_stretch)
				bb.max_stretch = dt;
			return -1;
		}
	}
	if (dt > bb.max_stretch)
		bb.max_stretch = dt;
	return 0;
}

static u32 bb_start(void)
{
	sda_rel();
	if (scl_rel() < 0)
		return XS_SCL_STUCK;
	udelay(bb.half);
	if (!sda_in())
		return XS_BUS_BUSY;               /* never generate a START on a busy bus */
	sda_lo();
	udelay(bb.half);
	scl_lo();
	udelay(bb.half);
	return XS_OK;
}

static void bb_stop(void)
{
	sda_lo();
	udelay(bb.half);
	(void)scl_rel();
	udelay(bb.half);
	sda_rel();
	udelay(bb.half);
}

/* returns 0 = ACK, 1 = NACK, or -XS_* on error; *mism = bits where SDA read 0 although released */
static int bb_wbyte(u8 v, u8 *mism)
{
	int i;
	u32 ack;
	*mism = 0u;
	for (i = 7; i >= 0; i--) {
		u32 bit = (v >> i) & 1u;
		if (bit)
			sda_rel();
		else
			sda_lo();
		udelay(bb.half);
		if (scl_rel() < 0)
			return -(int)XS_SCL_STUCK;
		if (bit && !sda_in())
			*mism |= (u8)(1u << i);
		udelay(bb.half);
		scl_lo();
	}
	sda_rel();
	udelay(bb.half);
	if (scl_rel() < 0)
		return -(int)XS_SCL_STUCK;
	udelay(bb.half);
	ack = sda_in();
	scl_lo();
	udelay(bb.half);
	return (int)ack;
}

static int bb_rbyte(u32 send_ack, u8 *out)
{
	int i;
	u8 v = 0u;
	sda_rel();
	for (i = 7; i >= 0; i--) {
		udelay(bb.half);
		if (scl_rel() < 0)
			return -(int)XS_SCL_STUCK;
		udelay(bb.half);
		if (sda_in())
			v |= (u8)(1u << i);
		scl_lo();
	}
	if (send_ack)
		sda_lo();
	else
		sda_rel();
	udelay(bb.half);
	if (scl_rel() < 0)
		return -(int)XS_SCL_STUCK;
	udelay(bb.half);
	scl_lo();
	sda_rel();
	*out = v;
	return 0;
}

static void bb_xfer(u32 addr7, u32 rw, u8 *buf, u32 n, struct xres *x)
{
	u8 mism;
	int r;
	u32 i;
	bb.max_stretch = 0u;
	x->status = (u8)bb_start();
	if (x->status != XS_OK)
		goto out;
	r = bb_wbyte((u8)((addr7 << 1) | rw), &mism);
	if (r < 0) {
		x->status = (u8)(-r);
		goto stop;
	}
	if (mism) {
		x->status = XS_MISMATCH;
		x->hw_addr = mism;
		goto stop;
	}
	if (r) {
		x->status = XS_ADDR_NACK;
		goto stop;
	}
	for (i = 0; i < n; i++) {
		if (!budget_left_ms(udiv(bb.stretch, 24000u) + 2u)) {
			x->status = XS_TIMEOUT;        /* out of time budget: stop cleanly */
			break;
		}
		if (!rw) {
			r = bb_wbyte(buf[i], &mism);
			if (r < 0) {
				x->status = (u8)(-r);
				break;
			}
			if (mism) {
				x->status = XS_MISMATCH;
				break;
			}
			if (r) {
				if (i < 32u)
					x->nack_mask |= 1u << i;
				x->status = XS_DATA_NACK;
				x->n_done = (u8)(i + 1u);
				break;
			}
		} else {
			r = bb_rbyte(i + 1u < n, &buf[i]);
			if (r < 0) {
				x->status = (u8)(-r);
				break;
			}
		}
		x->n_done = (u8)(i + 1u);
	}
stop:
	bb_stop();
out:
	x->stretch_us = udiv(bb.max_stretch, TICKS_PER_US);
}

/* 9 clocks with SDA released until the slave lets go of SDA, then STOP */
static void bb_recover(void)
{
	u32 before, i;
	sda_rel();
	(void)scl_rel();
	udelay(bb.half);
	before = (sda_in() << 1) | scl_in();
	for (i = 0; i < 9u && !sda_in(); i++) {
		scl_lo();
		udelay(bb.half);
		(void)scl_rel();
		udelay(bb.half);
	}
	bb_stop();
	log_event(EV_BB_RECOVER, (before << 8) | ((sda_in() << 1) | scl_in()) | (i << 16));
}

/* ================================================================== script runner
 * 'W' addr7 n bytes[n]   START addr+W bytes STOP
 * 'R' addr7 n            START addr+R read n (ACK all but the last) STOP
 * 'D' lo hi              delay ms (u16 LE)
 * 'U' lo hi              delay us (u16 LE)
 * R_XFER: u8 engine(0 hw, 1 bb), addr7, rw, status, n_req, n_done, hw_start, hw_addr;
 *         u32 nack_mask, u32 stretch_us; u8 data[n_req] (sent or received bytes)
 */
static void log_xfer(u32 engine, u32 addr7, u32 rw, const u8 *buf, u32 n, const struct xres *x)
{
	u8 *p = log_rec(R_XFER, 16u + n);
	u32 i;
	if (!p)
		return;
	p[0] = (u8)engine;
	p[1] = (u8)addr7;
	p[2] = (u8)rw;
	p[3] = x->status;
	p[4] = (u8)n;
	p[5] = x->n_done;
	p[6] = x->hw_start;
	p[7] = x->hw_addr;
	((u32 *)p)[2] = x->nack_mask;
	((u32 *)p)[3] = x->stretch_us;
	for (i = 0; i < n; i++)
		p[16 + i] = buf[i];
}

static s32 run_script(const struct dbg_params *par, u32 off, u32 len, u32 engine)
{
	const u8 *s = pdata(par, off, len);
	u8 buf[256];
	u32 i = 0, k;
	if (!s || !len)
		return RES_BAD_ARGS;
	while (i < len) {
		u8 c = s[i];
		if (c == 'D' || c == 'U') {
			u32 v;
			if (i + 3u > len)
				return RES_BAD_ARGS;
			v = (u32)s[i + 1] | ((u32)s[i + 2] << 8);
			if (c == 'D') {
				if (!budget_left_ms(v + 1u))
					return RES_BUDGET;
				mdelay(v);
			} else {
				udelay(v);
			}
			i += 3u;
		} else if (c == 'W' || c == 'R') {
			struct xres x = { 0, 0, 0xFF, 0xFF, 0, 0 };
			u32 addr7, n, rw = (c == 'R');
			if (i + 3u > len)
				return RES_BAD_ARGS;
			addr7 = s[i + 1];
			n = s[i + 2];
			if (addr7 > 0x7Fu || (!rw && i + 3u + n > len))
				return RES_BAD_ARGS;
			if (!budget_left_ms(20u + (engine ? udiv(bb.stretch, 24000u) : 0u)))
				return RES_BUDGET;
			for (k = 0; k < n; k++)
				buf[k] = rw ? 0u : s[i + 3u + k];
			if (engine)
				bb_xfer(addr7, rw, buf, n, &x);
			else
				tw_xfer(addr7, rw, buf, n, &x);
			log_xfer(engine, addr7, rw, buf, n, &x);
			i += 3u + (rw ? 0u : n);
		} else {
			log_err(0x5C, i, c);
			return RES_BAD_ARGS;
		}
	}
	return RES_OK;
}

/* fw/src/twi.c twi0_init order: pins, gate + reset pulse, EN, SRST, EN, CCR, EFR;
 * then (unless TWI_F_NO_STOPINI) a STOP to force the FSM idle (AUDIT_TWI.md F1). */
static void tw_init(u32 f, u32 hz, u32 func, u32 pull, u32 g2, u32 r2)
{
	{
		u32 apb = clk_apb_hz(), best_f = 0, bm = 15u, bn = 2u, n, m, k;
		u32 *rawp = log_rec(R_TWI_STEP, 40u);  /* step 0: state before touching anything */
		if (rawp) {
			rawp[0] = 0u;
			rawp[1] = rawp[2] = rawp[3] = rawp[4] = rawp[5] = 0xFFFFFFFFu;
			if ((g2 & GATE2_TWI0) && (r2 & GATE2_TWI0)) {
				rawp[1] = rd(TWI_CNTR);
				rawp[2] = rd(TWI_STAT);
				rawp[3] = rd(TWI_LCR);
				rawp[4] = rd(TWI_CCR);
				rawp[5] = rd(TWI_EFR);
			}
			rawp[6] = rd(PE_DAT);
			rawp[7] = rd(PE_CFG1);
		}
		/* fw/src/twi.c twi0_init order: pins, gate + reset pulse, EN, SRST, EN, CCR, EFR */
		pio_pull(PORT_E, 11u, pull);
		pio_pull(PORT_E, 12u, pull);
		pio_cfg(PORT_E, 11u, func);
		pio_cfg(PORT_E, 12u, func);
		{
			u32 *p = log_rec(R_TWI_STEP, 40u);
			if (p) {
				p[0] = 1u;
				p[1] = p[2] = p[3] = p[4] = p[5] = 0xFFFFFFFFu;
				p[6] = rd(PE_DAT);
				p[7] = rd(PE_CFG1);
			}
		}
		wr(CCU_BUS_GATE2, rd(CCU_BUS_GATE2) | GATE2_TWI0);
		wr(CCU_BUS_RST2, rd(CCU_BUS_RST2) & ~GATE2_TWI0);
		mdelay(1u);
		wr(CCU_BUS_RST2, rd(CCU_BUS_RST2) | GATE2_TWI0);
		udelay(10u);
		tw_step(2u, 0u, 0u);
		wr(TWI_CNTR, C_EN);
		wr(TWI_SRST, 1u);
		for (k = 0; k < 100000u && (rd(TWI_SRST) & 1u); k++)
			;
		wr(TWI_CNTR, C_EN);
		tw_step(3u, k, k >= 100000u ? 1u : 0u);
		for (n = 0; n <= 7u; n++)
			for (m = 0; m <= 15u; m++) {
				u32 fr = udiv(apb, 10u * (m + 1u) * (1u << n));
				if (fr <= hz && fr > best_f) {
					best_f = fr;
					bn = n;
					bm = m;
				}
			}
		tw.ccr = (bm << 3) | bn;
		wr(TWI_CCR, tw.ccr);
		wr(TWI_EFR, 0u);
		log_info(INFO_TWI_HZ, best_f);
		log_info(INFO_TWI_CCR, tw.ccr);
		udelay(100u);
		tw_step(4u, 0u, 0u);
		tl_mark(TL_TWI | 4u);
		if (!(f & TWI_F_NO_STOPINI)) {         /* xboot / U-Boot / mv64xxx: STOP after reset */
			u32 tk;
			int r;
			wr(TWI_CNTR, C_EN | C_STP);
			r = tw_wait(C_STP, 0u, &tk);
			tw_step(5u, tk, r < 0 ? 1u : 0u);
			if (r < 0 && tw.abort)
				tw_abort();
		}
	}
}

/* ================================================================== OP_TWI
 * a0 flags TWI_F_*, a1 target Hz (default 100000, max 400000), a2 probe address (default 0x70),
 * a3 scan lo | hi << 8 (default 0x08..0x77), a4/a5 script offset/length,
 * a6 pin func (bits 3:0, 0 = 3) | pull code << 8 (0 = up, 1 = off, 2 = down).
 * R_TWI_STEP steps: 0 before, 1 pins, 2 clk gate/reset, 3 SRST, 4 EN+CCR, 5 STOP at init,
 * 0x10-0x15 LCR loopback, 0x20 START written, 0x21 START result, 0x22 address, 0x23 STOP,
 * 0x24 soft reset (abort), 0x25 data byte, 0x26 read byte, 0x30 end.
 * flags in R_TWI_STEP: bit0 timeout waiting for the bit to self-clear, bit1 INT timeout.
 */
s32 op_twi(const struct dbg_op *op, const struct dbg_params *par)
{
	u32 f = op->a[0];
	u32 hz = op->a[1] ? op->a[1] : 100000u;
	u32 addr = op->a[2] ? op->a[2] : 0x70u;
	u32 lo = op->a[3] ? (op->a[3] & 0x7Fu) : 0x08u;
	u32 hi = op->a[3] ? ((op->a[3] >> 8) & 0x7Fu) : 0x77u;
	u32 func = (op->a[6] & 0xFu) ? (op->a[6] & 0xFu) : 3u;
	u32 pullc = (op->a[6] >> 8) & 3u;
	u32 pull = (pullc == 0u) ? 1u : (pullc == 1u) ? 0u : 2u;
	u32 g2 = rd(CCU_BUS_GATE2), r2 = rd(CCU_BUS_RST2);
	u32 sv_cfg11 = pio_get_cfg(PORT_E, 11u), sv_cfg12 = pio_get_cfg(PORT_E, 12u);
	u32 sv_pl11 = pio_get_pull(PORT_E, 11u), sv_pl12 = pio_get_pull(PORT_E, 12u);
	s32 res = RES_OK;

	if (hz < 1000u || hz > 400000u || addr > 0x7Fu || lo > hi || func > 7u || pullc > 2u)
		return RES_BAD_ARGS;
	if ((f & TWI_F_SKIP_INIT) && !((g2 & GATE2_TWI0) && (r2 & GATE2_TWI0)))
		return RES_BAD_ARGS;              /* never touch a gated / reset block */
	tw.w1 = (f & TWI_F_IFLG_W1) ? 1u : 0u;
	tw.single = (f & TWI_F_START_ONE) ? 1u : 0u;
	tw.abort = (f & TWI_F_NO_ABORT) ? 0u : 1u;
	tw.log = 1u;

	if (!(f & TWI_F_SKIP_INIT))
		tw_init(f, hz, func, pull, g2, r2);
	else
		tw.ccr = rd(TWI_CCR);

	if (f & TWI_F_LCR_TEST) {
		/* LCR manual control loopback (AUDIT_TWI.md E2): release both, SDA low, release,
		 * SCL low, release, manual control off. Each state is held 50 us, then sampled. */
		static const u8 seq[6] = { 0x0F, 0x0D, 0x0F, 0x07, 0x0F, 0x0A };
		u32 k;
		for (k = 0; k < 6u; k++) {
			wr(TWI_LCR, seq[k]);
			udelay(50u);
			tw_step(0x10u + k, seq[k], 0u);
		}
	}

	if (f & TWI_F_PROBE) {
		struct xres x = { 0, 0, 0xFF, 0xFF, 0, 0 };
		u8 dummy[1];
		if (!budget_left_ms(50u))
			return RES_BUDGET;
		tw_xfer(addr, 0u, dummy, 0u, &x);
		log_xfer(0u, addr, 0u, dummy, 0u, &x);
	}

	if (f & TWI_F_SCAN) {
		u32 a, nfail = 0;
		u8 *p = log_rec(R_TWI_SCAN, 4u + 2u * (hi - lo + 1u));
		tw.log = 0u;
		if (p) {
			p[0] = (u8)lo;
			p[1] = (u8)hi;
			for (a = lo; a <= hi; a++) {
				u32 st, sa = 0xFFu;
				p[4 + 2 * (a - lo)] = 0xFFu;
				p[5 + 2 * (a - lo)] = 0xFFu;
				if (nfail >= 3u || !budget_left_ms(20u))
					continue;            /* START keeps failing: do not hammer */
				st = tw_start();
				if (st == 0x08u || st == 0x10u) {
					nfail = 0;
					sa = tw_send((u8)(a << 1), 0x22u);
					tw_stop();
				} else {
					nfail++;
					if (st != 0xEEu && st != 0xEFu)
						tw_stop();
				}
				p[4 + 2 * (a - lo)] = (u8)st;
				p[5 + 2 * (a - lo)] = (u8)sa;
			}
		}
		tw.log = 1u;
	}

	if (f & TWI_F_SCRIPT)
		res = run_script(par, op->a[4], op->a[5], 0u);

	tw_step(0x30u, 0u, 0u);
	if (!(f & TWI_F_KEEP_PINS)) {
		pio_cfg(PORT_E, 11u, sv_cfg11);
		pio_cfg(PORT_E, 12u, sv_cfg12);
		pio_pull(PORT_E, 11u, sv_pl11);
		pio_pull(PORT_E, 12u, sv_pl12);
	}
	return res;
}

/* ================================================================== sensor ID (in payload) */
static int sensor_id_body(u8 *out, u32 max)
{
	static const u8 cmd[10] = { 0xAA, 0xF0, 0x05, 0x36, 0x74, 0x20, 0x01, 0x00, 0xCB, 0xFF };
	u8 tmp[10], bb = 0xBBu, cc = 0xCCu, len[2];
	u32 n = 0, k, i, sum;
	struct xres x;

	for (i = 0; i < sizeof(cmd); i++)
		tmp[i] = cmd[i];
	x = (struct xres){ 0, 0, 0xFF, 0xFF, 0, 0 };
	tw_xfer(0x70u, 0u, tmp, sizeof(cmd), &x);
	log_xfer(0u, 0x70u, 0u, tmp, sizeof(cmd), &x);
	if (x.status != XS_OK)
		return -1;
	for (k = 0; k < 75u && n < 4u; k++) {
		mdelay(20u);
		x = (struct xres){ 0, 0, 0xFF, 0xFF, 0, 0 };
		tw_xfer(0x70u, 0u, &bb, 1u, &x);
		log_xfer(0u, 0x70u, 0u, &bb, 1u, &x);
		if (x.status != XS_OK)
			return -2;
		x = (struct xres){ 0, 0, 0xFF, 0xFF, 0, 0 };
		tw_xfer(0x70u, 1u, len, 2u, &x);
		log_xfer(0u, 0x70u, 1u, len, 2u, &x);
		if (x.status != XS_OK)
			return -3;
		n = ((u32)len[0] << 8) | len[1];
	}
	if (n < 4u || n > max)
		return -4;
	x = (struct xres){ 0, 0, 0xFF, 0xFF, 0, 0 };
	tw_xfer(0x70u, 0u, &cc, 1u, &x);
	log_xfer(0u, 0x70u, 0u, &cc, 1u, &x);
	if (x.status != XS_OK)
		return -5;
	x = (struct xres){ 0, 0, 0xFF, 0xFF, 0, 0 };
	tw_xfer(0x70u, 1u, out, n, &x);
	log_xfer(0u, 0x70u, 1u, out, n, &x);
	if (x.status != XS_OK)
		return -6;
	if (out[0] != 0xF0u || out[1] + 4u != n || out[1] <= 4u)
		return -7;
	for (sum = 0, i = 0; i < out[1]; i++)
		sum += out[2 + i];
	if ((sum & 0xFFu) != out[2 + out[1]])
		return -8;
	return (int)n;
}

/* 74/20 R over hardware TWI exactly as sec_sensor.md §1.3: START E0 AA F0 05 36 74 20 01 00
 * CB FF STOP; 20 ms; (E0 BB / E1 rd 2) until n >= 4 (max 75 x 20 ms); E0 CC / E1 rd n; frame
 * check. Used by OP_UNPLUG, where no host is attached. TWI0 must already be initialised.
 * Returns n (bytes in out[], frame valid) or a negative step number. */
int i2c_sensor_id(u8 *out, u32 max)
{
	u32 log_was = tw.log;
	int r;
	tw.log = 0u;                               /* R_XFER records only, no per-step noise */
	r = sensor_id_body(out, max);
	tw.log = log_was;
	return r;
}

/* ================================================================== OP_TWI_RETRY
 * Late-retry probe (sec_prei2c_audit.md §5.1): hardware TWI only, no bit-bang fallback.
 * One exe covers at most the payload budget (< 8 s, sunxi-fel USB_TIMEOUT is 10 s); the host
 * chains exes with TWI_F_SKIP_INIT to cover e.g. 60 s.
 * a0 flags TWI_F_* (SKIP_INIT, IFLG_W1, START_ONE, NO_STOPINI, NO_ABORT, KEEP_PINS honoured),
 * a1 target Hz (default 100000), a2 address (default 0x70), a3 interval ms (default 500),
 * a4 max attempts (default 12), a5 options: bit0 keep going after an ACK, bit1 no GPIO-level
 * sampling between attempts, a6 func | pull code << 8 (as OP_TWI).
 * R_TWI_TRY per attempt: u32 attempt, t_us, stat_start, stat_addr, lcr_before, lcr_fail,
 * gpio (bit0 SCL, bit1 SDA as GPIO inputs just before the attempt; 0xFF = not sampled), cntr.
 */
u32 twr_attempts, twr_ack_attempt, twr_last_start, twr_last_addr;

s32 op_twi_retry(const struct dbg_op *op, const struct dbg_params *par)
{
	u32 f = op->a[0];
	u32 hz = op->a[1] ? op->a[1] : 100000u;
	u32 addr = op->a[2] ? op->a[2] : 0x70u;
	u32 ival = op->a[3] ? op->a[3] : 500u;
	u32 maxn = op->a[4] ? op->a[4] : 12u;
	u32 opts = op->a[5];
	u32 func = (op->a[6] & 0xFu) ? (op->a[6] & 0xFu) : 3u;
	u32 pullc = (op->a[6] >> 8) & 3u;
	u32 pull = (pullc == 0u) ? 1u : (pullc == 1u) ? 0u : 2u;
	u32 g2 = rd(CCU_BUS_GATE2), r2 = rd(CCU_BUS_RST2);
	u32 sv_cfg11 = pio_get_cfg(PORT_E, 11u), sv_cfg12 = pio_get_cfg(PORT_E, 12u);
	u32 sv_pl11 = pio_get_pull(PORT_E, 11u), sv_pl12 = pio_get_pull(PORT_E, 12u);
	u32 k;
	(void)par;

	if (hz < 1000u || hz > 400000u || addr > 0x7Fu || func > 7u || pullc > 2u ||
	    ival < 10u || ival > 5000u || maxn > 500u)
		return RES_BAD_ARGS;
	if ((f & TWI_F_SKIP_INIT) && !((g2 & GATE2_TWI0) && (r2 & GATE2_TWI0)))
		return RES_BAD_ARGS;
	tw.w1 = (f & TWI_F_IFLG_W1) ? 1u : 0u;
	tw.single = (f & TWI_F_START_ONE) ? 1u : 0u;
	tw.abort = (f & TWI_F_NO_ABORT) ? 0u : 1u;
	tw.log = 1u;
	if (!(f & TWI_F_SKIP_INIT))
		tw_init(f, hz, func, pull, g2, r2);
	else
		tw.ccr = rd(TWI_CCR);
	tw.log = 0u;
	twr_attempts = 0u;
	twr_ack_attempt = 0xFFFFFFFFu;

	for (k = 0; k < maxn; k++) {
		struct xres x = { 0, 0, 0xFF, 0xFF, 0, 0 };
		u32 t_try = t_now(), gpio = 0xFFu, lcr0, *r;
		u8 dummy[1];
		if (!budget_left_ms(30u))
			break;
		if (!(opts & 2u)) {
			pio_cfg(PORT_E, 11u, 0u);
			pio_cfg(PORT_E, 12u, 0u);
			udelay(50u);
			gpio = pio_in(PORT_E, 11u) | (pio_in(PORT_E, 12u) << 1);
			pio_cfg(PORT_E, 11u, func);
			pio_cfg(PORT_E, 12u, func);
			udelay(20u);
		}
		lcr0 = rd(TWI_LCR);
		tw.lcr_fail = 0xFFFFFFFFu;
		tw_xfer(addr, 0u, dummy, 0u, &x);
		r = log_rec(R_TWI_TRY, 32u);
		if (r) {
			r[0] = k;
			r[1] = udiv(t_try, TICKS_PER_US);
			r[2] = x.hw_start;
			r[3] = x.hw_addr;
			r[4] = lcr0;
			r[5] = tw.lcr_fail;
			r[6] = gpio;
			r[7] = rd(TWI_CNTR);
		}
		twr_attempts = k + 1u;
		twr_last_start = x.hw_start;
		twr_last_addr = x.hw_addr;
		mon_progress(PROG_TWI_TRY, k, ((u32)x.hw_start << 8) | x.hw_addr);
		if (x.status == XS_OK && twr_ack_attempt == 0xFFFFFFFFu)
			twr_ack_attempt = k;
		if (x.status == XS_OK && !(opts & 1u))
			break;
		if (k + 1u < maxn) {
			if (!budget_left_ms(ival + 30u))
				break;
			wait_until(t_try, ival * 24000u);
		}
	}
	tw.log = 1u;
	tw_step(0x30u, 0u, 0u);
	if (!(f & TWI_F_KEEP_PINS)) {
		pio_cfg(PORT_E, 11u, sv_cfg11);
		pio_cfg(PORT_E, 12u, sv_cfg12);
		pio_pull(PORT_E, 11u, sv_pl11);
		pio_pull(PORT_E, 12u, sv_pl12);
	}
	return RES_OK;
}

/* ================================================================== OP_BB
 * a0 flags BB_F_*, a1 half period us (default 10, max 1000), a2 SCL stretch timeout us
 * (default 2000, max 100000), a3 scan lo | hi << 8 (default 0x08..0x77), a4/a5 script,
 * a6 pins: scl | sda << 8, packed (port << 5) | pin (0 = PE11 / PE12; only PD/PE allowed).
 * R_BB_SCAN entry (8 bytes): addr, status (XS_*), ack_sda, mismatch bits, stretch_us (u16),
 * sda_after_stop, scl_after_stop.
 */
s32 op_bb(const struct dbg_op *op, const struct dbg_params *par)
{
	u32 f = op->a[0];
	u32 half = op->a[1] ? op->a[1] : 10u;
	u32 stretch = op->a[2] ? op->a[2] : 2000u;
	u32 lo = op->a[3] ? (op->a[3] & 0x7Fu) : 0x08u;
	u32 hi = op->a[3] ? ((op->a[3] >> 8) & 0x7Fu) : 0x77u;
	u32 scl = op->a[6] ? (op->a[6] & 0xFFu) : PIN(PORT_E, 11);
	u32 sda = op->a[6] ? ((op->a[6] >> 8) & 0xFFu) : PIN(PORT_E, 12);
	u32 sv_c[2], sv_p[2], sv_d[2];
	s32 res = RES_OK;

	if (half == 0u || half > 1000u || stretch > 100000u || lo > hi || scl == sda)
		return RES_BAD_ARGS;
	if ((PIN_PORT(scl) != PORT_D && PIN_PORT(scl) != PORT_E) ||
	    (PIN_PORT(sda) != PORT_D && PIN_PORT(sda) != PORT_E) ||
	    (PIN_PORT(scl) == PORT_E && (PIN_NUM(scl) > 12u || PIN_NUM(scl) < 2u)) ||
	    (PIN_PORT(sda) == PORT_E && (PIN_NUM(sda) > 12u || PIN_NUM(sda) < 2u)) ||
	    PIN_NUM(scl) > 21u || PIN_NUM(sda) > 21u)
		return RES_BAD_ARGS;
	bb.cp = PIN_PORT(scl);
	bb.cn = PIN_NUM(scl);
	bb.dp = PIN_PORT(sda);
	bb.dn = PIN_NUM(sda);
	bb.half = half;
	bb.stretch = stretch * TICKS_PER_US;
	log_info(INFO_BB_HALF, half);

	sv_c[0] = pio_get_cfg(bb.cp, bb.cn); sv_p[0] = pio_get_pull(bb.cp, bb.cn); sv_d[0] = pio_in(bb.cp, bb.cn);
	sv_c[1] = pio_get_cfg(bb.dp, bb.dn); sv_p[1] = pio_get_pull(bb.dp, bb.dn); sv_d[1] = pio_in(bb.dp, bb.dn);
	/* open-drain emulation: released = GPIO input (+ pull), low = latch 0 then output */
	pio_pull(bb.cp, bb.cn, (f & BB_F_PULL_OFF) ? 0u : 1u);
	pio_pull(bb.dp, bb.dn, (f & BB_F_PULL_OFF) ? 0u : 1u);
	pio_cfg(bb.cp, bb.cn, 0u);
	pio_cfg(bb.dp, bb.dn, 0u);
	udelay(200u);

	if (f & BB_F_RECOVER)
		bb_recover();

	if (f & BB_F_SCAN) {
		u32 a;
		u8 *p = log_rec(R_BB_SCAN, 4u + 8u * (hi - lo + 1u));
		if (p) {
			p[0] = (u8)lo;
			p[1] = (u8)hi;
			for (a = lo; a <= hi; a++) {
				u8 *e = &p[4 + 8 * (a - lo)];
				u8 mism = 0u;
				u32 st;
				int r = 1;
				e[0] = (u8)a;
				/* an address can cost one SCL stretch timeout per clock edge waited on;
				 * reserve the worst single wait so the budget holds (emu_dbg2 finding) */
				if (!budget_left_ms(10u + udiv(bb.stretch, 24000u))) {
					e[1] = 0xFFu;
					continue;
				}
				bb.max_stretch = 0u;
				st = bb_start();
				if (st == XS_OK) {
					r = bb_wbyte((u8)(a << 1), &mism);
					if (r < 0)
						st = (u32)(-r);
					else if (mism)
						st = XS_MISMATCH;
					else
						st = r ? XS_ADDR_NACK : XS_OK;
					bb_stop();
				}
				e[1] = (u8)st;
				e[2] = (u8)(r > 0 ? 1u : r == 0 ? 0u : 0xFFu);
				e[3] = mism;
				{
					u32 us = udiv(bb.max_stretch, TICKS_PER_US);
					if (us > 0xFFFFu)
						us = 0xFFFFu;
					e[4] = (u8)us;
					e[5] = (u8)(us >> 8);
				}
				e[6] = (u8)sda_in();
				e[7] = (u8)scl_in();
			}
		}
	}

	if (f & BB_F_SCRIPT)
		res = run_script(par, op->a[4], op->a[5], 1u);

	if (!(f & BB_F_KEEP_PINS)) {
		pio_out(bb.cp, bb.cn, sv_d[0]);
		pio_pull(bb.cp, bb.cn, sv_p[0]);
		pio_cfg(bb.cp, bb.cn, sv_c[0]);
		pio_out(bb.dp, bb.dn, sv_d[1]);
		pio_pull(bb.dp, bb.dn, sv_p[1]);
		pio_cfg(bb.dp, bb.dn, sv_c[1]);
	}
	return res;
}

/* ================================================================== OP_SENSORINIT
 * The stock module init (sec_sensor.md 1.5 + 0x80086F80 settings) over the bit-bang engine, with the
 * behaviour measured on the device: a gap before every command (back-to-back commands made the
 * module stretch SCL > 100 ms), pending/stale frames drained before each command, answers whose
 * cls/sub do not match are discarded, empty length polls (n == 0) are normal, 7D/02 may stay
 * unanswered. Steps 1..20: 1-5 reads 74/20 03 04 05 06, 6 78/1A W 00, 7 7D/03 W 00000000,
 * 8 7D/01 R (W 01 if != 1), 9 7D/02 W 01 (no answer ok), 10 7D/0C W 01, 11 7D/08 W 5F, 12 78/10 W 3C,
 * 13 78/02 W 28, 14 78/03 W 41, 15 7D/0E W 55, 16 7D/16 R (W 08 if != 8), 17 70/11 R (W 00 if != 0),
 * 18 7D/18 R (W 01 if != 1), 19 delay 100 (+ 74/10 W 00 with flag bit1), 20 78/20 W 09, 7D/05 W 04,
 * 7D/09 W 02 00 1E.
 * a0 first step, a1 last step (1..20), a2 gap ms (default 400, max 2000), a3 half period us (10),
 * a4 SCL stretch timeout ms (default 1000, max 5000), a5 flags (bit0 keep pins as bb op does,
 * bit1 save with 74/10 in step 19), a6 max length polls (default 75).
 * Per step R_INFO: key 0x100 + step, val = code | L << 8 | data0 << 16 | polls << 24 with
 * code 0 answered, 1 no answer, 2 I2C error, 3 invalid frame, 4 answered with other cls/sub only.
 * Every I2C transaction is also in the log as R_XFER. R_INFO key 0x1FE = next step when the budget ended.
 */
#define SI_OK       0u
#define SI_NOANS    1u
#define SI_I2C      2u
#define SI_BADFRAME 3u
#define SI_MISMATCH 4u

static u32 si_polls;
static u32 si_last_n;

static int si_x(u32 rw, u8 *buf, u32 n)
{
	struct xres x = { 0, 0, 0xFF, 0xFF, 0, 0 };
	bb_xfer(0x70u, rw, buf, n, &x);
	log_xfer(1u, 0x70u, rw, buf, n, &x);
	if (x.status != XS_OK) {
		bb_recover();
		return -1;
	}
	return 0;
}

static int si_len(u32 *n)
{
	u8 c = 0xBBu, b[2] = { 0, 0 };
	if (si_x(0u, &c, 1u) < 0 || si_x(1u, b, 2u) < 0)
		return -1;
	*n = ((u32)b[0] << 8) | b[1];
	return 0;
}

static void si_drain(void)
{
	u32 n;
	u8 c = 0xCCu, rx[80];
	if (si_len(&n) == 0 && n >= 4u && n <= sizeof(rx) && si_x(0u, &c, 1u) == 0)
		(void)si_x(1u, rx, n);
}

/* returns SI_*; *out = payload from byte 2 (0x36 cls sub rw data..), *L its length */
static u32 si_cmd(u32 cls, u32 sub, u32 rw, const u8 *data, u32 dlen, u32 polls, u8 *out, u32 *L)
{
	u8 tx[24], rx[80];
	u32 i, k, n, chk = 0x36u + cls + sub + rw;
	u32 stale = 0;

	if (dlen > 8u)
		return SI_I2C;
	tx[0] = 0xAAu;
	tx[1] = 0xF0u;
	tx[2] = (u8)(dlen + 4u);
	tx[3] = 0x36u;
	tx[4] = (u8)cls;
	tx[5] = (u8)sub;
	tx[6] = (u8)rw;
	for (i = 0; i < dlen; i++) {
		tx[7 + i] = data[i];
		chk += data[i];
	}
	tx[7 + dlen] = (u8)chk;
	tx[8 + dlen] = 0xFFu;
	si_drain();
	if (si_x(0u, tx, 9u + dlen) < 0)
		return SI_I2C;
	for (k = 0; k < polls; k++) {
		u8 c = 0xCCu, sum = 0, ll;
		if (!budget_left_ms(40u + udiv(bb.stretch, 24000u)))
			return SI_NOANS;
		mdelay(20u);
		if (si_len(&n) < 0)
			return SI_I2C;
		si_last_n = n;
		if (n < 4u || n > sizeof(rx))
			continue;
		if (si_x(0u, &c, 1u) < 0 || si_x(1u, rx, n) < 0)
			return SI_I2C;
		ll = rx[1];
		if (rx[0] != 0xF0u || (u32)ll + 4u != n)
			return SI_BADFRAME;
		for (i = 0; i < ll; i++)
			sum = (u8)(sum + rx[2 + i]);
		if (rx[2 + ll] != sum)
			return SI_BADFRAME;
		if (ll >= 3u && (rx[3] != cls || rx[4] != sub)) {
			stale = 1;
			continue;
		}
		if (ll <= 4u)
			return SI_BADFRAME;
		for (i = 0; i < ll && i < 64u; i++)
			out[i] = rx[2 + i];
		*L = ll;
		si_polls = k + 1u;
		return SI_OK;
	}
	si_polls = polls;
	return stale ? SI_MISMATCH : SI_NOANS;
}

static void si_info(u32 step, u32 code, u32 L, u32 d0, u32 polls)
{
	log_info(0x100u + step, code | (L << 8) | (d0 << 16) | (polls << 24));
}

static u8 si_out[64];

static u32 si_do(u32 step, u32 cls, u32 sub, u32 rw, const u8 *data, u32 dlen, u32 polls, u8 *d0out)
{
	u8 *out = si_out;
	u32 L = 0, code, i;
	for (i = 0; i < 8u; i++)
		out[i] = 0u;
	si_polls = 0;
	code = si_cmd(cls, sub, rw, data, dlen, polls, out, &L);
	if (d0out)
		*d0out = out[4];
	si_info(step, code, L, out[4], si_polls);
	return code;
}

s32 op_sensorinit(const struct dbg_op *op)
{
	u32 first = op->a[0] ? op->a[0] : 1u, last = op->a[1] ? op->a[1] : 20u;
	u32 gap = op->a[2] ? op->a[2] : 400u;
	u32 half = op->a[3] ? op->a[3] : 10u;
	u32 stretch = op->a[4] ? op->a[4] : 1000u;
	u32 f = op->a[5], polls = op->a[6] ? op->a[6] : 75u;
	u32 sv_c[2], sv_p[2], sv_d[2], step;
	u8 zero = 0, v;
	static const u8 d4[4] = { 0, 0, 0, 0 };
	s32 res = RES_OK;
	static const u8 rd_list[5][2] = { { 0x74, 0x20 }, { 0x74, 0x03 }, { 0x74, 0x04 }, { 0x74, 0x05 },
	                                  { 0x74, 0x06 } };

	if (first < 1u || first > 20u || last < first || last > 20u || gap > 2000u || half > 1000u ||
	    stretch > 5000u || polls > 200u)
		return RES_BAD_ARGS;
	bb.cp = PORT_E;
	bb.cn = 11u;
	bb.dp = PORT_E;
	bb.dn = 12u;
	bb.half = half;
	bb.stretch = stretch * 24000u;
	sv_c[0] = pio_get_cfg(bb.cp, bb.cn); sv_p[0] = pio_get_pull(bb.cp, bb.cn); sv_d[0] = pio_in(bb.cp, bb.cn);
	sv_c[1] = pio_get_cfg(bb.dp, bb.dn); sv_p[1] = pio_get_pull(bb.dp, bb.dn); sv_d[1] = pio_in(bb.dp, bb.dn);
	pio_pull(bb.cp, bb.cn, 1u);
	pio_pull(bb.dp, bb.dn, 1u);
	pio_cfg(bb.cp, bb.cn, 0u);
	pio_cfg(bb.dp, bb.dn, 0u);
	udelay(200u);

	for (step = first; step <= last; step++) {
		if (!budget_left_ms(gap + 700u)) {
			log_info(0x1FEu, step);
			res = RES_BUDGET;
			break;
		}
		mdelay(gap);
		if (step <= 5u) {
			(void)si_do(step, rd_list[step - 1][0], rd_list[step - 1][1], 1u, &zero, 1u, polls, 0);
		} else switch (step) {
		case 6:  v = 0x00; (void)si_do(step, 0x78, 0x1A, 0u, &v, 1u, polls, 0); break;
		case 7:  (void)si_do(step, 0x7D, 0x03, 0u, d4, 4u, polls, 0); break;
		case 8:
			if (si_do(step, 0x7D, 0x01, 1u, &zero, 1u, polls, &v) == SI_OK && v != 1u) {
				mdelay(gap);
				v = 1u;
				(void)si_do(step, 0x7D, 0x01, 0u, &v, 1u, polls, 0);
			}
			break;
		case 9:  v = 0x01; (void)si_do(step, 0x7D, 0x02, 0u, &v, 1u, 12u, 0); break;  /* no answer is normal */
		case 10: v = 0x01; (void)si_do(step, 0x7D, 0x0C, 0u, &v, 1u, polls, 0); break;
		case 11: v = 0x5F; (void)si_do(step, 0x7D, 0x08, 0u, &v, 1u, polls, 0); break;
		case 12: v = 0x3C; (void)si_do(step, 0x78, 0x10, 0u, &v, 1u, polls, 0); break;
		case 13: v = 0x28; (void)si_do(step, 0x78, 0x02, 0u, &v, 1u, polls, 0); break;
		case 14: v = 0x41; (void)si_do(step, 0x78, 0x03, 0u, &v, 1u, polls, 0); break;
		case 15: v = 0x55; (void)si_do(step, 0x7D, 0x0E, 0u, &v, 1u, polls, 0); break;
		case 16: case 17: case 18: {
			u32 sub = step == 16u ? 0x16u : step == 17u ? 0x11u : 0x18u;
			u32 cls = step == 17u ? 0x70u : 0x7Du;
			u8 want = step == 16u ? 8u : step == 17u ? 0u : 1u;
			if (si_do(step, cls, sub, 1u, &zero, 1u, polls, &v) == SI_OK && v != want) {
				mdelay(gap);
				(void)si_do(step, cls, sub, 0u, &want, 1u, polls, 0);
			}
			break;
		}
		case 19:
			mdelay(100u);
			if (f & 2u) {
				v = 0;
				(void)si_do(step, 0x74, 0x10, 0u, &v, 1u, polls, 0);
				mdelay(100u);
			} else {
				si_info(step, SI_OK, 0, 0, 0);
			}
			break;
		default: {
			static const u8 dist[3] = { 0x02, 0x00, 0x1E };
			v = 9;
			(void)si_do(step, 0x78, 0x20, 0u, &v, 1u, polls, 0);
			mdelay(gap);
			v = 4;
			(void)si_do(step, 0x7D, 0x05, 0u, &v, 1u, polls, 0);
			mdelay(gap);
			(void)si_do(step, 0x7D, 0x09, 0u, dist, 3u, polls, 0);
			break;
		}
		}
	}
	if (!(f & 1u)) {
		pio_out(bb.cp, bb.cn, sv_d[0]);
		pio_pull(bb.cp, bb.cn, sv_p[0]);
		pio_cfg(bb.cp, bb.cn, sv_c[0]);
		pio_out(bb.dp, bb.dn, sv_d[1]);
		pio_pull(bb.dp, bb.dn, sv_p[1]);
		pio_cfg(bb.dp, bb.dn, sv_c[1]);
	}
	return res;
}
