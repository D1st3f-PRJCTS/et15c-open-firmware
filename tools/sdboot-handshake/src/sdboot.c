/* sdboot.c - ET15C (Allwinner F1C100s) SD boot0 replacement: perform the stock AT32F425
 * handshake from SRAM, log it into a results block, then return to the BROM FEL routine.
 *
 * Source of every constant: stock bootloader disassembly (analysis/perf/bl.asm, base
 * 0x80000000); the VA is given next to each step.  See README.md for the table.
 *
 * Hard rules: SRAM only (no DRAM/MMU/cache/IRQ), SPI0 (0x01C05000..0x01C05FFF) is never
 * addressed, clocks are never changed (only the UART0 gate/reset bit 20 and PE0/PE1/PE4 pins).
 * Timer2 is borrowed as a 24 MHz time base and restored before returning to FEL.
 *
 * Build-time knobs (-D, see Makefile):
 *   VARIANT      0 rec      : listen only (no TX, PE4 untouched)
 *                1 pe4      : + PE4 out/pull-up/high (bl:0x80000CAC), listen
 *                2 queries  : + 0x16/0x12/0x14/0x26 + 0x23 boot-reason decision, no launch
 *                3 no21     : + launch step 0x25(01), PE4 out/no pull/high; stop (no 0x21, no pulse)
 *                4 full     : + 30 ms, 0x21(01), PE4 low 5 ms, PE4 high  (default)
 *   REASON_POLICY 1 force (default): run the launch steps whatever the 0x23 reason is
 *                0 strict : launch only on 0x1998; on 0x108 send only 0x21(01) (stock USB path)
 *   TIMING_PM    delay_ms() scale in permille: 1000 = nominal ms (default); 147 = stock
 *                delay_ms if the AVS divisor field is really 12 bit (see README, audit §1.5)
 *   REASON_WAIT_MS, REC_LISTEN_MS, POST_LISTEN_MS, PRE_Q_MS, BUDGET_MS: see below.
 */
typedef unsigned int u32;
typedef unsigned short u16;
typedef unsigned char u8;
typedef int s32;

#ifndef VARIANT
#define VARIANT 4
#endif
#ifndef REASON_POLICY
#define REASON_POLICY 1
#endif
#ifndef TIMING_PM
#define TIMING_PM 1000
#endif
#ifndef REASON_WAIT_MS
#define REASON_WAIT_MS 500      /* NOT in stock (stock reads the latch once); how long we wait for the first 0x23 */
#endif
#ifndef REC_LISTEN_MS
#define REC_LISTEN_MS 3000      /* VARIANT 0/1: passive listening time */
#endif
#ifndef POST_LISTEN_MS
#define POST_LISTEN_MS 100      /* listen after the last TX so the AT32 reaction is logged */
#endif
#ifndef PRE_Q_MS
#define PRE_Q_MS 0              /* optional wait between PE4=1 and the first query (stock: LCD init, >=100 ms) */
#endif
#ifndef BUDGET_MS
#define BUDGET_MS 3000          /* soft cap: after this no new query try / wait is started */
#endif

#define DO_PE4     (VARIANT >= 1)
#define DO_QUERIES (VARIANT >= 2)
#define DO_LAUNCH  (VARIANT >= 3)
#define DO_21      (VARIANT >= 4)

#define rd(a)    (*(volatile u32 *)(a))
#define wr(a, v) (*(volatile u32 *)(a) = (u32)(v))

/* ---- registers (all verified against stock: see README) ---- */
#define CCU_PLL_CPU    0x01C20000u
#define CCU_PLL_PERIPH 0x01C20028u
#define CCU_CPU_CFG    0x01C20050u
#define CCU_PLL_LOCK0  0x01C20200u
#define CCU_PLL_LOCK1  0x01C20204u
#define CCU_AHB_APB    0x01C20054u
#define CCU_GATE2      0x01C20068u   /* bl:0x80003F9C: |= 1<<20 (UART0) */
#define CCU_RST2       0x01C202D0u   /* bl:0x80003FC4..0x8000400C: &=~(1<<20), 10 ms, |= (1<<20) */
#define PE_BASE        0x01C20890u   /* bl:0x80000CAC */
#define PE_CFG0        (PE_BASE + 0x00u)
#define PE_DATA        (PE_BASE + 0x10u)
#define PE_PULL0       (PE_BASE + 0x1Cu)
#define TMR2_CTRL      0x01C20C30u
#define TMR2_INTV      0x01C20C34u
#define TMR2_CUR       0x01C20C38u
#define WDT_CTRL       0x01C20CB0u   /* bl:0x80006FB8 feed: 0x14AF */
#define WDT_CFG        0x01C20CB4u
#define WDT_MODE       0x01C20CB8u
#define UART0          0x01C25000u
#define U_THR          0x00u
#define U_DLL          0x00u
#define U_IER          0x04u
#define U_DLH          0x04u
#define U_FCR          0x08u
#define U_LCR          0x0Cu
#define U_MCR          0x10u
#define U_LSR          0x14u
#define U_USR          0x7Cu

