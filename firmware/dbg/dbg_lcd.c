/* dbg_lcd.c - standalone LCD variant of the debug monitor (out/dbg_lcd.bin @ 0x80600000).
 *
 * For the one experiment the FEL monitor cannot do: the AT32 only leaves its USB/charging
 * state when USB is unplugged, and then the host is gone. This image runs OP_UNPLUG (see
 * dbg_unplug.c) on its own and draws every phase and the final result on the LCD in large
 * text, using fw/src/lcd.c, fb.c, font.c (polled: no IRQ, no MMU, no caches). The RAM log at
 * 0x80150000 is written as usual, in case FEL comes back without a power cycle.
 *
 * Parameters: if a valid parameter block with ops[0].id == OP_UNPLUG sits at 0x80140000
 * (dbg.py lcd-unplug writes one), its arguments are used; otherwise built-in defaults:
 * wait 120 s for "USB unplugged" (S & 0x20 clears) or "Power held", full stock handshake +
 * launch, 3 s line timeline, 40 TWI probes 500 ms apart, ID read, 1 s PE5 watch.
 * At the end: holding Power for 2 s sends 0x21(00) (the stock power-off command, as m2 does).
 */
#include "mon.h"
#include "../src/fb.h"
#include "../src/lcd.h"
#include "../src/irq.h"
#include "../src/mmu.h"
#include "../src/timer.h"

/* ---- stubs for fw/src code: no IRQs, no MMU in this build ---- */
void irq_register(uint32_t irq, irq_fn_t fn) { (void)irq; (void)fn; }
void irq_enable(uint32_t irq) { (void)irq; }
void dcache_clean_range(uint32_t addr, uint32_t len) { (void)addr; (void)len; }

static u32 ms_last_ticks, ms_acc_ticks, ms_acc;
uint32_t timer_ms(void)
{
	u32 t = t_now();
	ms_acc_ticks += t - ms_last_ticks;
	ms_last_ticks = t;
	while (ms_acc_ticks >= 24000u) {
		ms_acc_ticks -= 24000u;
		ms_acc++;
	}
	return ms_acc;
}

/* ---- tiny formatting ---- */
static char *put_s(char *d, const char *s) { while (*s) *d++ = *s++; *d = 0; return d; }
static char *put_hex(char *d, u32 v, u32 n)
{
	static const char h[] = "0123456789ABCDEF";
	while (n--)
		*d++ = h[(v >> (4u * n)) & 0xFu];
	*d = 0;
	return d;
}
static char *put_dec(char *d, u32 v)
{
	char t[12];
	u32 n = 0;
	do {
		u32 q = udiv(v, 10u);
		t[n++] = (char)('0' + (v - q * 10u));
		v = q;
	} while (v);
	while (n)
		*d++ = t[--n];
	*d = 0;
	return d;
}

/* ---- screen ---- */
static struct {
	u32 phase, secs_left, pe_dat, tl_ms, try_n, try_st, last_draw, final_s_poll;
	s32 S, reason;
	const struct unplug_sum *sum;
} ui;

static u32 y;

static void line(const char *s, u32 color, u32 scale)
{
	fb_draw_str(8u, y, s, color, COL_BLACK, scale);
	y += 8u * scale + 6u;
}

static const char *phase_name(u32 p)
{
	switch (p) {
	case 0: return "START";
	case PROG_UNPLUG_WAIT: return "WAIT TRIGGER";
	case PROG_LAUNCH: return "STOCK LAUNCH";
	case PROG_TIMELINE: return "LINE TIMELINE";
	case PROG_TWI_TRY: return "TWI PROBE 0x70";
	default: return "DONE";
	}
}

