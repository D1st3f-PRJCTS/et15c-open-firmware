/* dbg_pins.c - line timeline, OP_LINES (static levels + rise-time), OP_WATCH (edge counter,
 * PE5 frame sync), OP_PINSET (explicit pin configuration).
 *
 * PIO DATA register read semantics (F1C200s user manual V1.2, Px_DAT, same IP as F1C100s,
 * quoted in fw/AUDIT_TWI.md §2): input pin -> pad level; output pin -> the latch written by
 * software; pin in a peripheral function (e.g. PE11/PE12 in func 3) -> undefined. The
 * decoder in dbg.py therefore marks every sample of a non-GPIO pin as "n/a". This file only
 * draws conclusions from pins it configured as GPIO inputs itself.
 */
#include "mon.h"

/* ------------------------------------------------------------------ timeline */
static u32 tl_on, tl_mask, tl_last, tl_nlog;
static u32 tl_buf[2 * 32];
static u32 tl_n;
#define TL_MAX_CHANGES 2048u   /* per exe; protects the log from a toggling line */

void tl_flush(void)
{
	u32 *p, i;
	if (!tl_n)
		return;
	p = log_rec(R_TLCHG, tl_n * 8u);
	if (p)
		for (i = 0; i < 2u * tl_n; i++)
			p[i] = tl_buf[i];
	tl_n = 0;
}

void tl_poll(void)
{
	u32 d;
	if (!tl_on)
		return;
	d = rd(PE_DAT);
	if (!((d ^ tl_last) & tl_mask))
		return;
	tl_last = d;
	if (tl_nlog >= TL_MAX_CHANGES)
		return;
	tl_nlog++;
	tl_buf[2 * tl_n] = t_us();
	tl_buf[2 * tl_n + 1] = d;
	if (++tl_n >= 32u)
		tl_flush();
}

void tl_auto(u32 on, u32 mask)
{
	if (on) {
		tl_mask = mask;
		tl_last = rd(PE_DAT);
		tl_on = 1u;
	} else {
		tl_on = 0u;
		tl_flush();
	}
}

void tl_mark(u32 tag)
{
	u32 g2 = rd(CCU_BASE + 0x068u), r2 = rd(CCU_BASE + 0x2D0u);
	u32 *p;
	tl_flush();
	p = log_rec(R_TL, 24u);
	if (!p)
		return;
	p[0] = tag;
	p[1] = rd(PE_DAT);
	p[2] = rd(PE_CFG0);
	p[3] = rd(PE_CFG1);
	p[4] = rd(PE_PULL0);
	p[5] = ((g2 & GATE2_TWI0) && (r2 & GATE2_TWI0)) ? rd(TWI_LCR) : 0xFFFFFFFFu;
	if (tl_on)
		tl_last = p[1];
}

/* ------------------------------------------------------------------ helpers */
struct pinsave { u32 cfg, pull, dat; };

static void pin_save(u32 port, u32 pin, struct pinsave *s)
{
	s->cfg = pio_get_cfg(port, pin);
	s->pull = pio_get_pull(port, pin);
	s->dat = pio_in(port, pin);
}

static void pin_restore(u32 port, u32 pin, const struct pinsave *s)
{
	pio_out(port, pin, s->dat);
	pio_pull(port, pin, s->pull);
	pio_cfg(port, pin, s->cfg);
}

static int pin_allowed(u32 port, u32 pin)
{
	/* Only PA, PD and PE. PB = DRAM pads, PC = SPI0 flash, PF = SD card: never touched. */
	if (port == PORT_A)
		return pin <= 3u;
	if (port == PORT_D)
		return pin <= 21u;
	if (port == PORT_E)
		return pin <= 12u;
	return 0;
}