#define BAUD           115200u
#define BAUD_TOL_PPM   30000u        /* refuse to transmit if |baud error| exceeds this (3 %) */

/* ---- results block ---- */
#define RES_ADDR       0xAC00u
#define RES_MAGIC      0x31424453u   /* "SDB1" */
#define N_MARKS        12
#define N_FRAMES       16
#define N_EVENTS       112
#define TXLOG_SIZE     0x80

enum { M_START, M_UART, M_PE4, M_Q16, M_Q12, M_Q14, M_Q26, M_REASON, M_TX25, M_PE4B, M_TX21, M_END };
enum { EV_RXB = 1, EV_TXF = 2, EV_PE4 = 3, EV_MARK = 4 };
enum { ST_RUNNING = 0xAA, ST_DONE = 1, ST_ERR_BAUD = 2 };
enum { BR_NONE = 0, BR_LAUNCH = 1, BR_USB = 2, BR_SHUTDOWN = 3, BR_OTHER = 4 };
enum {
	F_TIMER_HW = 1u << 0, F_TIMER_SW = 1u << 1, F_APB_UNCERTAIN = 1u << 2, F_BAUD_REFUSED = 1u << 3,
	F_TX_TIMEOUT = 1u << 4, F_EV_OVERFLOW = 1u << 5, F_FRAME_OVERFLOW = 1u << 6,
	F_TXLOG_OVERFLOW = 1u << 7, F_BUDGET = 1u << 8, F_STATUS_VALID = 1u << 9,
	F_CHARGING = 1u << 10, F_LOWBATT = 1u << 11, F_FORCED = 1u << 12, F_WDT_ENABLED = 1u << 13,
	F_PE4_SET = 1u << 14, F_LAUNCHED = 1u << 15, F_STOCK_SHUTDOWN = 1u << 16,
	F_STOCK_CHARGE = 1u << 17, F_STRICT_SKIP = 1u << 18, F_NO_REASON = 1u << 19,
	F_CLK_RAISED = 1u << 20, F_CLK_LOCK_FAIL = 1u << 21
};

struct slot {            /* 0x40 */
	u8 req, tries, result, reply_cmd;      /* result: 0 not run, 1 ok, 2 timeout, 3 reply rejected (value 0) */
	u32 t_tx, t_rx, len;
	u8 frame[0x30];
};
struct fent {            /* 0x20: every valid frame received (24 data bytes max) */
	u32 ts;
	u8 cmd, len, rsv0, rsv1;
	u8 data[24];
};
struct ev { u32 ts; u8 type, a, b, c; };

struct res {
	u32 magic, version, status, flags;                           /* 0x00 */
	u32 variant, policy, timing_pm, reason_wait_ms;              /* 0x10 */
	u32 cpu_hz, ahb_hz, apb_hz, divisor;                         /* 0x20 */
	s32 baud_err_ppm;                                            /* 0x30 */
	u32 r_pll_cpu, r_pll_periph, r_cpu_cfg;                      /* 0x34 */
	u32 r_ahb_apb, r_gate2, r_rst2, r_pe_cfg0;                   /* 0x40 */
	u32 r_pe_pull0, r_pe_data, r_wdt_ctrl, r_wdt_cfg;            /* 0x50 */
	u32 r_wdt_mode, e_sp, e_lr, e_cpsr;                          /* 0x60 */
	u32 e_sctlr, x_fel_target, t_total, rsv_70;                  /* 0x70 */
	u32 marks[N_MARKS];                                          /* 0x80 */
	u32 reason_first, reason_pre, reason_post, reason_count;     /* 0xB0 */
	u32 t_reason_first, t_reason_last, reason_int_min, reason_int_max; /* 0xC0 */
	u32 branch, stat_byte, ver_u16, rx_bytes;                    /* 0xD0 */
	u32 rx_frames, rx_badsum, lsr_err, key_frames;               /* 0xE0 */
	u32 last_key, tx_bytes, tx_frames, ev_total;                 /* 0xF0 */
	u32 txlog_total, frames_total, ev_rx_dropped, rsv_10c;             /* 0x100 */
	u32 p_pll_cpu, p_pll_periph, p_cpu_cfg, p_ahb_apb;           /* 0x110 regs after our clock raise */
	u32 rsv_120[24];                                             /* 0x120 */
	struct slot slot[4];                                         /* 0x180 */
	u8 txlog[TXLOG_SIZE];                                        /* 0x280 */
	struct fent frames[N_FRAMES];                                /* 0x300 */
	struct ev ev[N_EVENTS];                                      /* 0x500 */
};
_Static_assert(__builtin_offsetof(struct res, marks) == 0x80, "layout");
_Static_assert(__builtin_offsetof(struct res, reason_first) == 0xB0, "layout");
_Static_assert(__builtin_offsetof(struct res, branch) == 0xD0, "layout");
_Static_assert(__builtin_offsetof(struct res, txlog_total) == 0x100, "layout");
_Static_assert(__builtin_offsetof(struct res, slot) == 0x180, "layout");
_Static_assert(__builtin_offsetof(struct res, txlog) == 0x280, "layout");
_Static_assert(__builtin_offsetof(struct res, frames) == 0x300, "layout");
_Static_assert(__builtin_offsetof(struct res, ev) == 0x500, "layout");
_Static_assert(sizeof(struct res) == 0x880, "layout");
#define R ((volatile struct res *)RES_ADDR)
#define RES_SIZE 0x880u

