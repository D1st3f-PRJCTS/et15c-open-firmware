/* m3 boot flow: stock AT32 handshake, USB/charging "hold Power" gate, launch sequence,
 * PE5 readiness, stock sensor settle + 19-step init over hardware TWI0, frame path arming.
 * Everything here is blocking; m3_idle() keeps the AT32 UART drained, samples PE5 and
 * refreshes the HUD while waiting. */
#include "boot3.h"
#include "soc.h"
#include "gpio.h"
#include "timer.h"
#include "at32.h"
#include "sensor.h"
#include "fb.h"

#define PE5_PIN 5u
#define HOLD_MIN_MS 300u
#define PE5_READY_EDGES 4u
#define PE5_WAIT_MS 6000u
#define PE5_FIRST_WAIT_MS 3000u   /* no PE5 activity within this after launch -> HOLD POWER fallback */

static struct m3_status ms;
static uint32_t pe5_snap_edges;
static uint32_t pe5_snap_ms;
static uint32_t hud_last_ms;
static uint32_t bg_done_a[2];

/* ---------------------------------------------------------------- text helpers */

static char *put_s(char *d, const char *s)
{
	while (*s)
		*d++ = *s++;
	return d;
}

static char *put_hex(char *d, uint32_t v, uint32_t digits)
{
	static const char hx[] = "0123456789ABCDEF";
	while (digits--)
		*d++ = hx[(v >> (digits * 4u)) & 0xFu];
	return d;
}

static char *put_dec(char *d, uint32_t v)
{
	char t[11];
	uint32_t n = 0u;
	if (v == 0u)
		t[n++] = '0';
	while (v) {
		uint32_t q = udiv32(v, 10u);
		t[n++] = (char)('0' + (v - q * 10u));
		v = q;
	}
	while (n)
		*d++ = t[--n];
	return d;
}

static void put_line(uint32_t y, const char *s, uint32_t fg, uint32_t bg)
{
	char b[24];
	uint32_t i = 0u;
	while (s[i] && i < 20u) {
		b[i] = s[i];
		i++;
	}
	while (i < 20u)
		b[i++] = ' ';
	b[20] = '\0';
	fb_draw_str(0u, y, b, fg, bg, 2u);
}

/* ---------------------------------------------------------------- HUD */

static const char *stage_name(void)
{
	switch (ms.stage) {
	case M3_ST_AT32:    return "HANDSHAKE";
	case M3_ST_HOLD:    return "HOLD POWER";
	case M3_ST_BOOTRSN: return "BOOT REASON";
	case M3_ST_LAUNCH:  return "LAUNCHING";
	case M3_ST_PE5:     return "WAIT PE5";
	case M3_ST_SETTLE:  return "SETTLING";
	case M3_ST_I2C:     return "I2C INIT";
	case M3_ST_RUN:     return "WAIT FRAME";
	case M3_ST_FAIL:    return "NO I2C ANSWER";
	default:            return "...";
	}
}