/* ------------------------------------------------------------------ OP_LINES
 * a0 data offset of pin list (u8 (port<<5)|pin), a1 count (0 = PE11, PE12, PE5)
 * a2 drive mask: bit i allows pin i of the list to be driven low (0 = static test only)
 * a3 hold low, us (default 50, max 10000)
 * a4 settle time before each static sample, us (default 1000, max 100000)
 * a5 data offset of u32 delay list (us), a6 count (0 = 1,2,5,10,20,50,100,500,5000)
 * Every pin is restored to its original cfg / pull / latch at the end.
 */
static const u32 def_delays[9] = { 1, 2, 5, 10, 20, 50, 100, 500, 5000 };

s32 op_lines(const struct dbg_op *op, const struct dbg_params *par)
{
	static const u8 def_pins[3] = { PIN(PORT_E, 11), PIN(PORT_E, 12), PIN(PORT_E, 5) };
	const u8 *pins = def_pins;
	const u32 *delays = def_delays;
	u32 npins = 3u, nd = 9u, i, k, j;
	u32 hold = op->a[3] ? op->a[3] : 50u;
	u32 settle = op->a[4] ? op->a[4] : 1000u;
	u32 dmask = op->a[2];
	u32 delays_buf[16];

	if (op->a[1]) {
		pins = pdata(par, op->a[0], op->a[1]);
		npins = op->a[1];
		if (!pins || npins > 8u)
			return RES_BAD_ARGS;
	}
	if (op->a[6]) {
		const u8 *d = pdata(par, op->a[5], op->a[6] * 4u);
		nd = op->a[6];
		if (!d || nd > 16u || (op->a[5] & 3u))
			return RES_BAD_ARGS;
		for (i = 0; i < nd; i++) {
			delays_buf[i] = ((const u32 *)d)[i];
			if (delays_buf[i] > 100000u)
				return RES_BAD_ARGS;
		}
		delays = delays_buf;
	}
	if (hold > 10000u || settle > 100000u)
		return RES_BAD_ARGS;
	for (i = 0; i < npins; i++) {
		if (!pin_allowed(PIN_PORT(pins[i]), PIN_NUM(pins[i])))
			return RES_BAD_ARGS;
		if (PIN_PORT(pins[i]) == PORT_E && PIN_NUM(pins[i]) <= 1u)
			return RES_BAD_ARGS;           /* PE0/PE1 = AT32 UART */
	}

	for (i = 0; i < npins; i++) {
		u32 port = PIN_PORT(pins[i]), pin = PIN_NUM(pins[i]);
		struct pinsave sv;
		u8 *st;
		u32 lv[3];

		if (!budget_left_ms(50u))
			return RES_BUDGET;
		pin_save(port, pin, &sv);
		pio_cfg(port, pin, 0u);
		for (k = 0; k < 3u; k++) {           /* pull: off, up, down */
			pio_pull(port, pin, k);
			udelay(settle);
			lv[k] = pio_in(port, pin);
		}
		st = log_rec(R_LINE_STATIC, 8u);
		if (st) {
			st[0] = (u8)port;
			st[1] = (u8)pin;
			st[2] = (u8)lv[0];
			st[3] = (u8)lv[1];
			st[4] = (u8)lv[2];
			st[5] = (u8)sv.cfg;
			st[6] = (u8)sv.pull;
			st[7] = (u8)sv.dat;
		}

		if (dmask & (1u << i)) {
			for (k = 0; k < 2u; k++) {       /* released with pull off, then pull-up */
				u32 t0, first = 0xFFFFFFFFu, low_drv, lim;
				u32 *r;
				if (!budget_left_ms(30u))
					break;
				pio_cfg(port, pin, 0u);
				pio_pull(port, pin, k);
				udelay(settle);
				/* release #1: time to first '1' with tight polling */
				pio_out(port, pin, 0u);
				pio_cfg(port, pin, 1u);
				udelay(hold);
				low_drv = pio_in(port, pin);
				pio_cfg(port, pin, 0u);
				t0 = t_now();
				lim = 5000u * TICKS_PER_US;
				for (j = 0; j < lim; j++) {
					u32 dt = t_now() - t0;
					if (pio_in(port, pin)) {
						first = dt;
						break;
					}
					if (dt >= lim)
						break;
				}
				/* release #2: level at the requested delays */
				pio_out(port, pin, 0u);
				pio_cfg(port, pin, 1u);
				udelay(hold);
				r = log_rec(R_LINE_RISE, 16u + nd * 12u);
				pio_cfg(port, pin, 0u);
				t0 = t_now();
				for (j = 0; j < nd; j++) {
					u32 lvl, act;
					wait_until(t0, delays[j] * TICKS_PER_US);
					lvl = pio_in(port, pin);
					act = t_now() - t0;
					if (r) {
						r[4 + 3 * j] = delays[j];
						r[5 + 3 * j] = act;
						r[6 + 3 * j] = lvl;
					}
				}
				if (r) {
					((u8 *)r)[0] = (u8)port;
					((u8 *)r)[1] = (u8)pin;
					((u8 *)r)[2] = (u8)k;
					((u8 *)r)[3] = (u8)low_drv;
					r[1] = hold;
					r[2] = first;
					r[3] = nd;
				}
			}
		}
		pin_restore(port, pin, &sv);
	}
	return RES_OK;
}