/* ---- context (on the stack: the image has no .bss) ---- */
struct ctx {
	u32 hw, t0, sw, sw_step, wdt_on;
	/* rx parser */
	u32 p_state, p_len, p_idx, p_sum, p_hi;
	u8 p_buf[0x30];
	u32 p_cmd;
	/* latest solicited reply (stock: buffer 0x8001579c + flag 0x800149bc) */
	u32 reply_ready, reply_cmd, reply_len, reply_sum;
	u8 reply[0x30];
	/* latest 0x23 value (stock: halfword 0x800149C4 / ISR bl:0x80003DCC) */
	u32 reason_cur, reason_seen, last_reason_ts;
};

static u32 udiv(u32 n, u32 d)
{
	u32 q = 0, r = 0;
	int i;
	if (!d)
		return 0;
	for (i = 31; i >= 0; i--) {
		r = (r << 1) | ((n >> i) & 1u);
		if (r >= d) {
			r -= d;
			q |= 1u << i;
		}
	}
	return q;
}

/* ---- clock model (same as fw/src/clk.c, dev/payload/soc.h) ---- */
static u32 clk_cpu(void)
{
	static const u8 ptab[4] = { 1, 2, 4, 4 };
	u32 c = rd(CCU_CPU_CFG), p = rd(CCU_PLL_CPU);
	switch ((c >> 16) & 3u) {
	case 0: return 32768u;
	case 1: return 24000000u;
	default: {
		u32 n = ((p >> 8) & 0x1Fu) + 1u, k = ((p >> 4) & 3u) + 1u, m = (p & 3u) + 1u;
		return udiv(24000000u * n * k, m * ptab[(p >> 16) & 3u]);
	}
	}
}
static u32 clk_ahb(u32 *unc)
{
	u32 v = rd(CCU_AHB_APB), src;
	switch ((v >> 12) & 3u) {
	case 0: src = 32768u; break;
	case 1: src = 24000000u; break;
	case 2: src = clk_cpu(); break;
	default: {
		u32 pp = rd(CCU_PLL_PERIPH);
		u32 n = ((pp >> 8) & 0x1Fu) + 1u, k = ((pp >> 4) & 3u) + 1u;
		src = udiv(24000000u * n * k, ((v >> 6) & 3u) + 1u);
		*unc = 1;
		break;
	}
	}
	return src >> ((v >> 4) & 3u);
}
static u32 clk_apb(u32 *unc)
{
	static const u8 t[4] = { 2, 2, 4, 8 };
	return udiv(clk_ahb(unc), t[(rd(CCU_AHB_APB) >> 8) & 3u]);
}


/* ---- clock raise ------------------------------------------------------------------------
 * At SD-boot entry BROM leaves CPU 24 MHz, AHB 12, APB 6 MHz (PLL_PERIPH/PLL_CPU off): UART 115200 is
 * impossible and Timer2 does not count reliably.  We bring up exactly the state BROM FEL itself shows
 * afterwards (dev/session/regs_before.txt) and sunxi-fel's spiflash code writes: PLL_PERIPH 600 MHz
 * (0x80041801), AHB = PLL_PERIPH/3 = 200 MHz, APB = 100 MHz (AHB_APB 0x3180), PLL_CPU 204 MHz
 * (0x80011000), CPU on PLL_CPU.  Order and lock waits as fw/stage_a stock_clock_init_408m(). */
