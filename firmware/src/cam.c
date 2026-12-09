#include <stddef.h>
#include "cam.h"
#include "soc.h"
#include "gpio.h"
#include "irq.h"
#include "timer.h"
#include "dma.h"
#include "spi1.h"
#include "defe.h"
#include "lcd.h"
#include "fb.h"
#include "mmu.h"
#include "i2cbb.h"
#include "at32.h"

#define MOD_ADDR 0x70u
#define WARM_FRAMES 2u                /* first captures after the module starts streaming are dropped */
#define HDR_WORDS (0x1600u / 4u)

struct cam cam;

/* layout contract with tests/emu_m3.py (fixed first block + exported offsets of the later fields) */
_Static_assert(offsetof(struct cam, frames) == 0x00 && offsetof(struct cam, strobes) == 0x04 &&
               offsetof(struct cam, captured) == 0x08 && offsetof(struct cam, skipped) == 0x0C &&
               offsetof(struct cam, dma_err) == 0x10 && offsetof(struct cam, bad_frames) == 0x14 &&
               offsetof(struct cam, calib_count) == 0x18 && offsetof(struct cam, script_done) == 0x1C &&
               offsetof(struct cam, cmds_done) == 0x20 && offsetof(struct cam, cmds_fail) == 0x24 &&
               offsetof(struct cam, state) == 0x28 && offsetof(struct cam, gap_ms) == 0x2C &&
               offsetof(struct cam, qn) == 0x30 && offsetof(struct cam, i2c_recov) == 0x34 &&
               offsetof(struct cam, last_strobe_ms) == 0x38, "cam probe block layout");
const volatile uint32_t cam_layout[6] = {
	offsetof(struct cam, calib_stall_last_ms), offsetof(struct cam, calib_interval_last_ms),
	offsetof(struct cam, calib_avg10_ms), offsetof(struct cam, marks), offsetof(struct cam, learned), offsetof(struct cam, yuv_order),
};

static volatile uint8_t cap_state;    /* 0 idle, 1 SPI/NDMA payload running */
static volatile uint8_t disp_pending;
static uint8_t cap_idx, disp_idx, defe_idx;
static volatile uint8_t pub_idx = 0xFFu;   /* raw buffer of the PUBLISHED frame (cam.pub): never captured into, so photo, markers and the learner always see an intact frame */
static volatile uint8_t defe_active;
static uint32_t cap_t0_ticks, cap_t0_ms, defe_t0_ms, defe_dst;
static uint32_t warm_left = WARM_FRAMES;
static uint32_t x_fail_run;
static uint8_t cur_valid;                  /* a module command is in flight: no capture (SPI) meanwhile */
static uint32_t cap_hold = 1u;             /* no captures until the init script has finished (device: I2C fails while frames are clocked out) */
static uint8_t show_enabled;
static uint32_t prev_hdr[HDR_WORDS];
static uint32_t stall_hdr[HDR_WORDS];
static uint8_t stall_hdr_valid, was_stalled;
static struct cam_pub snap;
static volatile uint32_t pub_seq;
static uint32_t fps_t0_ms, fps_frames0, fps_strobes0;

static uint32_t raw_addr(uint32_t idx)
{
	return idx == 2u ? RAW_FRAME2_ADDR : idx ? RAW_FRAME1_ADDR : RAW_FRAME0_ADDR;
}

static uint32_t ticks(void)
{
	return (uint32_t)timer_ticks_24m();
}

void cam_mark(uint32_t m)
{
	if (m < MK_COUNT && cam.marks[m] == 0xFFFFFFFFu)
		cam.marks[m] = timer_ms();
}

/* ---- float header values -> tenths of a degree, without soft-float ---- */
static int32_t f32_to_tenths(uint32_t bits)
{
	uint32_t sign = (bits >> 31) & 1u;
	uint32_t exp_raw = (bits >> 23) & 0xFFu;
	uint32_t mant = bits & 0x7FFFFFu;
	int32_t exp;
	uint64_t val;

	if (exp_raw == 0u || exp_raw == 0xFFu)
		return 0;
	mant |= (1u << 23);
	exp = (int32_t)exp_raw - 127 - 23;
	val = (uint64_t)mant * 10ULL;
	if (exp >= 0) {
		if (exp > 16)
			return sign ? -9999 : 9999;
		val <<= (uint32_t)exp;
	} else {
		uint32_t sh = (uint32_t)(-exp);
		if (sh >= 40u)
			return 0;
		val = (val + (1ULL << (sh - 1u))) >> sh;
	}
	return sign ? -(int32_t)val : (int32_t)val;
}

static uint16_t clamp_u16(int32_t v, int32_t lo, int32_t hi)
{
	if (v < lo)
		return (uint16_t)lo;
	if (v > hi)
		return (uint16_t)hi;
	return (uint16_t)v;
}

static uint16_t center_prev_raw;
static uint8_t center_have_prev;