/* ------------------------------------------------------------------ OP_WATCH
 * a0 duration ms (default 1000), a1 pull for the watched pins (0 off, 1 up, 2 down),
 * a2 PE pin mask (default 1<<5 = PE5), a3 flags: bit0 do not reconfigure (sample as is),
 * a4 max change events logged (default 256, max 1024).
 * Watched pins are made GPIO *inputs* (func 0) and are never driven; they stay inputs.
 * R_WATCH: u32 mask, pull, dur_us, samples, initial_dat, final_dat, n_changes, n_logged;
 *          per watched pin (ascending): u32 pin, rises, falls, min_hi, max_hi, min_lo, max_lo
 *          (ticks of 1/24 us; 0xFFFFFFFF = none); then n_logged x { u32 ticks, u32 dat }.
 */
struct pstat { u32 rises, falls, min_hi, max_hi, min_lo, max_lo, last_t; };
u32 watch_edges[13];   /* rises + falls per PE pin of the last OP_WATCH (for OP_UNPLUG) */

s32 op_watch(const struct dbg_op *op)
{
	static struct pstat ps[13];
	static u32 ev[2 * 1024];
	u32 ms = op->a[0] ? op->a[0] : 1000u;
	u32 pull = op->a[1];
	u32 mask = op->a[2] ? op->a[2] : (1u << 5);
	u32 maxev = op->a[4] ? op->a[4] : 256u;
	u32 i, nw = 0, d0, last, t0, ticks, nchg = 0, nlog = 0, samples = 0, guard;
	u32 *r;

	if (pull > 2u || (mask & ~0x1FFFu) || maxev > 1024u)
		return RES_BAD_ARGS;
	if (mask & 0x3u)                       /* PE0/PE1 are the AT32 UART: never reconfigured */
		return RES_BAD_ARGS;
	if (!budget_left_ms(ms + 5u))
		return RES_BUDGET;
	for (i = 0; i < 13u; i++) {
		ps[i].rises = ps[i].falls = 0u;
		ps[i].min_hi = ps[i].min_lo = 0xFFFFFFFFu;
		ps[i].max_hi = ps[i].max_lo = 0u;
		ps[i].last_t = 0xFFFFFFFFu;         /* no edge seen yet */
		if (mask & (1u << i))
			nw++;
	}
	if (!(op->a[3] & 1u)) {
		for (i = 0; i < 13u; i++)
			if (mask & (1u << i)) {
				pio_pull(PORT_E, i, pull);
				pio_cfg(PORT_E, i, 0u);
			}
		udelay(1000u);
	}
	d0 = last = rd(PE_DAT);
	t0 = t_now();
	ticks = ms * 24000u;
	guard = 2u * ticks + 1000u;          /* >= 2 APB reads per iteration; only a safety net */
	while (--guard) {
		u32 d = rd(PE_DAT), t = t_now() - t0, x;
		samples++;
		if (t >= ticks)
			break;
		x = (d ^ last) & mask;
		if (!x)
			continue;
		nchg++;
		if (nlog < maxev) {
			ev[2 * nlog] = t;
			ev[2 * nlog + 1] = d;
			nlog++;
		}
		for (i = 0; i < 13u; i++) {
			struct pstat *s = &ps[i];
			if (!(x & (1u << i)))
				continue;
			if (s->last_t != 0xFFFFFFFFu) {
				u32 w = t - s->last_t;
				if (d & (1u << i)) {         /* rising: a low phase ended */
					if (w < s->min_lo) s->min_lo = w;
					if (w > s->max_lo) s->max_lo = w;
				} else {
					if (w < s->min_hi) s->min_hi = w;
					if (w > s->max_hi) s->max_hi = w;
				}
			}
			if (d & (1u << i))
				s->rises++;
			else
				s->falls++;
			s->last_t = t;
		}
		last = d;
	}
	for (i = 0; i < 13u; i++)
		watch_edges[i] = ps[i].rises + ps[i].falls;
	r = log_rec(R_WATCH, 32u + nw * 28u + nlog * 8u);
	if (!r)
		return RES_LOG_FULL;
	r[0] = mask;
	r[1] = pull;
	r[2] = udiv(t_now() - t0, TICKS_PER_US);
	r[3] = samples;
	r[4] = d0;
	r[5] = rd(PE_DAT);
	r[6] = nchg;
	r[7] = nlog;
	{
		u32 *q = &r[8];
		for (i = 0; i < 13u; i++) {
			if (!(mask & (1u << i)))
				continue;
			q[0] = i;
			q[1] = ps[i].rises;
			q[2] = ps[i].falls;
			q[3] = ps[i].min_hi;
			q[4] = ps[i].max_hi;
			q[5] = ps[i].min_lo;
			q[6] = ps[i].max_lo;
			q += 7;
		}
		for (i = 0; i < 2u * nlog; i++)
			q[i] = ev[i];
	}
	return RES_OK;
}