static void spin(u32 n)
{
	volatile u32 i;
	for (i = 0; i < n; i++)
		;
}
static int pll_wait(u32 reg)
{
	u32 i;
	for (i = 0; i < 3000000u; i++)
		if (rd(reg) & (1u << 28))
			return 1;
	return 0;
}
static void clk_raise(void)
{
	u32 unc = 0;
	if (clk_apb(&unc) >= 50000000u)
		return;                                     /* already fast (e.g. entered from a FEL-era state) */
	wr(CCU_PLL_LOCK0, 0x1FFu);
	wr(CCU_PLL_LOCK1, 0x1FFu);
	wr(CCU_CPU_CFG, (rd(CCU_CPU_CFG) & ~0x30000u) | 0x10000u);     /* CPU on OSC24M while PLLs change */
	spin(300);
	wr(CCU_PLL_PERIPH, 0x80041801u);
	spin(300);
	if (!pll_wait(CCU_PLL_PERIPH)) {
		R->flags |= F_CLK_LOCK_FAIL;
		return;                                     /* stay slow: ERR_BAUD path, nothing transmitted */
	}
	wr(CCU_AHB_APB, 0x00003180u);                       /* AHB = PERIPH/3, APB = AHB/2 */
	spin(300);
	wr(CCU_PLL_CPU, (rd(CCU_PLL_CPU) & 0xFFFCE0CCu) | 0x80011000u);   /* 24 MHz * 17 / 2 = 204 MHz */
	if (pll_wait(CCU_PLL_CPU)) {
		wr(CCU_CPU_CFG, (rd(CCU_CPU_CFG) & ~0x30000u) | 0x20000u);
		spin(300);
	} else {
		R->flags |= F_CLK_LOCK_FAIL;
	}
	R->flags |= F_CLK_RAISED;
	R->p_pll_cpu = rd(CCU_PLL_CPU);
	R->p_pll_periph = rd(CCU_PLL_PERIPH);
	R->p_cpu_cfg = rd(CCU_CPU_CFG);
	R->p_ahb_apb = rd(CCU_AHB_APB);
}

/* ---- time base: Timer2 (OSC24M, free running down counter), restored on exit ---- */
static u32 now(struct ctx *c)
{
	if (c->hw)
		return c->t0 - rd(TMR2_CUR);
	c->sw += c->sw_step;
	return c->sw;
}

static void wdt_feed(struct ctx *c)
{
	if (c->wdt_on)
		wr(WDT_CTRL, 0x14AFu);        /* (0xA57 << 1) | 1, same value stock ORs in at bl:0x80006FD0 */
}

/* ---- event / frame logging ---- */
static void ev(struct ctx *c, u32 type, u32 a, u32 b, u32 cc)
{
	u32 n = R->ev_total;
	/* the last 32 slots are reserved for TX/PE4/mark events: raw RX bytes are also in the frame table */
	if (type == EV_RXB && n >= N_EVENTS - 32u) {
		R->ev_rx_dropped++;
		return;
	}
	if (n < N_EVENTS) {
		volatile struct ev *e = &R->ev[n];
		e->ts = now(c);
		e->type = (u8)type;
		e->a = (u8)a;
		e->b = (u8)b;
		e->c = (u8)cc;
		R->ev_total = n + 1;
	} else {
		R->flags |= F_EV_OVERFLOW;
	}
}
static void mark(struct ctx *c, u32 m)
{
	R->marks[m] = now(c);
	ev(c, EV_MARK, m, 0, 0);
}

/* ---- PIO (bl:0x80005964 pio_cfg, 0x800059E8 set, 0x800059FC clr: RMW of DATA) ---- */
static void pe_cfg(u32 pin, u32 func, u32 pull)
{
	u32 a = PE_CFG0 + (pin >> 3) * 4u, sh = (pin & 7u) * 4u;
	u32 pa = PE_PULL0 + (pin >> 4) * 4u, ps = (pin & 15u) * 2u;
	wr(a, rd(a) & ~(0xFu << sh));
	wr(a, rd(a) | ((func & 0xFu) << sh));
	wr(pa, rd(pa) & ~(3u << ps));
	wr(pa, rd(pa) | ((pull & 3u) << ps));
}
static void pe_set(struct ctx *c, u32 pin)
{
	wr(PE_DATA, rd(PE_DATA) | (1u << pin));
	if (pin == 4)
		ev(c, EV_PE4, 1, 0, 0);
}
static void pe_clr(struct ctx *c, u32 pin)
{
	wr(PE_DATA, rd(PE_DATA) & ~(1u << pin));
	if (pin == 4)
		ev(c, EV_PE4, 0, 0, 0);
}

/* ---- frame parser (equivalent of ISR bl:0x80003C94; checksum = 16-bit sum of cmd,len,data) ---- */
static void frame_done(struct ctx *c)
{
	u32 i, ts = now(c), len = c->p_len, cmd = c->p_cmd;
	u32 n = R->frames_total++;
	R->rx_frames++;
	if (n < N_FRAMES) {
		volatile struct fent *f = &R->frames[n];
		f->ts = ts;
		f->cmd = (u8)cmd;
		f->len = (u8)len;
		for (i = 0; i < 24u; i++)
			f->data[i] = (i < len) ? c->p_buf[i] : 0;
	} else {
		R->flags |= F_FRAME_OVERFLOW;
	}
	if (cmd == 0x01u) {                       /* key event, bl:0x80003DB8 */
		R->key_frames++;
		R->last_key = (len >= 2u) ? (((u32)c->p_buf[0] << 8) | c->p_buf[1]) : 0;
	} else if (cmd == 0x23u) {                /* boot reason, bl:0x80003DCC */
		u32 v = (len >= 2u) ? (((u32)c->p_buf[0] << 8) | c->p_buf[1]) : 0;
		if (R->reason_count == 0) {
			R->reason_first = v;
			R->t_reason_first = ts;
			R->reason_int_min = 0xFFFFFFFFu;
		} else {
			u32 d = ts - R->t_reason_last;
			if (d < R->reason_int_min)
				R->reason_int_min = d;
			if (d > R->reason_int_max)
				R->reason_int_max = d;
		}
		R->t_reason_last = ts;
		R->reason_count++;
		c->reason_cur = v;
		c->reason_seen = 1;
	} else {                                  /* solicited reply, sets flag 0x800149BC */
		c->reply_ready = 1;
		c->reply_cmd = cmd;
		c->reply_len = len;
		c->reply_sum = c->p_sum & 0xFFFFu;
		for (i = 0; i < 0x30u; i++)
			c->reply[i] = (i < len && i < 0x2Au) ? c->p_buf[i] : 0;
	}
}