/* frame sanity + statistics from the raw 0x31600-byte frame (sec_sensor.md 1.8 / 1.9); 0 = reject */
static int snap_frame(uint32_t buf_addr, struct cam_pub *o)
{
	const uint8_t *raw = (const uint8_t *)(uintptr_t)buf_addr;
	const uint8_t *tp = raw + 0x1600u;
	const volatile uint32_t *hdr32 = (const volatile uint32_t *)(uintptr_t)buf_addr;
	uint32_t s = 0u;
	uint16_t avg;
	int32_t ta = f32_to_tenths(hdr32[0x0470u / 4u]);
	int32_t tb = f32_to_tenths(hdr32[0x0474u / 4u]);

	/* header floats must be plausible temperatures (-100 .. +2000 C), min <= max */
	if (ta < -1000 || ta > 20000 || tb < -1000 || tb > 20000 || ta > tb + 5)
		return 0;
	s += (uint32_t)(tp[0xBF40u] | ((uint16_t)tp[0xBF41u] << 8));
	s += (uint32_t)(tp[0xBF42u] | ((uint16_t)tp[0xBF43u] << 8));
	s += (uint32_t)(tp[0xC0C0u] | ((uint16_t)tp[0xC0C1u] << 8));
	s += (uint32_t)(tp[0xC0C2u] | ((uint16_t)tp[0xC0C3u] << 8));
	avg = (uint16_t)(s >> 2);
	if (center_have_prev)
		avg = (uint16_t)(((uint32_t)center_prev_raw + avg) >> 1);
	center_prev_raw = avg;
	center_have_prev = 1u;
	{
		int32_t d = (int32_t)avg - 3200;
		int32_t num = d * 10 + (d >= 0 ? 32 : -32);
		o->center_x10 = num / 64 + cam.cfg.comp_x10;
	}
	o->min_x10 = ta + cam.cfg.comp_x10;
	o->max_x10 = tb + cam.cfg.comp_x10;
	{
		int32_t xb = (int32_t)hdr32[0x047Cu / 4u];
		int32_t yb = (int32_t)hdr32[0x0480u / 4u];
		int32_t xa = (int32_t)hdr32[0x0484u / 4u];
		int32_t ya = (int32_t)hdr32[0x0488u / 4u];
		o->min_x = clamp_u16((xa * (int32_t)THERM_W) / 1000, 4, (int32_t)THERM_W - 5);
		o->min_y = clamp_u16(1 + (ya * (int32_t)THERM_H) / 1000, 8, 412);
		o->max_x = clamp_u16((xb * (int32_t)THERM_W) / 1000, 4, (int32_t)THERM_W - 5);
		o->max_y = clamp_u16(1 + (yb * (int32_t)THERM_H) / 1000, 8, 412);
	}
	o->raw_addr = buf_addr;
	return 1;
}

/* ---- header change tracking (looking for a shutter / NUC flag) ---- */
static void track_header(uint32_t buf_addr)
{
	const volatile uint32_t *h = (const volatile uint32_t *)(uintptr_t)buf_addr;
	uint32_t i, diff = 0;

	for (i = 0; i < HDR_WORDS; i++) {
		uint32_t v = h[i];
		if (v != prev_hdr[i])
			diff++;
		prev_hdr[i] = v;
	}
	cam.hdr_diff_words = diff;
	if (was_stalled && stall_hdr_valid) {              /* first frame after a stall vs the last one before it */
		uint32_t n = 0;
		for (i = 0; i < HDR_WORDS; i++) {
			if (prev_hdr[i] != stall_hdr[i]) {
				if (n < 4u) {
					cam.hdr_stall_diff[n][0] = i * 4u;
					cam.hdr_stall_diff[n][1] = prev_hdr[i];
				}
				n++;
			}
		}
		cam.hdr_stall_diff_n = n;
		was_stalled = 0u;
	}
}

/* ---- capture ---- */
static void capture_finish(void)
{
	int done;

	if (!cap_state)
		return;
	done = spi1_rx_dma_done();
	if (!done && (timer_ms() - cap_t0_ms) < 100u)
		return;
	spi1_rx_dma_end(done);
	spi1_cs_high();
	cap_state = 0u;
	if (!done) {
		cam.dma_err++;
		return;
	}
	cam.cap_ticks_last = ticks() - cap_t0_ticks;
	if (cam.cap_ticks_last > cam.cap_ticks_max)
		cam.cap_ticks_max = cam.cap_ticks_last;
	dcache_inv_range(raw_addr(cap_idx), CAM_FRAME_SZ);
	cam.captured++;
	cam_mark(MK_FIRST_CAPTURE);
	if (warm_left) {
		warm_left--;
		return;
	}
	{
		struct cam_pub tmp;
		if (!snap_frame(raw_addr(cap_idx), &tmp)) {
			cam.bad_frames++;
			return;
		}
		snap = tmp;
	}
	track_header(raw_addr(cap_idx));
	disp_idx = cap_idx;
	disp_pending = 1u;
}

static void pe5_isr(void)
{
	uint32_t sta = rd(PIO_PE_EINT_STA);
	uint32_t t_in = ticks(), now, gap;
	static const uint8_t cmd_e1[32] = { 0xE1u };

	wr(PIO_PE_EINT_STA, sta);
	if (!(sta & (1u << 5)))
		return;
	now = timer_ms();
	cam.strobes++;
	cam_mark(MK_FIRST_STROBE);
	gap = cam.last_strobe_ms ? now - cam.last_strobe_ms : 0u;
	if (cam.last_strobe_ms && gap > CAM_CALIB_GAP_MS) {         /* a stall just ended */
		uint32_t start = cam.last_strobe_ms;
		cam.calib_count++;
		cam.calib_stall_last_ms = gap;
		if (gap > cam.calib_stall_max_ms)
			cam.calib_stall_max_ms = gap;
		if (cam.calib_last_ms) {
			uint32_t iv = start - cam.calib_last_ms;
			cam.calib_interval_last_ms = iv;
			cam.calib_hist[cam.calib_hist_n % CAM_HIST] = iv;
			cam.calib_hist_n++;
			{
				uint32_t n = cam.calib_hist_n < CAM_HIST ? cam.calib_hist_n : CAM_HIST, i, sum = 0;
				for (i = 0; i < n; i++)
					sum += cam.calib_hist[i];
				cam.calib_avg10_ms = sum / n;
			}
		}
		cam.calib_last_ms = start;
		{
			uint32_t i;
			for (i = 0; i < HDR_WORDS; i++)
				stall_hdr[i] = prev_hdr[i];
			stall_hdr_valid = 1u;
			was_stalled = 1u;
		}
	} else if (gap) {
		if (!cam.strobe_gap_min_ms || gap < cam.strobe_gap_min_ms)
			cam.strobe_gap_min_ms = gap;
		if (gap > cam.strobe_gap_max_ms)
			cam.strobe_gap_max_ms = gap;
	}
	cam.last_strobe_ms = now;

	capture_finish();
	if (cap_state || cam.paused || !cam.armed || cap_hold || cur_valid) {
		cam.skipped++;
	} else {
		uint32_t k, c = cap_idx, pick = 3u;

		for (k = 1u; k <= 3u; k++) {                    /* next buffer that is neither waiting for DEFE, in DEFE, nor the published frame */
			uint32_t cand = (c + k) % 3u;

			if ((disp_pending && cand == disp_idx) || (defe_active && cand == defe_idx) || cand == pub_idx)
				continue;
			pick = cand;
			break;
		}
		if (pick == 3u) {
			cam.skipped++;                             /* all three buffers busy */
		} else {
			cap_idx = (uint8_t)pick;
			spi1_cs_low();
			if (spi1_tx_pio(cmd_e1, sizeof(cmd_e1)) < 0) {
				spi1_cs_high();
				cam.dma_err++;
			} else {
				cap_t0_ms = now;
				cap_t0_ticks = t_in;
				cap_state = 1u;
				spi1_rx_dma_begin(raw_addr(cap_idx), CAM_FRAME_SZ);
			}
		}
	}
	{
		uint32_t d = ticks() - t_in;
		if (d > cam.pe5_isr_max)
			cam.pe5_isr_max = d;
	}
}