static void draw(void)
{
	char b[48], *p;
	s32 S = ui.sum ? ui.sum->s_last : a32_status;
	s32 r = ui.sum ? ui.sum->r_last : a32_reason;

	fb_clear(COL_BLACK);
	y = 8u;
	line("ET15C DBG", COL_YELLOW, 3u);
	p = put_s(b, "PH ");
	put_s(p, phase_name(ui.phase));
	line(b, COL_WHITE, 2u);

	p = put_s(b, "AT32 S=");
	if (S < 0) {
		put_s(p, "?? NO REPLY");
	} else {
		p = put_hex(p, (u32)S, 2u);
		put_s(p, (S & 0x20) ? " USB/CHG" : " BATTERY");
	}
	line(b, (S >= 0 && (S & 0x20)) ? COL_ACCENT : COL_GREEN, 2u);
	p = put_s(b, "BOOT ");
	if (r < 0) {
		put_s(p, "---- (none)");
	} else {
		p = put_hex(p, (u32)r, 4u);
		put_s(p, r == 0x1998 ? " RUN" : r == 0x0108 ? " USB MODE" : r == 0 ? " OFF" : " ?");
	}
	line(b, r == 0x1998 ? COL_GREEN : COL_ACCENT, 2u);

	if (ui.phase == PROG_UNPLUG_WAIT) {
		y += 10u;
		line("UNPLUG USB", COL_CYAN, 3u);
		line("or HOLD POWER", COL_CYAN, 2u);
		p = put_s(b, "T-");
		p = put_dec(p, ui.secs_left);
		put_s(p, "s");
		line(b, COL_WHITE, 3u);
	}
	if (ui.phase >= PROG_TIMELINE && ui.phase != PROG_DONE) {
		p = put_s(b, "SCL");
		p = put_dec(p, (ui.pe_dat >> 11) & 1u);
		p = put_s(p, " SDA");
		p = put_dec(p, (ui.pe_dat >> 12) & 1u);
		p = put_s(p, " VS");
		p = put_dec(p, (ui.pe_dat >> 5) & 1u);
		line(b, COL_WHITE, 2u);
	}
	if (ui.phase == PROG_TWI_TRY) {
		p = put_s(b, "TRY ");
		p = put_dec(p, ui.try_n + 1u);
		p = put_s(p, " ST ");
		p = put_hex(p, ui.try_st >> 8, 2u);
		p = put_s(p, "/");
		put_hex(p, ui.try_st & 0xFFu, 2u);
		line(b, COL_WHITE, 2u);
	}
	if (ui.sum) {
		const struct unplug_sum *u = ui.sum;
		u32 i, n;
		p = put_s(b, "TRIG ");
		put_s(p, u->trigger == 1 ? "USB OUT" : u->trigger == 2 ? "POWER KEY" :
		      u->trigger == 3 ? "TIMEOUT" : "NONE");
		line(b, COL_WHITE, 2u);
		if (u->flags & 8u) {
			p = put_s(b, "ACK @");
			p = put_dec(p, udiv(u->t_ack_ms, 1000u));
			p = put_s(p, ".");
			p = put_dec(p, udiv(u->t_ack_ms - udiv(u->t_ack_ms, 1000u) * 1000u, 100u));
			put_s(p, "s");
			line(b, COL_GREEN, 3u);
		} else {
			line("NO ACK", COL_RED, 3u);
			p = put_s(b, "TRIES ");
			p = put_dec(p, u->attempts);
			p = put_s(p, " ST ");
			p = put_hex(p, u->last_start, 2u);
			p = put_s(p, "/");
			put_hex(p, u->last_addr, 2u);
			line(b, COL_WHITE, 2u);
		}
		p = put_s(b, "END SCL");
		p = put_dec(p, (u->lines_end >> 11) & 1u);
		p = put_s(p, " SDA");
		put_dec(p, (u->lines_end >> 12) & 1u);
		line(b, COL_WHITE, 2u);
		p = put_s(b, "PE5 EDGES ");
		put_dec(p, u->pe5_edges);
		line(b, u->pe5_edges > 2u ? COL_GREEN : COL_WHITE, 2u);
		if (u->flags & 16u) {
			n = (u32)u->id_len - 8u;
			if (n > sizeof(u->id))
				n = sizeof(u->id);
			line("ID:", COL_GREEN, 2u);
			for (i = 0; i < n; i += 19u) {
				u32 k;
				for (k = 0; k < 19u && i + k < n; k++) {
					u8 c = u->id[i + k];
					b[k] = (c >= 0x20u && c < 0x7Fu) ? (char)c : '.';
				}
				b[k] = 0;
				line(b, COL_GREEN, 2u);
			}
		} else if (u->flags & 8u) {
			p = put_s(b, "ID FAIL STEP ");
			put_dec(p, (u32)(-u->id_len));
			line(b, COL_RED, 2u);
		}
		y += 6u;
		line("HOLD POWER 2s=OFF", COL_MUTED, 2u);
	}
	fb_present(0);
	ui.last_draw = timer_ms();
}