void m3_draw_boot_hud(void)
{
	const struct at32_state *a = at32_get_state();
	const struct sensor_state *s = sensor_get_state();
	char l[40];
	char *p;
	uint32_t back = fb_ui_back_addr();
	uint32_t i, y = 98u;
	uint32_t fg = COL_YELLOW, bg = COL_PANEL;
	int need_bg = 1;

	for (i = 0u; i < 2u; i++)
		if (bg_done_a[i] == back)
			need_bg = 0;
	if (need_bg) {
		fb_fill_rect(0u, 0u, LCD_W, LCD_H, COL_PANEL);
		bg_done_a[(bg_done_a[0] == 0u) ? 0u : 1u] = back;
	}

	put_line(6u, "ET15C-M3 BOOT", COL_ACCENT, COL_PANEL);

	/* big stage banner (scale 3: 13 chars max) */
	if (ms.stage == M3_ST_HOLD) {
		fg = COL_BLACK;
		bg = COL_YELLOW;
	} else if (ms.stage == M3_ST_FAIL) {
		fg = COL_WHITE;
		bg = COL_RED;
	}
	{
		const char *n = stage_name();
		char b[16];
		uint32_t k = 0u;
		while (n[k] && k < 13u) {
			b[k] = n[k];
			k++;
		}
		while (k < 13u)
			b[k++] = ' ';
		b[13] = '\0';
		fb_fill_rect(0u, 32u, LCD_W, 32u, bg);
		fb_draw_str(4u, 36u, b, fg, bg, 3u);
	}

	if (ms.stage == M3_ST_HOLD) {
		if (ms.hold_ms == 0u) {
			p = put_s(l, "PRESS+HOLD POWER");
		} else {
			p = put_s(l, "HELD ");
			p = put_dec(p, ms.hold_ms);
			p = put_s(p, " MS");
		}
		*p = '\0';
		put_line(74u, l, COL_WHITE, COL_PANEL);
	} else {
		p = put_s(l, "T+ ");
		p = put_dec(p, udiv32(timer_ms() - ms.t_start_ms, 1000u));
		p = put_s(p, " S");
		*p = '\0';
		put_line(74u, l, COL_MUTED, COL_PANEL);
	}

	/* AT32 */
	p = put_s(l, "AT32 S=");
	if (a->batt_valid) {
		p = put_hex(p, a->batt_raw, 2u);
		p = put_s(p, (a->batt_raw & 0x20u) ? " USB" : " BAT");
	} else {
		p = put_s(p, "-- NONE");
	}
	*p = '\0';
	put_line(y, l, COL_WHITE, COL_PANEL);
	y += 22u;

	p = put_s(l, "BR=");
	if (a->boot_reason_valid)
		p = put_hex(p, a->boot_reason, 4u);
	else
		p = put_s(p, "NONE");
	p = put_s(p, " HS=");
	for (i = 0u; i < 4u; i++)
		*p++ = (ms.hs_mask & (1u << i)) ? '1' : '0';
	*p = '\0';
	put_line(y, l, COL_WHITE, COL_PANEL);
	y += 22u;

	p = put_s(l, "LAUNCH ");
	p = put_s(p, ms.launched ? "DONE" : "NO");
	*p = '\0';
	put_line(y, l, ms.launched ? COL_GREEN : COL_MUTED, COL_PANEL);
	y += 22u;

	p = put_s(l, "PE5 ");
	p = put_dec(p, ms.pe5_hz);
	p = put_s(p, "/S N=");
	p = put_dec(p, ms.pe5_edges);
	*p = '\0';
	put_line(y, l, ms.pe5_hz ? COL_GREEN : COL_MUTED, COL_PANEL);
	y += 22u;

	p = put_s(l, "I2C STEP ");
	p = put_dec(p, s->init_step);
	p = put_s(p, "/19 A");
	p = put_dec(p, s->init_attempt);
	*p = '\0';
	put_line(y, l, COL_WHITE, COL_PANEL);
	y += 22u;

	p = put_s(l, "STAT=");
	p = put_hex(p, s->init_stat, 2u);
	p = put_s(p, " F=");
	p = put_dec(p, s->init_ftep);
	p = put_s(p, s->init_to ? " TMO" : " ---");
	*p = '\0';
	put_line(y, l, s->init_state == 3u ? COL_RED : COL_WHITE, COL_PANEL);
	y += 22u;

	p = put_s(l, "ERR=");
	p = put_dec(p, s->init_errs);
	p = put_s(p, " REC=");
	p = put_dec(p, sensor_m3_recover_count());
	p = put_s(p, " L=");
	p = put_hex(p, s->twi_lcr, 2u);
	*p = '\0';
	put_line(y, l, COL_WHITE, COL_PANEL);
	y += 22u;

	{
		/* module ID string (35 chars): 17 after "ID:", the rest on the next line */
		uint32_t k = 0u, n = 0u;
		p = put_s(l, "ID:");
		if (!s->id_str[0]) {
			p = put_s(p, "--");
		} else {
			while (s->id_str[k] && k < 17u)
				*p++ = s->id_str[k++];
		}
		*p = '\0';
		put_line(y, l, COL_CYAN, COL_PANEL);
		y += 22u;
		p = l;
		while (s->id_str[k] && n < 20u) {
			*p++ = s->id_str[k++];
			n++;
		}
		*p = '\0';
		put_line(y, l, COL_CYAN, COL_PANEL);
		y += 22u;
	}

	{
		/* per init step: o answered, n no answer (tolerated), X failed, > running, . pending */
		uint32_t k;
		for (k = 1u; k <= 20u; k++) {
			uint8_t r = s->step_res[k];
			*(l + k - 1u) = r == 1u ? 'o' : r == 2u ? 'n' : r == 3u ? 'X' :
			                (k == s->init_step && s->init_state == 1u) ? '>' : '.';
		}
		l[20] = '\0';
		put_line(y, l, COL_GREEN, COL_PANEL);
		y += 22u;
	}

	p = put_s(l, "E5=");
	p = put_dec(p, s->vsync_irqs);
	p = put_s(p, " FR=");
	p = put_dec(p, s->frames);
	p = put_s(p, " D=");
	p = put_dec(p, s->dma_errs);
	*p = '\0';
	put_line(y, l, COL_WHITE, COL_PANEL);
	y += 22u;

	/* last frame failure: which wait timed out and the DMA / SPI status words */
	p = put_s(l, "FS");
	p = put_dec(p, s->frm_stage);
	p = put_s(p, " P");
	p = put_hex(p, s->frm_dma_pend & 0xFFu, 2u);
	p = put_s(p, " B");
	p = put_hex(p, s->frm_bc & 0xFFFFFFu, 6u);
	p = put_s(p, " I");
	p = put_hex(p, s->frm_isr & 0xFFFu, 3u);
	*p = '\0';
	put_line(y, l, s->frm_stage ? COL_RED : COL_MUTED, COL_PANEL);
	y += 22u;
	p = put_s(l, "C:");
	p = put_hex(p, s->frm_cfg, 8u);
	p = put_s(p, " S:");
	p = put_hex(p, s->frm_fsr & 0xFFFFu, 4u);
	*p = '\0';
	put_line(y, l, s->frm_stage ? COL_RED : COL_MUTED, COL_PANEL);
	y += 22u;
	p = put_s(l, "T:");
	p = put_hex(p, s->frm_tcr, 8u);
	p = put_s(p, " F:");
	p = put_hex(p, s->frm_fcr & 0xFFFFu, 4u);
	*p = '\0';
	put_line(y, l, s->frm_stage ? COL_RED : COL_MUTED, COL_PANEL);
	y += 22u;

	if (ms.stage == M3_ST_FAIL || ms.stage == M3_ST_RUN)
		put_line(y, "OK = RETRY I2C INIT", COL_ACCENT, COL_PANEL);
	else
		put_line(y, "", COL_WHITE, COL_PANEL);
}