/* TCON VBlank ISR (lcd_set_vblank_hook): finish a capture, flip a finished DEFE frame, start the next one.
 * DEFE is started and NOT waited for (it needs a few ms; the next VBlank picks the result up), so this ISR
 * stays short and the PE5 strobe is never delayed by it. */
static struct cam_pub defe_snap;

static void vblank_isr(void)
{
	uint32_t t_in = ticks();

	cam.vbl_count++;
	if (cam.paused)
		goto out;
	capture_finish();
	if (defe_active) {
		/* Device finding: DEFE frame-start bit 16 does not reliably clear in write-back mode (the old blocking version always ran
		 * into its 30 ms timeout = the 14 fps). The write-back of 320x427 ARGB takes ~2-5 ms; so the frame counts as finished when
		 * the bit cleared or 8 ms passed (defe_err counts the by-time completions). */
		uint32_t el = timer_ms() - defe_t0_ms;

		if (!defe_busy() || el >= 8u) {
			if (defe_busy())
				cam.defe_err++;
			defe_active = 0u;
			lcd_show_therm(defe_dst);
			fb_therm_swap();
			pub_seq++;
			cam.pub = defe_snap;
			pub_idx = defe_idx;                        /* from now on this buffer is protected; the previous published one is free */
			pub_seq++;
			cam.pub_valid = 1u;
			cam.frames++;
			cam_mark(MK_FIRST_FRAME);
		}
	}
	if (!defe_active && disp_pending && !cam.frozen && show_enabled) {
		disp_pending = 0u;
		defe_idx = disp_idx;
		defe_dst = fb_therm_back_addr();
		defe_snap = snap;
		defe_t0_ms = timer_ms();
		defe_start(raw_addr(defe_idx) + 0x19600u, defe_dst, THERM_W, THERM_H);
		defe_active = 1u;
		cam.defe_runs++;
	} else if (cam.frozen) {
		disp_pending = 0u;
	}
out:
	{
		uint32_t d = ticks() - t_in;
		if (d > cam.vbl_isr_max)
			cam.vbl_isr_max = d;
	}
}

int cam_get_pub(struct cam_pub *out)
{
	uint32_t a, b, k;
	for (k = 0; k < 4u; k++) {
		a = pub_seq;
		__asm__ volatile("" ::: "memory");              /* L1: the copy must happen between the two sequence reads */
		*out = cam.pub;
		__asm__ volatile("" ::: "memory");
		b = pub_seq;
		if (a == b && !(a & 1u))
			return cam.pub_valid;
	}
	return cam.pub_valid;
}

void cam_video_pause(int on)
{
	if (on) {
		uint32_t t0 = timer_ms();
		cam.paused = 1u;
		while (cap_state && (timer_ms() - t0) < 60u)       /* a DEFE run in flight is harmless: it only reads a protected buffer */
			;
		if (cap_state) {                                /* abort a running capture */
			spi1_rx_dma_end(0);
			spi1_cs_high();
			cap_state = 0u;
		}
	} else {
		cam.paused = 0u;
	}
}

void cam_freeze(int on)
{
	cam.frozen = on ? 1u : 0u;
}

void cam_show_enable(void)
{
	show_enabled = 1u;
	lcd_set_vblank_hook(vblank_isr);
	cam_mark(MK_LCD_READY);
}

/* =======================================================================================
 * module command executor
 * ===================================================================================== */
#define XQ_N 24u
#define F_REPLY  1u                /* wait for and parse the answer */
#define F_CHECK  2u                /* read-compare: data[0] = wanted value; a mismatch queues a write */
#define F_SAVE   4u                /* only if an earlier check changed something (74/10) */
#define F_NOANS  8u                /* the module may stay silent (7D/02) */
#define F_USER   16u               /* runtime command (coalesced per cls/sub) */

struct xcmd {
	uint8_t cls, sub, rw, len, flags, slot;
	uint8_t data[4];
};

static struct xcmd xq[XQ_N];
static uint8_t xq_h, xq_n;
static struct xcmd cur;
enum { X_IDLE, X_WAIT_REPLY, X_WAIT_DRAIN };
static uint8_t xstate;
static uint32_t x_due_ms, x_next_ms, x_polls, x_t0_ms, x_retries, x_stretch_us;
static uint8_t x_changed;

