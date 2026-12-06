/* dbg_main.c - ET15C FEL debug monitor: entry, time base, log, pins, clocks, snapshot.
 *
 * Runs from DRAM after Stage A, called by `sunxi-fel exe 0x80100000`, returns to FEL.
 * Never touches: SPI0 (0x01C05000), USB OTG, INTC, PLLs / clock dividers, CP15, vectors,
 * SRAM (except the entry push). Only enables bus gates/resets of TWI0 and UART0 when an
 * operation needs them. Every wait is bounded by Timer2 *and* by an iteration cap.
 */
#include "mon.h"

static struct dbg_log_hdr *g_hdr;
static u8 *g_log;
static u32 g_used, g_max;
static u32 g_t0, g_budget_ticks;
static u32 g_tmr_ctrl, g_tmr_intv;

/* ------------------------------------------------------------------ math */
u32 udiv(u32 n, u32 d)
{
	u32 q = 0, r = 0;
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

/* ------------------------------------------------------------------ time */
u32 t_now(void)
{
	return g_t0 - rd(TMR2_CUR);
}

u32 t_us(void)
{
	return udiv(t_now(), TICKS_PER_US);
}

void wait_until(u32 t_start, u32 ticks)
{
	/* Each iteration performs one APB read (>> 1 tick of 41.7 ns at 408 MHz), so the guard
	 * only matters if Timer2 stopped counting; it keeps every wait finite. */
	u32 guard = ticks * 4u + 256u;
	while ((t_now() - t_start) < ticks && --guard)
		tl_poll();
}

void udelay(u32 us)
{
	wait_until(t_now(), us * TICKS_PER_US);
}

void mdelay(u32 ms)
{
	while (ms--)
		udelay(1000u);
}

int budget_left_ms(u32 need_ms)
{
	u32 now = t_now();
	if (need_ms > DBG_BUDGET_MAX || now >= g_budget_ticks)
		return 0;
	return (g_budget_ticks - now) >= need_ms * 24000u;
}

void budget_extend_ms(u32 ms)
{
	if (ms > 170000u)
		ms = 170000u;
	g_budget_ticks = ms * 24000u;      /* measured from entry, like the normal budget */
}

/* progress hook: the standalone LCD build (dbg_lcd.c) overrides it */
__attribute__((weak)) void mon_progress(u32 what, u32 a, u32 b)
{
	(void)what;
	(void)a;
	(void)b;
}

static int timer_start(void)
{
	u32 i, c0;
	g_tmr_ctrl = rd(TMR2_CTRL);
	g_tmr_intv = rd(TMR2_INTV);
	wr(TMR2_CTRL, 0u);
	wr(TMR2_INTV, 0xFFFFFFFFu);
	wr(TMR2_CTRL, (1u << 2) | (1u << 1));          /* OSC24M, reload */
	for (i = 0; i < 100000u && (rd(TMR2_CTRL) & 2u); i++)
		;
	wr(TMR2_CTRL, (1u << 2) | 1u);                 /* OSC24M, continuous, enable */
	c0 = rd(TMR2_CUR);
	g_t0 = c0;
	for (i = 0; i < 20000u; i++)
		if (c0 - rd(TMR2_CUR) > 48u)
			return 1;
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

/* ------------------------------------------------------------------ log */
void *log_rec(u32 type, u32 len)
{
	u32 sz = 8u + ((len + 3u) & ~3u);
	u32 *h, i;
	if (len > 0xFFFFu || g_used + sz > g_max) {
		g_hdr->flags |= HF_LOG_FULL;
		return 0;
	}
	h = (u32 *)(g_log + g_used);
	h[0] = type | (len << 16);
	h[1] = t_us();
	for (i = 0; i < ((len + 3u) >> 2); i++)
		h[2 + i] = 0u;
	g_used += sz;
	g_hdr->used = g_used;
	g_hdr->n_records++;
	return &h[2];
}

void log_info(u32 key, u32 val)
{
	u32 *p = log_rec(R_INFO, 8u);
	if (p) {
		p[0] = key;
		p[1] = val;
	}
}

void log_event(u32 ev, u32 val)
{
	u32 *p = log_rec(R_EVENT, 8u);
	if (p) {
		p[0] = ev;
		p[1] = val;
	}
}

void log_err(u32 code, u32 a, u32 b)
{
	u32 *p = log_rec(R_ERR, 12u);
	if (p) {
		p[0] = code;
		p[1] = a;
		p[2] = b;
	}
}

void log_regblk(u32 base, u32 count)
{
	u32 *p = log_rec(R_REGBLK, 8u + count * 4u);
	u32 i;
	if (!p)
		return;
	p[0] = base;
	p[1] = count;
	for (i = 0; i < count; i++)
		p[2 + i] = rd(base + i * 4u);
}

static void log_skip(u32 base, u32 count, u32 reason)
{
	u32 *p = log_rec(R_SKIP, 12u);
	if (p) {
		p[0] = base;
		p[1] = count;
		p[2] = reason;
	}
}

static void log_pins(void)
{
	u32 *p = log_rec(R_PINS, 16u);
	if (p) {
		p[0] = rd(PE_CFG0);
		p[1] = rd(PE_CFG1);
		p[2] = rd(PE_DAT);
		p[3] = rd(PE_PULL0);
	}
}

/* ------------------------------------------------------------------ pins */
#ifndef DBG_LCD_BUILD      /* the LCD build links fw/src/gpio.c (identical pio_cfg/pio_pull) */
void pio_cfg(u32 port, u32 pin, u32 func)
{
	u32 a = PORT_REG(port) + (pin >> 3) * 4u, sh = (pin & 7u) * 4u;
	wr(a, (rd(a) & ~(0xFu << sh)) | ((func & 0xFu) << sh));
}

void pio_pull(u32 port, u32 pin, u32 pull)
{
	u32 a = PORT_REG(port) + 0x1Cu + (pin >> 4) * 4u, sh = (pin & 15u) * 2u;
	wr(a, (rd(a) & ~(3u << sh)) | ((pull & 3u) << sh));
}
#endif

void pio_out(u32 port, u32 pin, u32 val)
{
	u32 a = PORT_REG(port) + 0x10u;
	if (val)
		wr(a, rd(a) | (1u << pin));
	else
		wr(a, rd(a) & ~(1u << pin));
}

u32 pio_in(u32 port, u32 pin)
{
	return (rd(PORT_REG(port) + 0x10u) >> pin) & 1u;
}

u32 pio_get_cfg(u32 port, u32 pin)
{
	return (rd(PORT_REG(port) + (pin >> 3) * 4u) >> ((pin & 7u) * 4u)) & 0xFu;
}

u32 pio_get_pull(u32 port, u32 pin)
{
	return (rd(PORT_REG(port) + 0x1Cu + (pin >> 4) * 4u) >> ((pin & 15u) * 2u)) & 3u;
}

u32 pio_get_dat(u32 port, u32 pin)
{
	return pio_in(port, pin);
}

/* ------------------------------------------------------------------ clocks (fw/src/clk.c) */
#ifndef DBG_LCD_BUILD      /* the LCD build links fw/src/clk.c itself */
u32 clk_cpu_hz(void)
{
	static const u8 ptab[4] = { 1, 2, 4, 4 };
	u32 cfg = rd(CCU_CPU_CFG);
	u32 src = (cfg >> 16) & 3u;
	u32 p, n, k, m;
	if (src == 0u)
		return 32768u;
	if (src == 1u)
		return 24000000u;
	p = rd(CCU_PLL_CPU);
	n = ((p >> 8) & 0x1Fu) + 1u;
	k = ((p >> 4) & 3u) + 1u;
	m = (p & 3u) + 1u;
	return udiv(24000000u * n * k, m * ptab[(p >> 16) & 3u]);
}

static u32 clk_ahb_hz(void)
{
	u32 v = rd(CCU_AHB_APB);
	u32 src;
	switch ((v >> 12) & 3u) {
	case 0u: src = 32768u; break;
	case 1u: src = 24000000u; break;
	case 2u: src = clk_cpu_hz(); break;
	default: {
		u32 pp = rd(CCU_PLL_PERIPH);
		u32 n = ((pp >> 8) & 0x1Fu) + 1u;
		u32 k = ((pp >> 4) & 3u) + 1u;
		src = udiv(24000000u * n * k, ((v >> 6) & 3u) + 1u);
		break;
	}
	}
	return src >> ((v >> 4) & 3u);
}

u32 clk_apb_hz(void)
{
	static const u8 t[4] = { 2, 2, 4, 8 };
	return udiv(clk_ahb_hz(), t[(rd(CCU_AHB_APB) >> 8) & 3u]);
}
#endif

/* ------------------------------------------------------------------ params */
const u8 *pdata(const struct dbg_params *p, u32 off, u32 len)
{
	if (off > DBG_DATA_SIZE || len > DBG_DATA_SIZE - off)
		return 0;
	return &p->data[off];
}

/* ------------------------------------------------------------------ snapshot */
s32 op_snapshot(const struct dbg_op *op)
{
	u32 force = op->a[0] & 1u;
	u32 g2 = rd(CCU_BUS_GATE2), r2 = rd(CCU_BUS_RST2);

	log_regblk(CCU_BASE, 28u);              /* 0x000..0x06C: PLLs, CPU/AHB/APB, gates 0-2 */
	log_regblk(CCU_BASE + 0x100u, 1u);      /* DRAM gate */
	log_regblk(CCU_BASE + 0x2C0u, 5u);      /* bus soft resets 0..2 (0x2C0..0x2D0) */
	log_regblk(PIO_BASE, 54u);              /* ports A..F: CFG0-3, DAT, DRV0-1, PULL0-1 */
	log_regblk(PIO_BASE + 0x200u, 24u);     /* EINT banks PD/PE/PF: CFG0-3, CTL, STA, DEB */
	/* A peripheral whose bus gate is off or which is held in reset is not read unless
	 * forced: on sun4i-family parts such reads return 0, but we do not rely on it. */
	if (force || ((g2 & GATE2_TWI0) && (r2 & GATE2_TWI0)))
		log_regblk(TWI0_BASE, 9u);
	else
		log_skip(TWI0_BASE, 9u, 1u);
	if (force || ((g2 & GATE2_UART0) && (r2 & GATE2_UART0))) {
		log_regblk(UART0_BASE + U_LCR, 3u);  /* LCR, MCR, LSR (no RBR read: would pop RX) */
		log_regblk(UART0_BASE + U_USR, 1u);
	} else {
		log_skip(UART0_BASE, 0x20u, 1u);
	}
	log_regblk(TMR2_CTRL, 3u);
	return RES_OK;
}

/* ------------------------------------------------------------------ main */
static u32 read_sctlr(void)
{
	u32 v;
	__asm__ volatile("mrc p15, 0, %0, c1, c0, 0" : "=r"(v));
	return v;
}

static u32 read_midr(void)
{
	u32 v;
	__asm__ volatile("mrc p15, 0, %0, c0, c0, 0" : "=r"(v));
	return v;
}

static __attribute__((unused)) int params_ok(const struct dbg_params *p)
{
	if (p->magic != DBG_PARAM_MAGIC || p->version != DBG_VERSION)
		return 0;
	if (p->n_ops > DBG_MAX_OPS)
		return 0;
	return 1;
}

/* Header, log and Timer2 set-up shared by the FEL entry (dbg_main) and the standalone LCD
 * build (dbg_lcd.c). Returns 0 if Timer2 does not count (header status ST_TIMER_DEAD). */
int mon_begin(u32 entry_cpsr, u32 entry_sp, u32 entry_lr, u32 seq, u32 log_max)
{
	u32 i;
	g_hdr = (struct dbg_log_hdr *)DBG_LOG_ADDR;
	g_log = (u8 *)DBG_LOG_ADDR;
	for (i = 0; i < sizeof(*g_hdr) / 4u; i++)
		((volatile u32 *)g_hdr)[i] = 0u;
	if (log_max < 0x1000u || log_max > DBG_LOG_MAX)
		log_max = DBG_LOG_MAX;
	g_max = log_max;
	g_used = sizeof(*g_hdr);

	g_hdr->magic = DBG_LOG_MAGIC;
	g_hdr->version = DBG_VERSION;
	g_hdr->seq = seq;
	g_hdr->status = ST_RUNNING;
	g_hdr->used = g_used;
	g_hdr->entry_cpsr = entry_cpsr;
	g_hdr->entry_sp = entry_sp;
	g_hdr->entry_lr = entry_lr;
	g_hdr->sctlr = read_sctlr();
	g_hdr->midr = read_midr();
	g_hdr->cpu_hz = clk_cpu_hz();
	g_hdr->apb_hz = clk_apb_hz();
	g_budget_ticks = DBG_BUDGET_DEF * 24000u;

	if (!timer_start()) {
		g_hdr->status = ST_TIMER_DEAD;
		timer_restore();
		return 0;
	}
	g_hdr->flags |= HF_TIMER_OK;
	return 1;
}

void mon_set_status(u32 st)
{
	g_hdr->status = st;
}

/* run one op with its R_OP_BEGIN / R_OP_END / R_PINS records and timeline marks */
s32 mon_run_op(u32 i, const struct dbg_op *op, const struct dbg_params *p)
{
	u32 t0 = t_us(), k;
	s32 res;
	u32 *b = log_rec(R_OP_BEGIN, 8u + 4u * DBG_OP_ARGS);
	if (b) {
		b[0] = i;
		b[1] = op->id;
		for (k = 0; k < DBG_OP_ARGS; k++)
			b[2 + k] = op->a[k];
	}
	if (!budget_left_ms(1u)) {
		log_event(EV_BUDGET_STOP, i);
		return RES_BUDGET;
	}
	tl_mark(TL_OP_BEGIN | i);
	/* Ops that do not drive the watched lines themselves get the change recorder. */
	if ((p->flags & PF_TL_AUTO) &&
	    (op->id == OP_AT32 || op->id == OP_DELAY || op->id == OP_NOP))
		tl_auto(1u, p->tl_mask ? p->tl_mask : TL_MASK_DEF);
	switch (op->id) {
	case OP_NOP:       res = RES_OK; break;
	case OP_SNAPSHOT:  res = op_snapshot(op); break;
	case OP_AT32:      res = op_at32(op, p); break;
	case OP_LINES:     res = op_lines(op, p); break;
	case OP_TWI:       res = op_twi(op, p); break;
	case OP_BB:        res = op_bb(op, p); break;
	case OP_WATCH:     res = op_watch(op); break;
	case OP_PINSET:    res = op_pinset(op, p); break;
	case OP_TWI_RETRY: res = op_twi_retry(op, p); break;
	case OP_UNPLUG:    res = op_unplug(op, p); break;
	case OP_SPIFRAME:  res = op_spiframe(op); break;
	case OP_SENSORINIT: res = op_sensorinit(op); break;
	case OP_DELAY: {
		u32 ms = op->a[0];
		res = RES_OK;
		if (!budget_left_ms(ms)) {
			res = RES_BUDGET;
			break;
		}
		log_event(EV_DELAY, ms);
		mdelay(ms);
		break;
	}
	default:           res = RES_BAD_ARGS; break;
	}
	tl_auto(0u, 0u);
	tl_mark(TL_OP_END | i);
	log_pins();
	{
		u32 *e = log_rec(R_OP_END, 16u);
		if (e) {
			e[0] = i;
			e[1] = op->id;
			e[2] = (u32)res;
			e[3] = t_us() - t0;
		}
	}
	g_hdr->ops_done = i + 1u;
	return res;
}

#ifndef DBG_LCD_BUILD
void dbg_main(u32 entry_cpsr, u32 entry_sp, u32 entry_lr);

void dbg_main(u32 entry_cpsr, u32 entry_sp, u32 entry_lr)
{
	const struct dbg_params *p = (const struct dbg_params *)DBG_PARAM_ADDR;
	u32 i, budget_ms;

	if (!mon_begin(entry_cpsr, entry_sp, entry_lr, p->seq, p->log_max))
		return;
	if (!params_ok(p)) {
		g_hdr->status = ST_BAD_PARAMS;
		g_hdr->elapsed_us = t_us();
		timer_restore();
		return;
	}
	budget_ms = p->budget_ms;
	if (budget_ms == 0u)
		budget_ms = DBG_BUDGET_DEF;
	if (budget_ms > DBG_BUDGET_MAX)
		budget_ms = DBG_BUDGET_MAX;
	g_budget_ticks = budget_ms * 24000u;

	g_hdr->status = ST_OK;
	for (i = 0; i < p->n_ops; i++) {
		s32 res = mon_run_op(i, &p->ops[i], p);
		if (res == RES_BUDGET) {
			g_hdr->status = ST_BUDGET;
			break;
		}
	}
	g_hdr->elapsed_us = t_us();
	timer_restore();
}
#endif