static void parse_byte(struct ctx *c, u32 b)
{
	switch (c->p_state) {
	case 0:
		if (b == 0xAAu)
			c->p_state = 1;
		break;
	case 1:
		if (b == 0x55u)
			c->p_state = 2;
		else if (b != 0xAAu)
			c->p_state = 0;
		break;
	case 2:
		c->p_cmd = b;
		c->p_sum = b;
		c->p_state = 3;
		break;
	case 3:
		c->p_len = b;
		c->p_sum += b;
		c->p_idx = 0;
		c->p_state = (b == 0) ? 5 : 4;
		if (b > 0x2Au) {           /* longer than anything the AT32 sends; resync */
			c->p_state = 0;
			R->rx_badsum++;
		}
		break;
	case 4:
		c->p_buf[c->p_idx++] = (u8)b;
		c->p_sum += b;
		if (c->p_idx >= c->p_len)
			c->p_state = 5;
		break;
	case 5:
		c->p_hi = b;
		c->p_state = 6;
		break;
	default: {
		u32 got = (c->p_hi << 8) | b;
		if (got == (c->p_sum & 0xFFFFu))
			frame_done(c);
		else
			R->rx_badsum++;
		c->p_state = 0;
		break;
	}
	}
}

static void rx_poll(struct ctx *c)
{
	u32 lsr;
	while ((lsr = rd(UART0 + U_LSR)) & 1u) {
		u32 b = rd(UART0 + U_THR) & 0xFFu;
		u32 err = lsr & 0x1Eu;
		R->rx_bytes++;
		if (err)
			R->lsr_err++;
		ev(c, EV_RXB, b, err, 0);
		parse_byte(c, b);
	}
}

static void delay_ticks(struct ctx *c, u32 ticks)
{
	u32 t = now(c);
	while (now(c) - t < ticks) {
		rx_poll(c);
		wdt_feed(c);
	}
}
/* stock delay_ms(n) (bl:0x8000444C), scaled by TIMING_PM; polling the UART all the time (the stock ISR runs concurrently) */
static void delay_ms(struct ctx *c, u32 ms)
{
	delay_ticks(c, ms * 24u * TIMING_PM);
}
/* real milliseconds (our own waits, not stock) */
static void wait_real_ms(struct ctx *c, u32 ms)
{
	delay_ticks(c, ms * 24000u);
}
static int over_budget(struct ctx *c)
{
	if (now(c) > BUDGET_MS * 24000u) {
		R->flags |= F_BUDGET;
		return 1;
	}
	return 0;
}

/* ---- TX (bl:0x80000308 frame builder, bl:0x80003E04 putc polls USR.TFNF) ---- */
static void tx_byte(struct ctx *c, u32 b)
{
	u32 i;
	for (i = 0; i < 400000u && !(rd(UART0 + U_USR) & 2u); i++)
		rx_poll(c);
	if (!(rd(UART0 + U_USR) & 2u)) {
		R->flags |= F_TX_TIMEOUT;
		return;
	}
	wr(UART0 + U_THR, b);
	if (R->txlog_total < TXLOG_SIZE)
		R->txlog[R->txlog_total] = (u8)b;
	else
		R->flags |= F_TXLOG_OVERFLOW;
	R->txlog_total++;
	R->tx_bytes++;
}
static void tx_frame(struct ctx *c, u32 cmd, const u8 *data, u32 len, u32 attempt)
{
	u32 sum = cmd + len, i;
	ev(c, EV_TXF, cmd, len, attempt);
	R->tx_frames++;
	tx_byte(c, 0xAAu);
	tx_byte(c, 0x55u);
	tx_byte(c, cmd);
	tx_byte(c, len);
	for (i = 0; i < len; i++) {
		tx_byte(c, data[i]);
		sum += data[i];
	}
	sum &= 0xFFFFu;
	tx_byte(c, sum >> 8);
	tx_byte(c, sum & 0xFFu);
}