static int cmd_send(const struct xcmd *c)
{
	uint8_t tx[16];
	uint8_t chk = (uint8_t)(0x36u + c->cls + c->sub + c->rw);
	uint32_t i;

	tx[0] = 0xAAu;
	tx[1] = 0xF0u;
	tx[2] = (uint8_t)(c->len + 4u);
	tx[3] = 0x36u;
	tx[4] = c->cls;
	tx[5] = c->sub;
	tx[6] = c->rw;
	for (i = 0; i < c->len; i++) {
		tx[7u + i] = c->data[i];
		chk = (uint8_t)(chk + c->data[i]);
	}
	tx[7u + c->len] = chk;
	tx[8u + c->len] = 0xFFu;
	return i2cbb_write(MOD_ADDR, tx, 9u + c->len);
}

static void x_note_stretch(void)
{
	uint32_t us = i2cbb_max_stretch_us();
	if (us > x_stretch_us)
		x_stretch_us = us;
}

static int x_i2c_w(const uint8_t *b, uint32_t n)
{
	int r = i2cbb_write(MOD_ADDR, b, n);
	x_note_stretch();
	if (r < 0) {
		i2cbb_recover();
		cam.i2c_recov = i2cbb_recover_count();
	}
	return r;
}

static int x_i2c_r(uint8_t *b, uint32_t n)
{
	int r = i2cbb_read(MOD_ADDR, b, n);
	x_note_stretch();
	if (r < 0) {
		i2cbb_recover();
		cam.i2c_recov = i2cbb_recover_count();
	}
	return r;
}

/* BB length poll; returns n (0 = nothing), or -1 on an I2C error */
static int x_len_poll(void)
{
	static const uint8_t bb = 0xBBu;
	uint8_t l[2];

	if (x_i2c_w(&bb, 1u) < 0 || x_i2c_r(l, 2u) < 0)
		return -1;
	return (int)(((uint32_t)l[0] << 8) | l[1]);
}

/* CC read of n bytes into rx, validate the frame; returns payload length L (>0), 0 = invalid */
static int x_frame_read(uint8_t *rx, uint32_t n)
{
	static const uint8_t cc = 0xCCu;
	uint32_t i, L, sum = 0;

	if (x_i2c_w(&cc, 1u) < 0 || x_i2c_r(rx, n) < 0)
		return 0;
	if (rx[0] != 0xF0u)
		return 0;
	L = rx[1];
	if (L + 4u != n)
		return 0;
	for (i = 0; i < L; i++)
		sum += rx[2u + i];
	if (rx[2u + L] != (uint8_t)sum)
		return 0;
	return (int)L;
}

static uint32_t script_fin;                    /* script commands finished (user commands excluded) */

static uint32_t learn_ready_cap, learn_next_ms, learn_tries;
static uint8_t applied_pal = 0xFFu;                 /* palette index of the last completed 78/20 command */

static void x_finish(uint8_t result)
{
	if (result != 3u && cur.cls == 0x78u && cur.sub == 0x20u && cur.rw == 0u) {
		applied_pal = cur.data[0] < 15u ? cur.data[0] : 0xFFu;
		learn_ready_cap = cam.captured + 4u;               /* the module needs a few frames to switch */
	}
	uint32_t gap = cam.gap_ms;

	if (cur.slot < 24u) {
		if (result > cam.cmd_result[cur.slot])
			cam.cmd_result[cur.slot] = result;
		if (!cam.cmd_done_ms[cur.slot])
			cam.cmd_done_ms[cur.slot] = timer_ms();
		script_fin++;
		cam.script_step = script_fin;
	}
	if (result == 3u) {
		x_fail_run++;
		cam.cmds_fail++;
	} else {
		x_fail_run = 0u;
		cam.cmds_done++;
	}
	gap = 400u;                                     /* fixed gaps: what the device proved (adaptive gaps hid a failing bring-up) */
	cam.gap_ms = gap;
	x_next_ms = timer_ms() + gap;
	cur_valid = 0u;
	xstate = X_IDLE;
}

static void xq_push(const struct xcmd *c, int front)
{
	if (xq_n >= XQ_N)
		return;
	if (front) {
		xq_h = (uint8_t)((xq_h + XQ_N - 1u) % XQ_N);
		xq[xq_h] = *c;
	} else {
		xq[(xq_h + xq_n) % XQ_N] = *c;
	}
	xq_n++;
	cam.qn = xq_n;
}

static void enqueue(uint8_t cls, uint8_t sub, uint8_t rw, uint8_t flags, uint8_t slot, uint8_t len,
                    uint8_t d0, uint8_t d1, uint8_t d2, uint8_t d3)
{
	struct xcmd c;

	c.cls = cls;
	c.sub = sub;
	c.rw = rw;
	c.len = len;
	c.flags = flags;
	c.slot = slot;
	c.data[0] = d0;
	c.data[1] = d1;
	c.data[2] = d2;
	c.data[3] = d3;
	xq_push(&c, 0);
}

/* user setting: replace a queued, not yet started command of the same setting, else run it next */
static void enqueue_user(uint8_t cls, uint8_t sub, uint8_t len, uint8_t d0, uint8_t d1, uint8_t d2)
{
	uint32_t i;
	struct xcmd c;

	if (cam.boot_state != CB_DONE)
		return;                                     /* the init script reads cam.cfg when it starts; nothing is queued before it ends */

	for (i = 0; i < xq_n; i++) {
		struct xcmd *q = &xq[(xq_h + i) % XQ_N];
		if (q->cls == cls && q->sub == sub && q->rw == 0u) {
			q->data[0] = d0;
			q->data[1] = d1;
			q->data[2] = d2;
			q->len = len;
			return;
		}
	}
	c.cls = cls;
	c.sub = sub;
	c.rw = 0u;
	c.len = len;
	c.flags = F_USER;
	c.slot = 0xFFu;
	c.data[0] = d0;
	c.data[1] = d1;
	c.data[2] = d2;
	c.data[3] = 0u;
	xq_push(&c, 1);
}

static const uint8_t range_code[3] = { 4u, 2u, 3u };
static struct cam_cfg script_cfg;                  /* the settings the start-up script sent (a change during the script is re-sent at its end) */