/* ---------------------------------------------------------------- idle hook */

/* The module's frame-ready signal is a ~15 us HIGH strobe every 40..320 ms (device measurement):
 * level polling misses most of them. PE5 is therefore an EINT input (function 6, rising edge,
 * IRQ NOT enabled) and its pending bit is polled and cleared: one count per strobe. */
static void pe5_eint_config(void)
{
	pio_cfg(PORT_E, PE5_PIN, 6u);
	pio_pull(PORT_E, PE5_PIN, 0u);
	wr(PIO_PE_EINT_CFG0, rd(PIO_PE_EINT_CFG0) & ~(0xFu << 20));   /* mode 0: rising edge */
	wr(PIO_PE_EINT_DEB, rd(PIO_PE_EINT_DEB) | 1u);
	wr(PIO_PE_EINT_CTL, rd(PIO_PE_EINT_CTL) & ~(1u << PE5_PIN));
	wr(PIO_PE_EINT_STA, 1u << PE5_PIN);
}

static void pe5_sample(void)
{
	uint32_t now;
	if (rd(PIO_PE_EINT_STA) & (1u << PE5_PIN)) {
		wr(PIO_PE_EINT_STA, 1u << PE5_PIN);
		if (ms.launched)
			ms.pe5_edges++;
	}
	now = timer_ms();
	if ((now - pe5_snap_ms) >= 1000u) {
		ms.pe5_hz = ms.pe5_edges - pe5_snap_edges;
		pe5_snap_edges = ms.pe5_edges;
		pe5_snap_ms = now;
	}
}