void mon_progress(u32 what, u32 a, u32 b)
{
	u32 changed = (what != ui.phase);
	ui.phase = what;
	switch (what) {
	case PROG_UNPLUG_WAIT: ui.secs_left = a; break;
	case PROG_TIMELINE: ui.tl_ms = a; ui.pe_dat = b; break;
	case PROG_TWI_TRY: ui.try_n = a; ui.try_st = b; break;
	case PROG_DONE: ui.sum = (const struct unplug_sum *)a; break;
	default: break;
	}
	if (changed || timer_ms() - ui.last_draw >= 400u)
		draw();
}

/* ---- main ---- */
static struct dbg_params defpar;

static void power_off(void)
{
	static const u8 zero = 0u;
	u32 i;
	lcd_set_backlight(0u);
	for (i = 0; i < 3u; i++) {
		a32_send(0x21u, &zero, 1u);
		mdelay(20u);
	}
	for (;;)
		;
}

void lcd_main(u32 cpsr, u32 sp, u32 lr);

void lcd_main(u32 cpsr, u32 sp, u32 lr)
{
	const struct dbg_params *par = (const struct dbg_params *)DBG_PARAM_ADDR;
	struct dbg_op op;
	u32 hold = 0, hold_t = 0, k;

	if (!mon_begin(cpsr, sp, lr, 0x4C434400u, 0u))
		for (;;)
			;
	mon_set_status(ST_OK);
	ms_last_ticks = t_now();
	fb_init();
	lcd_init(fb_therm_front_addr(), fb_ui_front_addr());
	ui.S = ui.reason = -1;
	draw();

	if (par->magic == DBG_PARAM_MAGIC && par->version == DBG_VERSION && par->n_ops >= 1u &&
	    par->ops[0].id == OP_UNPLUG) {
		op = par->ops[0];
	} else {
		par = &defpar;
		op.id = OP_UNPLUG;
		op.a[0] = 120u;                       /* s to wait for the trigger */
		op.a[1] = (1u << 6) | (1u << 4);      /* UF_KEY | UF_APP_PINS */
		op.a[2] = 3000u;
		op.a[3] = 40u | (500u << 16);
		op.a[4] = 500u;
		op.a[5] = 100000u;
		op.a[6] = 0u;
	}
	(void)mon_run_op(0u, &op, par);
	if (!ui.sum)
		mon_progress(PROG_DONE, 0u, 0u);
	draw();

	/* results stay on screen; poll the AT32 status every 2 s, Power held 2 s -> off */
	a32_key = 0u;
	ui.final_s_poll = timer_ms();
	for (;;) {
		u32 now = timer_ms();
		a32_poll();
		if (now - ui.final_s_poll >= 2000u) {
			static const u8 zero = 0u;
			a32_send(0x12u, &zero, 1u);
			ui.final_s_poll = now;
			for (k = 0; k < 50u; k++) {
				udelay(1000u);
				a32_poll();
			}
			if (ui.sum)
				((struct unplug_sum *)ui.sum)->s_last = a32_status;
			draw();
		}
		if ((a32_key & 0xFFu) == 0x40u && ((a32_key >> 8) == 0x04u || (a32_key >> 8) == 0x06u)) {
			if (!hold) {
				hold = 1u;
				hold_t = now;
			} else if (now - hold_t >= 2000u) {
				power_off();
			}
		} else {
			hold = 0u;
		}
	}
}