void cam_script_start(void)
{
	const struct cam_cfg *g = &cam.cfg;
	uint32_t i;

	script_cfg = *g;

	for (i = 0; i < 24u; i++) {
		cam.cmd_result[i] = 0u;
		cam.cmd_done_ms[i] = 0u;
	}
	cam.script_done = 0u;
	x_changed = 0u;
	cam_mark(MK_SCRIPT_START);
	/* the stock sequence of dbg.py sensorinit (steps 1..20, sec_sensor.md 1.5), verified on the device: identification reads, then the
	 * configuration (user settings last), format checks in between */
	enqueue(0x74, 0x20, 1, F_REPLY, 0, 1, 0, 0, 0, 0);
	enqueue(0x74, 0x03, 1, F_REPLY, 1, 1, 0, 0, 0, 0);
	enqueue(0x74, 0x04, 1, F_REPLY, 2, 1, 0, 0, 0, 0);
	enqueue(0x74, 0x05, 1, F_REPLY, 3, 1, 0, 0, 0, 0);
	enqueue(0x74, 0x06, 1, F_REPLY, 4, 1, 0, 0, 0, 0);
	enqueue(0x78, 0x1A, 0, 0, 5, 1, 0x00, 0, 0, 0);
	enqueue(0x7D, 0x03, 0, 0, 6, 4, 0, 0, 0, 0);
	enqueue(0x7D, 0x01, 1, F_REPLY | F_CHECK, 7, 1, 0x01, 0, 0, 0);
	enqueue(0x7D, 0x02, 0, F_NOANS, 8, 1, 0x01, 0, 0, 0);
	enqueue(0x7D, 0x0C, 0, 0, 9, 1, 0x01, 0, 0, 0);
	enqueue(0x7D, 0x08, 0, 0, 10, 1, g->emissivity, 0, 0, 0);
	enqueue(0x78, 0x10, 0, 0, 11, 1, 0x3C, 0, 0, 0);
	enqueue(0x78, 0x02, 0, 0, 12, 1, 0x28, 0, 0, 0);
	enqueue(0x78, 0x03, 0, 0, 13, 1, 0x41, 0, 0, 0);
	enqueue(0x7D, 0x0E, 0, 0, 14, 1, 0x55, 0, 0, 0);
	enqueue(0x7D, 0x16, 1, F_REPLY | F_CHECK, 15, 1, 0x08, 0, 0, 0);
	enqueue(0x70, 0x11, 1, F_REPLY | F_CHECK, 16, 1, 0x00, 0, 0, 0);
	enqueue(0x7D, 0x18, 1, F_REPLY | F_CHECK, 17, 1, 0x01, 0, 0, 0);
	enqueue(0x78, 0x20, 0, 0, 18, 1, g->palette, 0, 0, 0);
	enqueue(0x7D, 0x05, 0, 0, 19, 1, range_code[g->range < 3u ? g->range : 0u], 0, 0, 0);
	enqueue(0x7D, 0x09, 0, 0, 20, 3, 0x02, (uint8_t)(g->distance_cm >> 8), (uint8_t)g->distance_cm, 0);
	cam.cmd_n = 21u;
	script_fin = 0u;
	cam.script_step = 0u;
	x_fail_run = 0u;
}

void cam_set_palette(uint8_t idx)
{
	cam.cfg.palette = idx < 15u ? idx : 0u;
	enqueue_user(0x78, 0x20, 1, cam.cfg.palette, 0, 0);
}

void cam_set_range(uint8_t idx)
{
	cam.cfg.range = idx < 3u ? idx : 0u;
	enqueue_user(0x7D, 0x05, 1, range_code[cam.cfg.range], 0, 0);
}

void cam_set_emissivity(uint8_t pct)
{
	cam.cfg.emissivity = pct < 10u ? 10u : pct > 99u ? 99u : pct;
	enqueue_user(0x7D, 0x08, 1, cam.cfg.emissivity, 0, 0);
}

void cam_set_distance(uint16_t cm)
{
	cam.cfg.distance_cm = cm;
	enqueue_user(0x7D, 0x09, 3, 0x02, (uint8_t)(cm >> 8), (uint8_t)cm);
}

void cam_set_comp(int16_t comp_x10)
{
	cam.cfg.comp_x10 = comp_x10;               /* SoC side only */
}

/* M7: settings changed while the start-up script was running reach the module when it ends */
static void cam_resync(void)
{
	if (cam.cfg.palette != script_cfg.palette)
		enqueue_user(0x78, 0x20, 1, cam.cfg.palette, 0, 0);
	if (cam.cfg.range != script_cfg.range)
		enqueue_user(0x7D, 0x05, 1, range_code[cam.cfg.range < 3u ? cam.cfg.range : 0u], 0, 0);
	if (cam.cfg.emissivity != script_cfg.emissivity)
		enqueue_user(0x7D, 0x08, 1, cam.cfg.emissivity, 0, 0);
	if (cam.cfg.distance_cm != script_cfg.distance_cm)
		enqueue_user(0x7D, 0x09, 3, 0x02, (uint8_t)(cam.cfg.distance_cm >> 8), (uint8_t)cam.cfg.distance_cm);
	script_cfg = cam.cfg;
}

/* start the command at the head of the queue (module answered or not); returns when one step is done */
static void x_start(void)
{
	const struct xcmd *h = &xq[xq_h];

	if (h->flags & F_SAVE) {                    /* conditional save */
		if (!x_changed) {
			cur = *h;
			xq_h = (uint8_t)((xq_h + 1u) % XQ_N);
			xq_n--;
			cam.qn = xq_n;
			cur_valid = 1u;
			x_finish(1u);
			return;
		}
	}
	cur = *h;
	xq_h = (uint8_t)((xq_h + 1u) % XQ_N);
	xq_n--;
	cam.qn = xq_n;
	cur_valid = 1u;
	x_retries = 0u;
	x_stretch_us = 0u;
	x_t0_ms = timer_ms();
}