static void m3_idle(void)
{
	uint32_t now;
	at32_poll();
	pe5_sample();
	now = timer_ms();
	if ((now - hud_last_ms) >= 200u) {
		hud_last_ms = now;
		m3_draw_boot_hud();
		fb_present(0);
	}
}

static void m3_wait(uint32_t msec)
{
	uint32_t t0 = timer_ms();
	while ((timer_ms() - t0) < msec)
		m3_idle();
}

/* ---------------------------------------------------------------- boot flow */

/* SD-boot hand-over: fw/spl/spl.c leaves its results block (sdboot layout) at SRAM 0xAC00 after it did the
 * clock raise, DRAM init, the stock AT32 handshake AND the launch (0x25 / 0x21 / PE4 pulse) and loaded us.
 * Doing the handshake/launch twice could confuse the AT32, so in that case we only import its results. */
#define SPL_RES          0xAC00u
#define SPL_RES_MAGIC    0x31424453u      /* "SDB1" at +0x00 */
#define SPL_MAGIC        0x314C5053u      /* "SPL1" at +0x120 */
#define SPL_STAGE_JUMP   11u

static int spl_handover(void)
{
	volatile uint32_t *r = (volatile uint32_t *)SPL_RES;
	return r[0] == SPL_RES_MAGIC && r[0x120u / 4u] == SPL_MAGIC && r[0x124u / 4u] == SPL_STAGE_JUMP &&
	       r[0x128u / 4u] == 0u;
}

static void spl_import(void)
{
	volatile uint32_t *r = (volatile uint32_t *)SPL_RES;
	uint32_t flags = r[0x0Cu / 4u];
	uint32_t reason = r[0xB0u / 4u] ? r[0xB0u / 4u] : r[0xB4u / 4u];
	int sv = (flags & (1u << 9)) ? 1 : 0;

	at32_m3_import(r[0xD4u / 4u], sv, reason, !(flags & (1u << 19)), r[0xD8u / 4u]);
	ms.hs_mask = (uint8_t)((r[0xD8u / 4u] ? 1u : 0u) | (sv ? 2u : 0u) | ((flags & (1u << 15)) ? 0xCu : 0u));
	r[0x120u / 4u] = 0u;                    /* consumed: a later FEL-started run must not trust stale data */
}

static void handshake(void)
{
	static const uint8_t zero = 0u;
	static const uint8_t chal[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0 };

	ms.stage = M3_ST_AT32;
	m3_wait(30u);                         /* listen before the first command */
	at32_m3_pe4_init();
	if (at32_m3_query(0x16u, &zero, 1u, 100u, 5u, m3_idle))
		ms.hs_mask |= 1u;
	if (at32_m3_query(0x12u, &zero, 1u, 100u, 5u, m3_idle))
		ms.hs_mask |= 2u;
	if (at32_m3_query(0x14u, &zero, 1u, 100u, 5u, m3_idle))
		ms.hs_mask |= 4u;
	if (at32_m3_query(0x26u, chal, 16u, 100u, 5u, m3_idle))
		ms.hs_mask |= 8u;
}