/* ------------------------------------------------------------------ OP_PINSET
 * a0 data offset, a1 count (max 16) of 4-byte entries { u8 pin, u8 func, u8 pull, u8 latch }
 * where 0xFF = leave unchanged. Applied latch -> pull -> func, so an output comes up at
 * the requested level. Only PA0-3, PD0-21, PE0-12 are accepted.
 */
s32 op_pinset(const struct dbg_op *op, const struct dbg_params *par)
{
	const u8 *e = pdata(par, op->a[0], op->a[1] * 4u);
	u32 n = op->a[1], i;
	if (!e || n > 16u)
		return RES_BAD_ARGS;
	for (i = 0; i < n; i++) {
		u32 port = PIN_PORT(e[4 * i]), pin = PIN_NUM(e[4 * i]);
		u32 func = e[4 * i + 1], pull = e[4 * i + 2], dat = e[4 * i + 3];
		if (!pin_allowed(port, pin) || (func != 0xFFu && func > 7u) ||
		    (pull != 0xFFu && pull > 2u) || (dat != 0xFFu && dat > 1u))
			return RES_BAD_ARGS;
	}
	for (i = 0; i < n; i++) {
		u32 port = PIN_PORT(e[4 * i]), pin = PIN_NUM(e[4 * i]);
		u32 func = e[4 * i + 1], pull = e[4 * i + 2], dat = e[4 * i + 3];
		if (dat != 0xFFu)
			pio_out(port, pin, dat);
		if (pull != 0xFFu)
			pio_pull(port, pin, pull);
		if (func != 0xFFu)
			pio_cfg(port, pin, func);
		tl_mark(TL_PINSET | i);
	}
	return RES_OK;
}