static void x_step(void)
{
	uint32_t now = timer_ms();
	uint8_t rx[80];

	if (xstate == X_IDLE) {
		if ((int32_t)(now - x_next_ms) < 0)
			return;
		if (!cur_valid) {
			if (!xq_n)
				return;
			x_start();
			if (!cur_valid)
				return;
		}
		if (cap_state && (now - x_t0_ms) < 100u)           /* M6: no I2C while a frame is being clocked out (cur_valid already blocks new captures) */
			return;
		if (cmd_send(&cur) < 0) {                      /* module not answering (yet) or bus trouble */
			x_note_stretch();
			i2cbb_recover();
			cam.i2c_recov = i2cbb_recover_count();
			if (++x_retries < 10u) {
				x_next_ms = timer_ms() + 100u;
				return;
			}
			x_finish(3u);
			return;
		}
		x_note_stretch();
		cam.module_ack = 1u;
		x_polls = 0u;
		if (cur.flags & F_REPLY) {
			xstate = X_WAIT_REPLY;
			x_due_ms = timer_ms() + 20u;
		} else {
			xstate = X_WAIT_DRAIN;
			x_due_ms = timer_ms() + 25u;
		}
		return;
	}
	if ((int32_t)(now - x_due_ms) < 0)
		return;
	if (xstate == X_WAIT_DRAIN) {
		int n = x_len_poll();
		if (n >= 4 && n <= 80)
			(void)x_frame_read(rx, (uint32_t)n);
		x_finish((cur.flags & F_NOANS) ? 2u : 1u);
		return;
	}
	/* X_WAIT_REPLY: poll the length until an answer to *our* command (cls/sub) shows up */
	{
		int n = x_len_poll();

		if (n >= 4 && n <= 80) {
			int L = x_frame_read(rx, (uint32_t)n);
			if (L > 4 && rx[3] == cur.cls && rx[4] == cur.sub) {
				if (cur.flags & F_CHECK) {
					if (rx[6] != cur.data[0]) {
						struct xcmd w = cur;
						w.rw = 0u;
						w.flags = 0u;
						x_changed = 1u;
						xq_push(&w, 1);
					}
				}
				x_finish(1u);
				return;
			}
		}
		if (++x_polls >= 75u || (timer_ms() - x_t0_ms) > 2500u) {
			x_finish((cur.flags & F_NOANS) ? 2u : 3u);
			return;
		}
		x_due_ms = timer_ms() + 20u;
	}
}

/* one executor step per call: at most one I2C transaction pair, bounded by the stretch timeout */
static uint32_t boot_base_ms, boot_base_strobes, settle_end_ms;

static void x_drain(void)                           /* stale answers from before our time (the module answers into a FIFO) */
{
	uint8_t rx[80];
	uint32_t i;

	for (i = 0; i < 4u; i++) {
		int n = x_len_poll();

		if (n < 4 || n > 80)
			break;
		(void)x_frame_read(rx, (uint32_t)n);
	}
}

static void script_abort(void)
{
	xq_h = xq_n = 0u;
	cam.qn = 0u;
	cur_valid = 0u;
	xstate = X_IDLE;
}

static uint32_t script_failures(void)
{
	uint32_t i, n = 0u;

	for (i = 0; i < cam.cmd_n && i < 24u; i++)
		if (cam.cmd_result[i] == 3u)
			n++;
	return n;
}

static void cam_bringup(uint32_t now)
{
	switch (cam.boot_state) {
	case CB_WAIT_PE5:
	case CB_RETRY_WAIT:
		if (cam.strobes - boot_base_strobes >= 4u || (now - boot_base_ms) >= 6000u) {
			cam.boot_state = CB_SETTLE;
			settle_end_ms = now + 2000u;              /* stock: ~3 s in the bootloader + 1 s in the app before the first command */
		}
		break;
	case CB_SETTLE:
		if ((int32_t)(now - settle_end_ms) < 0)
			break;
		if ((now - cam.last_strobe_ms) > 100u && (int32_t)(now - settle_end_ms) < 8000)
			break;                                  /* the module is not streaming right now (start-up calibration): wait for it */
		x_drain();
		cam_script_start();
		cam.boot_state = CB_SCRIPT;
		break;
	case CB_SCRIPT:
		if (x_fail_run >= 3u || (!xq_n && !cur_valid && script_fin >= cam.cmd_n)) {
			uint32_t f = script_failures() + (x_fail_run >= 3u ? 3u : 0u);

			script_abort();
			if (f >= 3u && cam.boot_attempt == 0u) {   /* the module did not take it: wait for the strobes to resume, run it once more */
				cam.boot_attempt = 1u;
				cam.boot_state = CB_RETRY_WAIT;
				boot_base_ms = now;
				boot_base_strobes = cam.strobes;
				break;
			}
			cam.boot_state = CB_DONE;
			cam_resync();
			i2cbb_set_stretch(150u);                      /* M8: the start-up script needs the 1 s tolerance, runtime commands do not (a stuck bus costs 3 x 150 ms, not 3 s) */
			cam.script_done = 1u;
			cam_mark(MK_SCRIPT_DONE);
			cap_hold = 0u;                              /* now the frames may flow (stock order: init first, stream second) */
		}
		break;
	default:
		break;
	}
}

/* ---- palette ramps learned at run time ----
 * The module's auto-scaled picture maps the frame's raw min..max onto the palette (tools/palextract.py does the same offline
 * from captured files). The colour of every raw pixel is taken from the DEFE's own output of that frame - the picture on the
 * screen, which is right by definition - at the pixel's scaled position, and averaged per raw bin (64 bins). No assumption about
 * the module's YUV byte order (the earlier versions converted the YUV themselves and got the order wrong: device 2026-12-09, the
 * scale of Fusion 1 showed purple-grey-green). Runs in the main loop on the published frame: its raw buffer and the displayed
 * DEFE output stay until the next publish; a publish meanwhile = try again. Once per palette; cached on the card by app.c.
 * The same pass checks the four possible YUV byte orders against that output (cam.yuv_order / yuv_err, diagnostics). */