/* fallback only: wait for a Power hold of >= 300 ms (frames 0x0640) */
static void wait_power_hold(void)
{
	ms.stage = M3_ST_HOLD;
	for (;;) {
		const struct at32_state *a = at32_get_state();

		m3_idle();
		ms.hold_ms = at32_power_held_ms(0u) ? (timer_ms() - a->pwr_since_ms) : 0u;
		if (at32_power_held_ms(HOLD_MIN_MS)) {
			ms.hold_seen = 1u;
			return;
		}
	}
}

static void sensor_stage(void)
{
	const struct sensor_state *s;

	ms.stage = M3_ST_I2C;
	(void)sensor_m3_run_init(m3_idle);
	s = sensor_get_state();
	if (s->init_state == 2u)
		ms.stage = M3_ST_RUN;
	else
		ms.stage = M3_ST_FAIL;
	/* arm the frame path in either case: if the module streams, frames show up anyway */
	sensor_m3_arm_frames();
}

void m3_boot(void)
{
	const struct at32_state *a;
	uint32_t t0;

	for (t0 = 0u; t0 < sizeof(ms); t0++)
		((uint8_t *)&ms)[t0] = 0u;
	ms.t_start_ms = timer_ms();
	hud_last_ms = ms.t_start_ms;
	pe5_snap_ms = ms.t_start_ms;
	/* PE5 is only ever an input here (frame sync), never driven */
	pe5_eint_config();

	at32_m3_begin();
	if (spl_handover()) {
		spl_import();
		a = at32_get_state();
		ms.charging = (a->batt_valid && (a->batt_raw & 0x20u)) ? 1u : 0u;
		ms.launched = 1u;
	} else {
		handshake();

		a = at32_get_state();
		ms.charging = (a->batt_valid && (a->batt_raw & 0x20u)) ? 1u : 0u;

		/* The stock handshake alone starts the module (device-proven, no Power hold needed). */
		ms.stage = M3_ST_BOOTRSN;
		(void)at32_m3_wait_boot_reason(500u, m3_idle);

		ms.stage = M3_ST_LAUNCH;
		at32_m3_launch(m3_idle);
		ms.launched = 1u;
	}
	ms.pe5_edges = 0u;
	pe5_snap_edges = 0u;

	/* stock readiness signal: frame-sync activity on PE5, polled as a GPIO input (never driven) */
	ms.stage = M3_ST_PE5;
	t0 = timer_ms();
	while (ms.pe5_edges < PE5_READY_EDGES && (timer_ms() - t0) < PE5_FIRST_WAIT_MS)
		m3_idle();

	if (ms.pe5_edges < PE5_READY_EDGES) {
		/* Fallback: no PE5 activity. The AT32 may be in USB/charging mode where only a long
		 * Power press starts the app (stock bootloader). Ask for it and redo the launch. */
		wait_power_hold();
		ms.stage = M3_ST_LAUNCH;
		at32_m3_launch(m3_idle);
		ms.pe5_edges = 0u;
		pe5_snap_edges = 0u;
		ms.stage = M3_ST_PE5;
		t0 = timer_ms();
		while (ms.pe5_edges < PE5_READY_EDGES && (timer_ms() - t0) < PE5_WAIT_MS)
			m3_idle();
	}
	/* Power may still be held: that hold must not count as the power-off gesture. From now
	 * on the exemption ends with the release frame or 400 ms without hold frames. */
	at32_power_ignore(1, 0);

	/* stock: bus/SPI1/DMA init, then 1000 ms before the first command */
	ms.stage = M3_ST_SETTLE;
	sensor_m3_hw_init();
	m3_wait(1000u);

	sensor_stage();
}

/* OK key: run the sensor part again (bus recovery first) */
void m3_retry_sensor(void)
{
	sensor_m3_recover();
	sensor_stage();
}

const struct m3_status *m3_get_status(void)
{
	return &ms;
}