/* ---- query with stock retry/timeout semantics (bl:0x800003BC wait, 0x80000444/4A8/500/678) ----
 * wait: 51 x delay_ms(2) with the flag tested after the first 50 -> ~100 ms (+2 ms) per try.
 * ok_mode 0: reply len > 0 and value > 0 (0x16: u16, 0x12: byte)   -- bl:0x80000470/0x800004D0/0x80000754/0x80000770
 * ok_mode 1: reply len > 0                                         -- bl:0x8000052C/0x800006A8 */
static u32 do_query(struct ctx *c, u32 si, u32 cmd, const u8 *pl, u32 plen, u32 tries,
		    u32 pre_ms, u32 ok_mode, u32 mk)
{
	volatile struct slot *s = &R->slot[si];
	u32 t, ok = 0, k;
	s->req = (u8)cmd;
	for (k = 1; k <= tries; k++) {
		u32 win = 102u * 24u * TIMING_PM;
		if (over_budget(c))
			break;
		c->reply_ready = 0;
		s->tries = (u8)k;
		if (k == 1)
			s->t_tx = now(c);
		tx_frame(c, cmd, pl, plen, k);
		if (pre_ms)
			delay_ms(c, pre_ms);                      /* 0x26: delay_ms(10), bl:0x8000069C */
		t = now(c);
		while (!c->reply_ready && now(c) - t < win) {
			rx_poll(c);
			wdt_feed(c);
		}
		if (c->reply_ready) {
			u32 i, val;
			s->t_rx = now(c);
			s->reply_cmd = (u8)c->reply_cmd;
			s->len = c->reply_len;
			s->frame[0] = 0xAAu;
			s->frame[1] = 0x55u;
			s->frame[2] = (u8)c->reply_cmd;
			s->frame[3] = (u8)c->reply_len;
			for (i = 0; i < 0x2Au && i < c->reply_len; i++)
				s->frame[4 + i] = c->reply[i];
			s->frame[4 + c->reply_len] = (u8)(c->reply_sum >> 8);   /* len <= 0x2A: fits in 0x30 */
			s->frame[5 + c->reply_len] = (u8)c->reply_sum;
			val = (cmd == 0x16u) ? (((u32)c->reply[0] << 8) | c->reply[1]) : c->reply[0];
			if (cmd == 0x16u)
				R->ver_u16 = val;
			if (cmd == 0x12u && c->reply_len > 0) {
				R->stat_byte = val;
				R->flags |= F_STATUS_VALID;
			}
			ok = (c->reply_len > 0) && (ok_mode == 1 || val > 0);
			s->result = ok ? 1 : 3;
			if (ok)
				break;
		} else {
			s->result = 2;
		}
	}
	mark(c, mk);
	return ok;
}

/* busy wait that never touches the UART (it is in reset / gated while this runs) */
static void spin_ms(struct ctx *c, u32 ms)
{
	u32 t = now(c), ticks = ms * 24u * TIMING_PM;
	while (now(c) - t < ticks)
		wdt_feed(c);
}

/* ---- UART0 init like bl:0x80003EF8(0, clk, 115200, 1) but polled (IER=0, no IRQ) ---- */
static void uart_init(struct ctx *c, u32 div)
{
	pe_cfg(0, 5, 0);                                      /* bl:0x80003F50 */
	pe_cfg(1, 5, 0);                                      /* bl:0x80003F60..0x80003F94 */
	wr(CCU_GATE2, rd(CCU_GATE2) | (1u << 20));            /* bl:0x80003F9C */
	wr(CCU_RST2, rd(CCU_RST2) & ~(1u << 20));             /* bl:0x80003FC4 */
	spin_ms(c, 10);                                       /* bl:0x80003FE8 delay_ms(10) */
	wr(CCU_RST2, rd(CCU_RST2) | (1u << 20));             /* bl:0x80003FF0 */
	wr(UART0 + U_IER, 0);                                 /* stock: 3 (RX IRQ) -- we poll */
	wr(UART0 + U_FCR, 0x37u);                             /* bl:0x80004024 */
	wr(UART0 + U_MCR, 0);                                 /* bl:0x80004034 */
	wr(UART0 + U_LCR, rd(UART0 + U_LCR) | 0x80u);         /* bl:0x80004054 */
	wr(UART0 + U_DLL, div & 0xFFu);
	wr(UART0 + U_DLH, (div >> 8) & 0xFFu);
	wr(UART0 + U_LCR, rd(UART0 + U_LCR) & ~0x80u);
	wr(UART0 + U_LCR, (rd(UART0 + U_LCR) & ~0x1Fu) | 3u); /* bl:0x800040B0: 8N1 */
	while (rd(UART0 + U_LSR) & 1u)                        /* drop stale bytes */
		(void)rd(UART0 + U_THR);
}