static int32_t clamp8(int32_t v)
{
	return v < 0 ? 0 : v > 255 ? 255 : v;
}

static void yuv_check(const volatile uint8_t *yuv, const volatile uint32_t *out)
{
	static const uint8_t pos[4][4] = {                                /* byte offsets of U, Y0, V, Y1 in a 4-byte pair */
		{ 0, 1, 2, 3 },                                            /* UYVY */
		{ 1, 0, 3, 2 },                                            /* YUYV */
		{ 2, 1, 0, 3 },                                            /* VYUY */
		{ 3, 0, 1, 2 },                                            /* YVYU */
	};
	uint32_t err[4] = { 0, 0, 0, 0 }, n = 0u, k, y, x, best = 0u;

	for (y = 8u; y < 248u; y += 6u) {
		const volatile uint8_t *row = yuv + y * 384u;
		const volatile uint32_t *orow = out + ((y * 427u + 213u) / 256u) * 320u;

		for (x = 6u; x < 186u; x += 6u) {                           /* x = 6k: lands exactly on output pixel 10k (192 -> 320) */
			uint32_t o = orow[(x * 320u + 160u) / 192u];
			int32_t ro = (int32_t)((o >> 16) & 0xFFu), go = (int32_t)((o >> 8) & 0xFFu), bo = (int32_t)(o & 0xFFu);

			for (k = 0; k < 4u; k++) {
				int32_t u = (int32_t)row[x * 2u + pos[k][0]] - 128, yy = (int32_t)row[x * 2u + pos[k][1]] - 16;
				int32_t v = (int32_t)row[x * 2u + pos[k][2]] - 128;
				int32_t r = clamp8((298 * yy + 409 * v + 128) >> 8), g = clamp8((298 * yy - 100 * u - 208 * v + 128) >> 8);
				int32_t b = clamp8((298 * yy + 516 * u + 128) >> 8);

				err[k] += (uint32_t)((r > ro ? r - ro : ro - r) + (g > go ? g - go : go - g) + (b > bo ? b - bo : bo - b));
			}
			n++;
		}
	}
	for (k = 0; k < 4u; k++) {
		cam.yuv_err[k] = n ? (err[k] * 10u) / (n * 3u) : 0u;
		if (err[k] < err[best])
			best = k;
	}
	cam.yuv_order = best;
}

static void learn_service(uint32_t now)
{
	uint32_t p = applied_pal, i, y, x, pidx0, seq0, lo = 0xFFFFu, hi = 0u, span, filled = 0u;
	static uint32_t sr[64], sg[64], sb[64], sn[64];
	const volatile uint8_t *f;
	const volatile uint16_t *plane;
	const volatile uint32_t *out;
	uint32_t outa;

	if (cam.boot_state != CB_DONE || cam.paused || cam.frozen || p > 14u || (cam.learn_mask & (1u << p)) || !cam.pub_valid)
		return;
	if (cam.captured < learn_ready_cap || (int32_t)(now - learn_next_ms) < 0)
		return;
	if (pub_idx > 2u)
		return;
	seq0 = pub_seq;
	pidx0 = pub_idx;
	outa = fb_therm_front_addr();                                   /* the DEFE output of the published frame (flipped together) */
	f = (const volatile uint8_t *)(uintptr_t)raw_addr(pidx0);
	plane = (const volatile uint16_t *)(f + 0x1600u);
	out = (const volatile uint32_t *)(uintptr_t)outa;
	dcache_inv_range(outa, FB_THERM_SIZE);                          /* written by the DEFE (DMA) */
	for (i = 0u; i < 192u * 256u; i++) {
		uint32_t v = plane[i];

		if (!v)
			continue;
		if (v < lo)
			lo = v;
		if (v > hi)
			hi = v;
	}
	span = hi > lo ? hi - lo : 1u;
	if (hi < lo || span < 400u) {                          /* a flat scene covers too little of the ramp: look again later */
		learn_next_ms = now + 500u;
		return;
	}
	for (i = 0u; i < 64u; i++)
		sr[i] = sg[i] = sb[i] = sn[i] = 0u;
	for (y = 0u; y < 256u; y++) {
		const volatile uint32_t *orow = out + ((y * 427u + 213u) / 256u) * 320u;

		for (x = 0u; x < 192u; x++) {
			uint32_t t = plane[y * 192u + x], o;

			if (!t || t < lo || t > hi)
				continue;
			o = orow[(x * 320u + 160u) / 192u];                     /* the pixel's centre on the screen */
			i = ((t - lo) * 63u) / span;
			if (i > 63u)
				i = 63u;
			sr[i] += (o >> 16) & 0xFFu;
			sg[i] += (o >> 8) & 0xFFu;
			sb[i] += o & 0xFFu;
			sn[i]++;
		}
	}
	yuv_check(f + 0x19600u, out);
	if (pub_seq != seq0 || pub_idx != pidx0 || fb_therm_front_addr() != outa) {   /* published / flipped meanwhile: try again */
		learn_next_ms = now + 100u;
		return;
	}
	for (i = 0u; i < 64u; i++)
		if (sn[i] >= 3u)
			filled++;
	if (filled < 40u) {
		learn_next_ms = now + 500u;
		if (++learn_tries > 60u) {                         /* nothing usable for a long time: give this palette a rest */
			learn_tries = 0u;
			learn_next_ms = now + 20000u;
		}
		return;
	}
	{
		int32_t last = -1;                                 /* fill the empty bins from their neighbours */

		for (i = 0u; i < 64u; i++) {
			uint32_t r, g, b;

			if (sn[i] >= 3u) {
				r = sr[i] / sn[i]; g = sg[i] / sn[i]; b = sb[i] / sn[i];
				cam.learned[p][i] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
				if (last >= 0 && (int32_t)i - last > 1) {
					int32_t j, n = (int32_t)i - last;
					uint32_t a = cam.learned[p][last], bb = cam.learned[p][i];

					for (j = 1; j < n; j++) {
						uint32_t ra = ((a >> 11) & 31u) * (uint32_t)(n - j) + ((bb >> 11) & 31u) * (uint32_t)j;
						uint32_t ga = ((a >> 5) & 63u) * (uint32_t)(n - j) + ((bb >> 5) & 63u) * (uint32_t)j;
						uint32_t ba = (a & 31u) * (uint32_t)(n - j) + (bb & 31u) * (uint32_t)j;

						cam.learned[p][last + j] = (uint16_t)(((ra / (uint32_t)n) << 11) | ((ga / (uint32_t)n) << 5) | (ba / (uint32_t)n));
					}
				}
				last = (int32_t)i;
			}
		}
		for (i = 0u; i < 64u; i++) {                       /* ends: copy the nearest known bin */
			if (sn[i] >= 3u)
				break;
		}
		{
			uint32_t first = i, j;

			for (j = 0u; j < first && first < 64u; j++)
				cam.learned[p][j] = cam.learned[p][first];
			for (j = 63u; (int32_t)j > last && last >= 0; j--)
				cam.learned[p][j] = cam.learned[p][last];
		}
	}
	cam.learn_mask |= 1u << p;
	cam.learn_seq++;
}

void cam_learn_load(const uint16_t lut[15][64], uint32_t mask)
{
	uint32_t p, i;

	for (p = 0u; p < 15u; p++) {
		if (!(mask & (1u << p)))
			continue;
		for (i = 0u; i < 64u; i++)
			cam.learned[p][i] = lut[p][i];
		cam.learn_mask |= 1u << p;
	}
	cam.learn_seq++;
}

void cam_service(void)
{
	uint32_t now = timer_ms();

	if (!cam.strobes)
		cam.state = CAM_NO_SIGNAL;
	else if ((now - cam.last_strobe_ms) > CAM_CALIB_GAP_MS)
		cam.state = CAM_CALIBRATING;
	else if (cam.captured <= WARM_FRAMES)
		cam.state = CAM_WARMUP;
	else
		cam.state = CAM_LIVE;

	if ((now - fps_t0_ms) >= 1000u) {
		cam.fps = ((cam.frames - fps_frames0) * 1000u + (now - fps_t0_ms) / 2u) / (now - fps_t0_ms);
		cam.strobe_hz = ((cam.strobes - fps_strobes0) * 1000u + (now - fps_t0_ms) / 2u) / (now - fps_t0_ms);
		fps_frames0 = cam.frames;
		fps_strobes0 = cam.strobes;
		fps_t0_ms = now;
	}
	cam_bringup(now);
	learn_service(now);
	if (cam.boot_state == CB_SCRIPT || cam.boot_state == CB_DONE)
		x_step();
}

void cam_init(void)
{
	uint32_t i;
	uint8_t *z = (uint8_t *)&cam;

	for (i = 0; i < sizeof(cam); i++)
		z[i] = 0u;
	script_fin = 0u;
	for (i = 0; i < MK_COUNT; i++)
		cam.marks[i] = 0xFFFFFFFFu;
	cam.pad3c = cam_layout[3] + cam_layout[5];      /* keeps the layout table in the image (linker gc) for tests/emu_m3.py */
	cam.yuv_order = 0xFFu;
	cam.gap_ms = 80u;
	cam.cfg.palette = 9u;
	cam.cfg.range = 0u;
	cam.cfg.emissivity = 95u;
	cam.cfg.distance_cm = 30u;
	xq_h = xq_n = 0u;
	cur_valid = 0u;
	xstate = X_IDLE;
	warm_left = WARM_FRAMES;
	cap_hold = 1u;
	cam.boot_state = CB_WAIT_PE5;
	boot_base_ms = timer_ms();
	boot_base_strobes = 0u;
	fps_t0_ms = timer_ms();

	dma_init();
	spi1_init();
	defe_init();
	i2cbb_init(10u, 1000u);                      /* 1 s clock-stretch tolerance (proven bring-up) */
	i2cbb_set_idle(at32_poll);

	/* PE5 = PE_EINT5 (func 6), rising edge (the module's frame strobe is a ~15 us HIGH pulse), debounce 24 MHz */
	pio_cfg(PORT_E, 5u, 6u);
	pio_pull(PORT_E, 5u, 0u);
	wr(PIO_PE_EINT_CFG0, rd(PIO_PE_EINT_CFG0) & ~(0xFu << 20));
	wr(PIO_PE_EINT_DEB, rd(PIO_PE_EINT_DEB) | 1u);
	wr(PIO_PE_EINT_STA, (1u << 5));
	irq_register(IRQ_PIOE, pe5_isr);
	irq_enable(IRQ_PIOE);
	wr(PIO_PE_EINT_CTL, rd(PIO_PE_EINT_CTL) | (1u << 5));
	cam.armed = 1u;
	cam_mark(MK_CAM_ARMED);
}

static const char *const pal_names[15] = {
	"WHITE HEAT", "BLACK HEAT", "FUSION 1", "RAINBOW", "FUSION 2", "IRON RED 1", "IRON RED 2", "DARK BROWN",
	"COLOR 1", "COLOR 2", "ICE FIRE", "RAIN", "GREEN HEAT", "RED HEAT", "DEEP BLUE",
};

const char *cam_palette_name(uint8_t idx)
{
	return idx < 15u ? pal_names[idx] : "?";
}

const char *cam_range_name(uint8_t idx)
{
	static const char *const n[3] = { "-20~150C", "100~550C", "AUTO" };
	return idx < 3u ? n[idx] : "?";
}