u32 sdboot_main(u32 e_sp, u32 e_lr)
{
	struct ctx c;
	static const u8 challenge[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0 }; /* bl:0x80012E9C */
	static const u8 zero1[1] = { 0 };
	static const u8 one1[1] = { 1 };
	u32 i, apb, div, baud_ok = 1, unc = 0, t_ctrl, t_intv, cpsr, sctlr, ppm = 0;
	u32 launch = 0, ok;

	for (i = 0; i < sizeof(struct ctx); i++)
		((volatile u8 *)&c)[i] = 0;
	for (i = 0; i < RES_SIZE / 4u; i++)
		((volatile u32 *)RES_ADDR)[i] = 0;
	R->magic = RES_MAGIC;
	R->version = 1;
	R->status = ST_RUNNING;
	R->variant = VARIANT;
	R->policy = REASON_POLICY;
	R->timing_pm = TIMING_PM;
	R->reason_wait_ms = REASON_WAIT_MS;
	R->e_sp = e_sp;
	R->e_lr = e_lr;
	__asm__ volatile("mrs %0, cpsr" : "=r"(cpsr));
	__asm__ volatile("mrc p15, 0, %0, c1, c0, 0" : "=r"(sctlr));
	R->e_cpsr = cpsr;
	R->e_sctlr = sctlr;
	R->x_fel_target = (sctlr & (1u << 13)) ? 0xFFFF0020u : 0x00000020u;
	R->reason_int_min = 0;

	R->r_pll_cpu = rd(CCU_PLL_CPU);
	R->r_pll_periph = rd(CCU_PLL_PERIPH);
	R->r_cpu_cfg = rd(CCU_CPU_CFG);
	R->r_ahb_apb = rd(CCU_AHB_APB);
	R->r_gate2 = rd(CCU_GATE2);
	R->r_rst2 = rd(CCU_RST2);
	R->r_pe_cfg0 = rd(PE_CFG0);
	R->r_pe_pull0 = rd(PE_PULL0);
	R->r_pe_data = rd(PE_DATA);
	R->r_wdt_ctrl = rd(WDT_CTRL);
	R->r_wdt_cfg = rd(WDT_CFG);
	R->r_wdt_mode = rd(WDT_MODE);
	if (R->r_wdt_mode & 1u) {
		c.wdt_on = 1;                 /* only feed it if somebody enabled it before us */
		R->flags |= F_WDT_ENABLED;
	}

	clk_raise();
	R->cpu_hz = clk_cpu();
	R->ahb_hz = clk_ahb(&unc);
	apb = clk_apb(&unc);
	R->apb_hz = apb;
	if (unc)
		R->flags |= F_APB_UNCERTAIN;
	div = udiv(apb + 8u * BAUD, 16u * BAUD);       /* stock uses floor((cpu/4)/baud/16); same value at stock clocks */
	R->divisor = div;
	if (div == 0 || div > 0xFFFFu) {
		baud_ok = 0;
	} else {
		u32 act = udiv(apb, 16u * div);
		u32 d = act > BAUD ? act - BAUD : BAUD - act;
		ppm = udiv(d * 1000u, BAUD / 1000u);
		R->baud_err_ppm = (act > BAUD) ? (s32)ppm : -(s32)ppm;
		if (ppm > BAUD_TOL_PPM)
			baud_ok = 0;
	}

	/* time base */
	t_ctrl = rd(TMR2_CTRL);
	t_intv = rd(TMR2_INTV);
	wr(TMR2_CTRL, 0);
	wr(TMR2_INTV, 0xFFFFFFFFu);
	wr(TMR2_CTRL, (1u << 2) | (1u << 1));
	for (i = 0; i < 100000u && (rd(TMR2_CTRL) & 2u); i++)
		;
	wr(TMR2_CTRL, (1u << 2) | 1u);
	c.t0 = rd(TMR2_CUR);
	for (i = 0; i < 20000u; i++)
		if (c.t0 - rd(TMR2_CUR) > 240u) {
			c.hw = 1;
			break;
		}
	if (c.hw) {
		R->flags |= F_TIMER_HW;
	} else {
		u32 cpu = R->cpu_hz ? R->cpu_hz : 24000000u;
		c.sw_step = udiv(24u * 32u * 1000000u, cpu);   /* ~32 CPU cycles per now() call */
		if (c.sw_step == 0)
			c.sw_step = 1;
		R->flags |= F_TIMER_SW;
	}
	c.t0 = rd(TMR2_CUR);
	mark(&c, M_START);

	if (!baud_ok) {                                   /* never transmit at a wrong rate */
		R->flags |= F_BAUD_REFUSED;
		R->status = ST_ERR_BAUD;
		goto out;
	}

	uart_init(&c, div);
	mark(&c, M_UART);

	if (DO_PE4) {                                     /* bl:0x80000CAC..0x80000CCC */
		pe_cfg(4, 1, 1);                          /* output, pull-up */
		pe_set(&c, 4);
		R->flags |= F_PE4_SET;
		mark(&c, M_PE4);
	}
	if (PRE_Q_MS)
		wait_real_ms(&c, PRE_Q_MS);

	if (!DO_QUERIES) {
		wait_real_ms(&c, REC_LISTEN_MS);
		goto finish;
	}

	/* bl:0x80000D14 -> 0x80000744: 0x16 (<=5 tries), then 0x12 (<=5 tries) */
	do_query(&c, 0, 0x16u, zero1, 1, 5, 0, 0, M_Q16);
	do_query(&c, 1, 0x12u, zero1, 1, 5, 0, 0, M_Q12);
	/* bl:0x80000D18 -> 0x80000500: 0x14 (<=5 tries) */
	do_query(&c, 2, 0x14u, zero1, 1, 5, 0, 1, M_Q14);
	/* bl:0x80000D20 -> 0x80000678: 0x26 + 01..0F 00, delay_ms(10), single try */
	do_query(&c, 3, 0x26u, challenge, 16, 1, 10, 1, M_Q26);

	if (R->flags & F_STATUS_VALID) {
		if (R->stat_byte & 0x20u)
			R->flags |= F_CHARGING | F_STOCK_CHARGE;   /* stock would show the charge screen (PE4 low, wait for Power) */
		if ((R->stat_byte & 0x0Fu) <= 1u)
			R->flags |= F_LOWBATT;                     /* stock: low-battery screen, 0x21(00) after 10 polls: NOT replicated */
	}

	/* wait (our addition) until the AT32 has sent its unsolicited 0x23 boot-reason frame */
	if (REASON_WAIT_MS) {
		u32 t = now(&c);
		while (!c.reason_seen && now(&c) - t < REASON_WAIT_MS * 24000u && !over_budget(&c)) {
			rx_poll(&c);
			wdt_feed(&c);
		}
	}
	/* bl:0x80000D7C..0x80000DB0: read, if !=0 clear + delay_ms(50) + re-read */
	R->reason_pre = c.reason_cur;
	if (!c.reason_seen)
		R->flags |= F_NO_REASON;
	c.reason_cur = 0;
	delay_ms(&c, 50);
	R->reason_post = c.reason_cur;
	if (R->reason_pre == 0)
		R->branch = BR_SHUTDOWN;                  /* stock: 0x21(00) and hang -- NOT replicated */
	else if (R->reason_post == 0x108u)
		R->branch = BR_USB;
	else if (R->reason_post == 0x1998u)
		R->branch = BR_LAUNCH;
	else
		R->branch = BR_OTHER;
	if (R->branch == BR_SHUTDOWN)
		R->flags |= F_STOCK_SHUTDOWN;
	mark(&c, M_REASON);

	if (!DO_LAUNCH)
		goto finish;

	launch = (R->branch == BR_LAUNCH);
	if (!launch) {
		if (REASON_POLICY) {
			launch = 1;
			R->flags |= F_FORCED;
		} else {
			R->flags |= F_STRICT_SKIP;
			if (R->branch == BR_USB && DO_21 && !over_budget(&c))
				tx_frame(&c, 0x21u, one1, 1, 1);    /* bl:0x80000DB4..0x80000DB8: stock USB path first action */
		}
	}
	if (!launch)
		goto finish;

	/* ---- launch path bl:0x80000A00 ---- */
	tx_frame(&c, 0x25u, one1, 1, 1);                  /* bl:0x80000A08  0x25(01)             */
	mark(&c, M_TX25);
	pe_cfg(4, 1, 0);                                  /* bl:0x80000A20  PE4 out, pull REMOVED */
	pe_set(&c, 4);                                    /* bl:0x80000A2C  PE4 = 1               */
	R->flags |= F_PE4_SET;
	mark(&c, M_PE4B);
	if (DO_21) {
		wdt_feed(&c);                             /* bl:0x80000A30                         */
		delay_ms(&c, 30);                         /* bl:0x80000A38                         */
		tx_frame(&c, 0x21u, one1, 1, 1);          /* bl:0x80000A40  0x21(01)              */
		mark(&c, M_TX21);
		pe_clr(&c, 4);                            /* bl:0x80000A4C  PE4 = 0               */
		delay_ms(&c, 5);                          /* bl:0x80000A54                         */
		pe_set(&c, 4);                            /* bl:0x80000A60  PE4 = 1 (stays)       */
	}
	R->flags |= F_LAUNCHED;

finish:
	if (POST_LISTEN_MS)
		wait_real_ms(&c, POST_LISTEN_MS);
	R->status = ST_DONE;
out:
	mark(&c, M_END);
	R->t_total = now(&c);
	/* give the timer back exactly as found (never leave it running if it was not) */
	wr(TMR2_CTRL, 0);
	wr(TMR2_INTV, t_intv);
	wr(TMR2_CTRL, t_ctrl & ~1u);
	if (t_ctrl & 1u)
		wr(TMR2_CTRL, t_ctrl);
	ok = R->status;
	return ok;
}
