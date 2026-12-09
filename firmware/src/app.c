/* ET15C application (m3): boot, main loop, key dispatch, services (sleep, power, alarm, battery).
 *
 * cam.c does all module work from interrupts + the command executor; ui_scr.c owns every screen; this file wires keys to
 * the soft-key cells, applies settings and runs the background services. Nothing here blocks the video.
 *
 * Keys (AT32 codes, sec_at32_gpio.md section 3: high byte = event 1 short, 4 long, 6 hold-repeat, 0x10 release; low
 * byte = button mask 01 UP, 02 DOWN, 04 OK, 08 BACK, 10 LEFT, 20 RIGHT, 40 POWER). The four front buttons (cells, left to
 * right MENU = OK, MARK = UP, HOLD = DOWN, SAVE = BACK, verified by the owner) map through ui_keymap (ui_scr.c, one table);
 * LEFT / RIGHT are the side buttons (palette - / +, cells 4 / 5).
 */
#include "soc.h"
#include "mmu.h"
#include "clk.h"
#include "timer.h"
#include "wdt.h"
#include "fault.h"
#include "irq.h"
#include "uart.h"
#include "at32.h"
#include "lcd.h"
#include "fb.h"
#include "cam.h"
#include "ui.h"
#include "ui_scr.h"
#include "settings.h"
#include "store.h"
#include "snd.h"
#include "musb.h"
#include "msc.h"
#include "sd.h"
#include "rec.h"
#include "vplay.h"
#include "app.h"

#define BUILD_ID "ET15C-OS"
#define SPL_RES 0xAC00u

struct appst AS;

static struct {
	uint32_t last_input_ms;
	uint32_t alarm_blink_ms, alarm_led;
	uint32_t last_batt_ms;
	uint32_t last_key_events;
	uint32_t script_started;
	uint32_t dirty_ms;
	uint32_t video_paused_by_ui;
	uint32_t time_req, time_seq, chime, lut_seq, lut_dirty_ms;
	uint32_t boot_ok_done, low_since, alarm_seen_ms, charge_mode, loop_t0, healthy_done;
	uint32_t usb_state, usb_t0, usb_last_try, usb_prev_chg, usb_nochg_ms, usb_stat_ms, usb_want, usb_hold_until;
} A;

static struct msc_disk usb_disk;
enum { USB_OFF, USB_LISTEN, USB_HOST, USB_ACTIVE };

/* ------------------------------------------------------------------ AT32 / SPL hand-over */
static int spl_handover(void)
{
	volatile uint32_t *r = (volatile uint32_t *)SPL_RES;

	return r[0] == 0x31424453u && r[0x120u / 4u] == 0x314C5053u && r[0x124u / 4u] == 11u && r[0x128u / 4u] == 0u;
}

/* how this start was asked for (device report 2026-12-09: Power pressed with a cable attached gave a black screen):
 * a person pressing a button = a normal start, also when the AT32 reported the charger wake (0x0108) first; only a charger
 * wake without any key frame = the charge screen; reason 0 = off like the stock bootloader. The stock bootloader acts on the
 * LAST 0x23 frame it got, the SPL keeps the first, the one at the launch and the one after it, and counts every key frame. */
struct boot_info AS_boot;

/* 600 MHz like the stock application (PLL_CPU 0x90001800; AHB = CPU / 2 = 300 MHz, APB = 150 MHz with boot0's AHB_APB 0x00012110).
 * Before the UARTs, SPI1 and TWI are set up: their dividers follow clk_ahb_hz() / clk_apb_hz(); the SD clock (PLL_PERIPH), the timers
 * (24 MHz oscillator), PWM and audio do not depend on it. A PLL that does not lock: back to boot0's 408 MHz. */
static void cpu_select(void)
{
	if (clk_set_cpu_mhz(600u) != 0)
		clk_ensure_boot0_safe();
}

static void boot_decide(const volatile uint32_t *r)
{
	struct boot_info *b = &AS_boot;
	uint32_t last;

	if (r) {
		b->spl = 1u;
		b->first = r[0xB0u / 4u];
		b->pre = r[0xB4u / 4u];
		b->post = r[0xB8u / 4u];
		b->count = r[0xBCu / 4u];
		b->keys = r[0xECu / 4u];
		b->last_key = r[0xF0u / 4u];
		b->no_reason = (r[0x0Cu / 4u] & (1u << 19)) && !b->count;
	}
	last = b->post ? b->post : (b->pre ? b->pre : b->first);
	b->reason = last;
	if (b->keys) {
		b->path = BP_NORMAL;
		b->why = BW_KEY;                                   /* any key frame during the hand-over: a person started it */
	} else if (b->first == 0x1998u || b->pre == 0x1998u || b->post == 0x1998u) {
		b->path = BP_NORMAL;
		b->why = BW_BUTTON;
	} else if (b->no_reason || (!b->count && !b->spl)) {
		b->path = BP_NORMAL;
		b->why = BW_NOREASON;                              /* no 0x23 at all: start (a dark charge screen is the worse error) */
	} else if (!last) {
		b->path = BP_OFF;
		b->why = BW_ZERO;                                  /* reason 0 only: the AT32 has no reason to keep us on (stock: 0x21 00) */
	} else {
		b->path = BP_CHARGE;
		b->why = BW_CHARGER;                               /* 0x0108 / another wake, no key: charger or cable plugged in */
	}
}

static void at32_boot(void)
{
	const struct at32_state *a;
	volatile uint32_t *r = (volatile uint32_t *)SPL_RES;

	at32_m3_begin();
	if (spl_handover()) {
		uint32_t flags = r[0x0Cu / 4u];

		boot_decide(r);
		at32_m3_import(r[0xD4u / 4u], (flags & (1u << 9)) ? 1 : 0, AS_boot.reason, !AS_boot.no_reason && AS_boot.count, r[0xD8u / 4u]);
		AS.spl_hs_us = r[0x158u / 4u];
		AS.spl_jump_us = r[0x15Cu / 4u];
		AS.spl_ok = 1u;
		r[0x120u / 4u] = 0u;                  /* consumed */
	} else {
		/* started over FEL: do the stock handshake and the launch ourselves (blocking, ~0.7 s) */
		static const uint8_t zero = 0u;
		static const uint8_t chal[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0 };

		at32_m3_pe4_init();
		(void)at32_m3_query(0x16u, &zero, 1u, 100u, 5u, 0);
		(void)at32_m3_query(0x12u, &zero, 1u, 100u, 5u, 0);
		(void)at32_m3_query(0x14u, &zero, 1u, 100u, 5u, 0);
		(void)at32_m3_query(0x26u, chal, 16u, 100u, 1u, 0);
		(void)at32_m3_wait_boot_reason(500u, 0);
		at32_m3_launch(0);
		{
			const struct at32_state *bs = at32_get_state();

			AS_boot.count = bs->n23;
			AS_boot.first = AS_boot.pre = bs->boot_reason_valid ? bs->boot_reason : 0u;
			AS_boot.keys = bs->key_events + bs->pwr_log_n;
			AS_boot.no_reason = !bs->boot_reason_valid;
			boot_decide(0);
		}
	}
	a = at32_get_state();
	(void)a;
	cam_mark(MK_AT32);
}

/* ------------------------------------------------------------------ helpers */
static uint32_t now_ms(void)
{
	return timer_ms();
}

static void apply_settings(void)
{
	const struct settings *s = &g_set;

	ui_set_lang(s->lang);
	snd_set_enabled(s->sound);
	snd_set_volume(s->volume);
	cam_set_comp(s->comp_x10);
	if (cam.cfg.palette != s->palette)
		cam_set_palette(s->palette);
	if (cam.cfg.range != s->range)
		cam_set_range(s->range);
	if (cam.cfg.emissivity != s->emissivity)
		cam_set_emissivity(s->emissivity);
	if (cam.cfg.distance_cm != s->distance_cm)
		cam_set_distance(s->distance_cm);
	if (!AS.sleeping)
		lcd_set_brightness(s->brightness);
}

void app_settings_changed(void)
{
	settings_sanitize(&g_set);
	apply_settings();
	AS.menu_dirty = 1u;
	A.dirty_ms = now_ms();
}

void app_save_settings_now(void)
{
	if (AS.menu_dirty) {
		AS.menu_dirty = 0u;
		if (store_present())
			(void)store_settings_save(&g_set);
	}
}

/* what the script/queue starts with (before the module is told anything) */
static void cfg_from_settings(void)
{
	cam.cfg.palette = g_set.palette;
	cam.cfg.range = g_set.range;
	cam.cfg.emissivity = g_set.emissivity;
	cam.cfg.distance_cm = g_set.distance_cm;
	cam.cfg.comp_x10 = g_set.comp_x10;
}

void app_set_torch(uint32_t on)
{
	AS.torch = on;
	at32_set_led((uint8_t)(on ? 1u : 0u));
}

int app_clock(uint8_t out[6])
{
	uint32_t i;

	if (!AS.clock_ok) {
		for (i = 0u; i < 6u; i++)
			out[i] = 0u;
		return 0;
	}
	settings_clock(&g_set, timer_ms() / 1000u, out);
	return 1;
}

void app_set_clock(const uint8_t t[6])
{
	uint32_t i;

	for (i = 0u; i < 6u; i++)
		g_set.dt[i] = t[i];
	g_set.dt_base_s = timer_ms() / 1000u;
	AS.clock_ok = 1u;
	at32_set_time(t);
	AS.menu_dirty = 1u;
	A.dirty_ms = now_ms();
}

static int time_plausible(const uint8_t *t)
{
	return t[0] >= 20u && t[0] <= 99u && t[1] >= 1u && t[1] <= 12u && t[2] >= 1u && t[2] <= 31u && t[3] < 24u && t[4] < 60u &&
	       t[5] < 60u;
}

/* the AT32 answered 0x13 with its RTC: adopt it (uptime-based offset keeps it running between requests) */
static void time_service(void)
{
	const struct at32_state *a = at32_get_state();
	uint32_t i;

	if (!A.time_req && now_ms() > 400u) {
		A.time_req = 1u;
		at32_request_time();
	}
	if (a->time_seq != A.time_seq) {
		A.time_seq = a->time_seq;
		if (time_plausible(a->time)) {
			for (i = 0u; i < 6u; i++)
				g_set.dt[i] = a->time[i];
			g_set.dt_base_s = a->time_ms / 1000u;
			AS.clock_ok = 1u;
		}
	}
}

int app_save_photo(uint32_t *num)
{
	struct cam_pub p;
	struct shot_in in;
	int r;

	if (!store_present() || AS.usb_active)
		return -1;
	if (AS.batt_crit)
		return -3;                                           /* M1: the battery is about to give out - no write that could be cut short */
	cam_video_pause(1);                                  /* first stop the capture, then take the published frame: its raw buffer is protected (cam.c pub_idx), so picture, metadata and plane are one frame */
	if (!cam_get_pub(&p)) {
		cam_video_pause(0);
		return -1;
	}
	snd_play(SND_SHUTTER);                               /* plays by DMA while the file is written */
	in.max_x10 = p.max_x10;
	in.min_x10 = p.min_x10;
	in.ctr_x10 = p.center_x10;
	in.palette = g_set.palette;
	in.range = g_set.range;
	in.units = g_set.units;
	in.emissivity = g_set.emissivity;
	in.comp_x10 = g_set.comp_x10;
	in.fmt = g_set.photo_fmt;
	in.distance_cm = g_set.distance_cm;
	in.dt_ok = (uint8_t)app_clock(in.dt);
	if (!in.dt_ok) {                              /* no clock: a monotonically increasing counter instead of a fake date */
		uint32_t n = ++g_set.next_photo;

		in.dt[3] = (uint8_t)(n >> 16);
		in.dt[4] = (uint8_t)(n >> 8);
		in.dt[5] = (uint8_t)n;
		AS.menu_dirty = 1u;
		A.dirty_ms = now_ms();
	}
	in.plane = (const uint8_t *)(uintptr_t)(p.raw_addr + 0x1600u);
	r = store_photo_save(&in, num);
	cam_video_pause(0);
	return r;
}

/* Diagnostics -> MENU: the published frame as the module sent it (0x31600 B: header, temperature plane, YUV422 picture), the learned
 * palette ramps and the DEFE's output of that frame (what the screen shows) -> ET15C/DBG_<NNNN>.BIN, for tools/dbgframe.py:
 *   0   "ET15DBG1", u32 version 1, palette, learn mask, YUV order found (0..3, 0xFF), its errors x10 [4], DEFE input format,
 *       sizes of the three parts (64-byte header)
 *   64  raw frame (0x31600)   then  learned ramps 15 x 64 RGB565   then  DEFE output 320 x 427 ARGB8888 */
int app_debug_dump(uint32_t *num)
{
	struct cam_pub p;
	uint32_t hdr[16], k, len[4];
	const uint8_t *part[4];
	int r;

	if (!store_present() || AS.usb_active || store_locked() || rec_status()->on)
		return -1;
	cam_video_pause(1);                                  /* the published frame and its displayed picture stay as they are */
	if (!cam_get_pub(&p)) {
		cam_video_pause(0);
		return -2;
	}
	dcache_inv_range(fb_therm_front_addr(), FB_THERM_SIZE);
	for (k = 0; k < 16u; k++)
		hdr[k] = 0u;
	hdr[0] = 0x35315445u;                                /* "ET15" */
	hdr[1] = 0x31474244u;                                /* "DBG1" */
	hdr[2] = 1u;
	hdr[3] = g_set.palette;
	hdr[4] = cam.learn_mask;
	hdr[5] = cam.yuv_order;
	for (k = 0; k < 4u; k++)
		hdr[6u + k] = cam.yuv_err[k];
	hdr[10] = 0x112u;                                    /* the DEFE input format the picture was converted with (defe.c) */
	hdr[11] = 0x31600u;
	hdr[12] = sizeof(cam.learned);
	hdr[13] = FB_THERM_SIZE;
	part[0] = (const uint8_t *)hdr; len[0] = 64u;
	part[1] = (const uint8_t *)(uintptr_t)p.raw_addr; len[1] = 0x31600u;
	part[2] = (const uint8_t *)cam.learned; len[2] = sizeof(cam.learned);
	part[3] = (const uint8_t *)(uintptr_t)fb_therm_front_addr(); len[3] = FB_THERM_SIZE;
	r = store_debug_save(part, len, 4u, num);
	cam_video_pause(0);
	return r;
}

/* ------------------------------------------------------------------ screen recording (rec.c) */
/* end a running recording (finalised on the card) with the right sound / message; why = enum rec_stop */
void app_rec_end(uint32_t why)
{
	const struct rec_status *st = rec_status();

	if (!st->on)
		return;
	rec_stop(why);
	snd_play(SND_REC_OFF);
	ui_rec_ended(why);
}

/* MARK long on the live screen: start / stop; 0 started or stopped, <0 refused (the UI says why) */
int app_rec_toggle(void)
{
	int r;

	if (rec_status()->on) {
		app_rec_end(RS_USER);
		return 0;
	}
	if (!store_present())
		return -1;
	if (AS.usb_active)
		return -2;
	if (AS.batt_crit)
		return -3;
	if (store_locked())
		return -7;
	r = rec_start();
	if (r == 0) {
		snd_play(SND_REC_ON);
		A.last_input_ms = now_ms();
	}
	return r;
}

/* ------------------------------------------------------------------ input */
static void handle_keys(void)
{
	uint16_t code;
	const struct at32_state *a = at32_get_state();

	if (at32_take_power_short()) {                       /* short Power press: screen off / on */
		A.last_input_ms = now_ms();
		A.last_key_events = a->key_events;              /* this frame must not also count as "first key wakes" */
		if (AS.sleeping) {
			AS.sleeping = 0u;
			lcd_set_brightness(g_set.brightness);
			ui_wake();
		} else {
			app_rec_end(RS_SLEEP);                          /* the screen goes dark: a recording of it ends */
			AS.sleeping = 1u;
			lcd_set_brightness(0u);
		}
	}
	if (a->key_events != A.last_key_events) {
		A.last_key_events = a->key_events;
		A.last_input_ms = now_ms();
		if (AS.sleeping) {                                /* first key only wakes (stock) */
			AS.sleeping = 0u;
			lcd_set_brightness(g_set.brightness);
			ui_wake();
			while (at32_pop_key(&code))
				;
			ui_key_swallow(now_ms());                   /* the rest of that press (hold frames, release) does nothing either */
			return;
		}
	}
	while (at32_pop_key(&code)) {
		uint32_t ev = (uint32_t)(code >> 8), mask = code & 0xFFu, cell, found = 0u;

		ui_raw_key(code);
		for (cell = 0u; cell < 4u; cell++) {
			if (ui_keymap[cell] == mask) {
				found = 1u;
				break;
			}
		}
		if (!found && mask == 0x10u)
			cell = 4u;                                     /* side button left */
		else if (!found && mask == 0x20u)
			cell = 5u;                                     /* side button right */
		else if (!found)
			continue;
		ui_key_event(cell, ev, now_ms());                  /* short / long / hold / release: the screen's key policy decides (UI_KEYS.md) */
	}
	ui_key_tick(now_ms());
}

/* ------------------------------------------------------------------ USB mass storage mode
 * Offered while the AT32 reports a connected cable (status bit 5, "charging"): the MUSB device is started and listens for
 * a bus reset for 2.5 s (a plain charger never resets the bus). A reset = a host: the camera pauses, the card belongs to the
 * host until the cable goes away (AT32 flag low for 2 s), the host ejects it or the user exits. FatFs is mounted afresh
 * afterwards, because the host may have changed the volume. Only the FAT partition is exposed (store_msc_disk). */
static void usb_leave(void)
{
	musb_stop();
	if (AS.usb_active) {
		store_remount();
		cam_video_pause(0);
		AS.usb_active = 0u;
		ui_usb_leave();
	}
	AS.usb_exit_req = 0u;
	AS.usb_host = 0u;
	AS.usb_start_req = 0u;
	AS.usb_offer = 0u;
	A.usb_state = USB_OFF;
	A.usb_last_try = now_ms();
}

static void usb_service(void)
{
	const struct at32_state *a = at32_get_state();
	uint32_t t = now_ms(), chg = a->batt_charging;

	switch (A.usb_state) {
	case USB_OFF:
		if (chg && !A.usb_prev_chg) {
			A.usb_want = 1u;                                      /* cable (or charger) just appeared */
			A.usb_hold_until = 0u;
		}
		if (!chg)
			A.usb_want = 0u;
		if (g_set.usb_off || !store_present() || A.chime == 0u)
			break;
		if (chg && t >= A.usb_hold_until && (A.usb_want || (t - A.usb_last_try) >= 20000u) && !AS.sleeping) {
			A.usb_last_try = t;
			A.usb_want = 0u;
			if (store_msc_disk(&usb_disk) == 0 && musb_start(&usb_disk) == 0) {
				A.usb_state = USB_LISTEN;
				A.usb_t0 = t;
				msc_set_online(0);                                    /* until the user accepts: an empty reader */
			}
		}
		break;
	case USB_LISTEN:
		musb_poll();
		if (musb_reset_seen()) {                                      /* a host: offer the session, the camera keeps running */
			A.usb_state = USB_HOST;
			A.usb_nochg_ms = 0u;
			AS.usb_host = 1u;
			AS.usb_offer = 1u;
			AS.usb_start_req = 0u;
		} else if (!chg || (t - A.usb_t0) >= 2500u) {
			usb_leave();
		}
		break;
	case USB_HOST:
		musb_poll();                                                  /* the host enumerates the (offline) reader */
		if (!chg) {
			if (!A.usb_nochg_ms)
				A.usb_nochg_ms = t ? t : 1u;
		} else {
			A.usb_nochg_ms = 0u;
		}
		if ((A.usb_nochg_ms && (t - A.usb_nochg_ms) >= 2000u) || g_set.usb_off) {
			usb_leave();
		} else if (AS.usb_start_req) {
			AS.usb_start_req = 0u;
			AS.usb_offer = 0u;
			app_rec_end(RS_USB);                                /* the card goes to the PC: the recording is finalised first */
			vplay_close();                                      /* ... and a video being played is closed */
			A.usb_state = USB_ACTIVE;
			cam_video_pause(1);
			AS.usb_active = 1u;
			AS.usb_exit_req = 0u;
			A.last_input_ms = t;
			msc_set_online(1);
			ui_usb_enter();
		}
		break;
	default:
		musb_poll();
		if (!chg) {
			if (!A.usb_nochg_ms)
				A.usb_nochg_ms = t ? t : 1u;
		} else {
			A.usb_nochg_ms = 0u;
		}
		if (chg && !g_set.usb_off && (msc_ejected() || AS.usb_exit_req) && !(A.usb_nochg_ms && (t - A.usb_nochg_ms) >= 2000u)) {
			/* the user left the session / the host ejected the disk, the cable is still there: the controller stays connected as an
			 * EMPTY reader (the PC keeps the device, shows "no medium"), the camera runs again and the menu entry "USB-диск" brings
			 * the card back to the PC (media-change attention) */
			msc_set_online(0);
			msc_abort_data();                                     /* M3: nothing of a running WRITE(10) may land after the remount */
			store_remount();
			cam_video_pause(0);
			AS.usb_active = 0u;
			ui_usb_leave();
			AS.usb_exit_req = 0u;
			AS.usb_start_req = 0u;
			AS.usb_offer = 0u;
			AS.usb_host = 1u;
			A.usb_nochg_ms = 0u;
			A.usb_state = USB_HOST;
		} else if ((A.usb_nochg_ms && (t - A.usb_nochg_ms) >= 2000u) || msc_ejected() || AS.usb_exit_req || g_set.usb_off) {
			usb_leave();
		} else if ((t - A.usb_stat_ms) >= 500u) {
			const struct msc_stats *st = musb_stats();

			A.usb_stat_ms = t;
			AS.usb_blocks_r = st->blocks_r;
			AS.usb_blocks_w = st->blocks_w;
		}
		break;
	}
	A.usb_prev_chg = chg;
}

/* E1: the loader counts a start as a possible crash until the OS says it is up: ~2 s of main loop, or an orderly power-off (the delay is a variable so the tests can change it) */
volatile uint32_t app_boot_ok_ms = 2000u;

volatile uint32_t app_healthy_ms = 300000u;             /* a session this long without a crash forgets earlier crash evidence (tests change it) */

static void power_off(void)
{
	app_rec_end(RS_POWER);                              /* a running recording is finalised (index + header) before the power goes */
	fault_run_mark(0);                                  /* R1: an orderly end - the loader must not read the next start as a crash */
	if (!AS.usb_active)
		(void)store_boot_ok(3);                         /* an orderly end is not a crash */
	at32_power_off();                                   /* 0x21(00) x3 + WDT reset, never returns */
}

/* ------------------------------------------------------------------ services: sleep, auto-off, alarm */
static void services(void)
{
	uint32_t t = now_ms();
	const struct at32_state *a = at32_get_state();
	uint32_t sleep_s = settings_sleep_s(&g_set), off_s = settings_off_s(&g_set);

	if (AS.usb_active || rec_status()->on)
		A.last_input_ms = t;                                 /* a running USB session / recording keeps the device awake */
	if (!AS.sleeping && sleep_s && (t - A.last_input_ms) >= sleep_s * 1000u) {
		AS.sleeping = 1u;
		lcd_set_brightness(0u);
	}
	if (AS.alarm_on && !AS.alarm_muted)
		A.alarm_seen_ms = t ? t : 1u;                        /* L5: an alarm that is sounding is activity: no auto power-off under it */
	if (off_s && (t - A.last_input_ms) >= off_s * 1000u && (!A.alarm_seen_ms || (t - A.alarm_seen_ms) >= off_s * 1000u)) {
		if (store_present() && AS.menu_dirty)
			(void)store_settings_save(&g_set);
		snd_play(SND_POWEROFF);
		power_off();
	}
	/* live-screen changes (palette, range) are written 3 s after the last one so a battery pull loses nothing */
	if (AS.menu_dirty && !AS.usb_active && (t - A.dirty_ms) >= 3000u) {
		if (!store_present() || store_settings_save(&g_set) == 0)
			AS.menu_dirty = 0u;
		else
			A.dirty_ms = t + 7000u;                              /* L3: a failed save is retried (10 s later), not forgotten */
	}
	if (cam.learn_seq != A.lut_seq) {                            /* a palette ramp was learned: cache it on the card (3 s later, never during a USB session) */
		if (!A.lut_dirty_ms)
			A.lut_dirty_ms = t ? t : 1u;
		if (!AS.usb_active && (t - A.lut_dirty_ms) >= 3000u) {
			if (!store_present() || store_lut_save(cam.learned, cam.learn_mask) == 0) {
				A.lut_seq = cam.learn_seq;
				A.lut_dirty_ms = 0u;
			} else {
				A.lut_dirty_ms = t + 7000u;                      /* L3: retried later */
			}
		}
	}
	/* M1: like the stock firmware - battery level <= 1 without a charger for 90 s: orderly power-off (settings saved, no write in flight) */
	if (a->batt_valid && a->batt_level <= 1u && !a->batt_charging) {
		if (!A.low_since)
			A.low_since = t ? t : 1u;
		AS.batt_crit = (t - A.low_since) >= 60000u;
		if (AS.batt_crit)
			app_rec_end(RS_BATTERY);
		if ((t - A.low_since) >= 90000u && !AS.usb_active) {
			app_save_settings_now();
			ui_power_off_screen();
			snd_play(SND_POWEROFF);
			power_off();
		}
	} else {
		A.low_since = 0u;
		AS.batt_crit = 0u;
	}
	if ((t - A.last_batt_ms) >= (A.usb_state != USB_OFF ? 1000u : 3000u)) {
		at32_poll_battery();
		A.last_batt_ms = t;
	}
	/* over-temperature alarm with hysteresis; LED blinks through AT32 0x22 (sound: see FEATURES / report) */
	if (g_set.alarm_en) {
		struct cam_pub p;
		if (!cam_get_pub(&p))
			p.max_x10 = -1000;
		if (!AS.alarm_on && p.max_x10 >= (int32_t)g_set.alarm_c * 10)
			AS.alarm_on = 1u;
		else if (AS.alarm_on && p.max_x10 < ((int32_t)g_set.alarm_c - 2) * 10)
			AS.alarm_on = 0u;
	} else {
		AS.alarm_on = 0u;
	}
	if (!AS.alarm_on)
		AS.alarm_muted = 0u;
	snd_alarm(AS.alarm_on && !AS.alarm_muted && g_set.sound);
	if (AS.alarm_on && !AS.alarm_muted) {
		if ((t - A.alarm_blink_ms) >= 300u) {
			A.alarm_blink_ms = t;
			A.alarm_led = !A.alarm_led;
			at32_set_led((uint8_t)A.alarm_led);
		}
		if (AS.sleeping) {                                 /* an alarm wakes the screen */
			AS.sleeping = 0u;
			lcd_set_brightness(g_set.brightness);
		}
	} else if (A.alarm_led) {
		A.alarm_led = 0u;
		at32_set_led((uint8_t)AS.torch);
	}
	(void)a;
}

/* ------------------------------------------------------------------ idle hook while waiting (LCD init) and main */
#define WDT_RUN_IDX 8u                                 /* 10 s: longer than every bounded blocking path (photo save, SD init, delete-all feeds itself) */

static uint32_t prep_t0, prep_draw;

static void bg_idle(void);

/* the first-boot expand takes long on big cards: keep serving the AT32 / camera and redraw the plate with the seconds (E5) */
static void expand_idle(void)
{
	uint32_t t = now_ms();

	bg_idle();
	if (t - prep_draw >= 500u) {
		prep_draw = t;
		ui_card_prep_screen((t - prep_t0) / 1000u);
	}
}

static void bg_idle(void)
{
	wdt_feed();
	at32_poll();
	if (!A.charge_mode)
		cam_service();                                  /* charge-only start: the module is not brought up */
}

void m1_main(void)
{
	wdt_disable();
	fault_collect();                                    /* a crash of the previous run (DRAM block) -> debug screen */
	fault_run_mark(0);                                  /* the loader has read the running marker; this session sets it again when its main loop starts */
	clk_ensure_boot0_safe();
	cpu_select();
	mmu_init_enable();
	timer_init();
	irq_init();
	irq_global_enable();
#ifdef ENABLE_UART1_CONSOLE
	uart1_init_tx(460800u);
	uart1_puts("\n[" BUILD_ID "] boot\n");
#endif
	cam_init();
	snd_init();
	sd_idle_hook = bg_idle;                             /* long card-busy waits (recording, photos) keep the AT32 and the camera served */
	cam.marks[MK_APP_START] = 0u;
	settings_defaults(&g_set);
	ui_set_lang(g_set.lang);
	cfg_from_settings();
	fb_init();
	ui_init();
	at32_boot();
	if (AS_boot.path == BP_OFF)
		at32_power_off();
	A.charge_mode = AS_boot.path == BP_CHARGE;
	lcd_set_idle_hook(bg_idle);
	lcd_init(fb_therm_front_addr(), fb_ui_front_addr());
	if (A.charge_mode) {                                    /* a Power press may still be on its way (frames after the SPL): listen a moment longer */
		const struct at32_state *cs = at32_get_state();
		uint32_t t0 = now_ms();

		while (now_ms() - t0 < 300u) {
			wdt_feed();
			at32_poll();
			if (cs->key_events || cs->pwr_log_n) {
				A.charge_mode = 0u;
				AS_boot.path = BP_NORMAL;
				AS_boot.why = BW_POWER_LATE;
				break;
			}
		}
	}
	if (A.charge_mode) {
		/* the charge screen: always visible - full backlight (the proven GPIO path) for 5 s, then dimmed, dark after 60 s;
		 * any key lights it again; Power held 2 s starts the camera; the cable gone for 3 s switches off */
		uint32_t t_lit = now_ms(), t_draw = 0u, nocable = 0u, keys = 0u, phase = 0u, lvl = 100u;
		const struct at32_state *cs = at32_get_state();
		uint16_t code;

		lcd_set_brightness(100u);
		for (;;) {
			uint32_t t = now_ms(), want;

			wdt_feed();
			at32_poll();
			while (at32_pop_key(&code))
				;
			if (cs->key_events != keys || at32_take_power_short()) {
				keys = cs->key_events;
				t_lit = t;                                  /* any key: the screen comes back */
			}
			if (t - A.last_batt_ms >= 3000u || !A.last_batt_ms) {
				at32_poll_battery();
				A.last_batt_ms = t ? t : 1u;
			}
			if (cs->power_off_requested) {                  /* the long press (2 s) = start the camera, like the stock charge screen */
				at32_power_ignore(1, 0);                    /* the rest of this hold must not count as a power-off */
				break;
			}
			if (cs->batt_valid && !cs->batt_charging) {   /* the cable went away: switch off (the AT32 cuts power) */
				if (!nocable)
					nocable = t ? t : 1u;
				if (t - nocable >= 3000u) {
					ui_power_off_screen();
					at32_power_off();
				}
			} else {
				nocable = 0u;
			}
			want = (t - t_lit) < 5000u ? 100u : ((t - t_lit) < 60000u ? 40u : 0u);
			if (want != lvl) {
				lvl = want;
				if (want)
					lcd_set_brightness(want);
				else
					lcd_set_backlight(0u);
			}
			if (t - t_draw >= 500u) {
				t_draw = t;
				phase++;
				ui_charge_screen(cs->batt_valid ? cs->batt_level : 0u, cs->batt_charging, phase);
			}
		}
		A.charge_mode = 0u;
		lcd_set_brightness(g_set.brightness);
	}
	cam_show_enable();
	A.last_input_ms = now_ms();
	(void)ui_frame(now_ms() + 100u);                   /* first UI frame (status, soft keys) before the SD card is touched */

	/* SD card: settings + photos. Video keeps running from the interrupts meanwhile. */
	if (store_open() == 0) {
		cam_mark(MK_SD_READY);
		if (store_expand_needed()) {                        /* first start of the install image on a bigger card */
			int er;

			prep_t0 = now_ms();
			ui_card_prep_screen(0u);
			store_idle_hook = expand_idle;                  /* AT32 + camera bring-up keep being served, the plate counts the seconds */
			er = store_expand_run();
			store_idle_hook = 0;
			if (er < 0) {                                   /* E10: not silent - saves are locked until the next start repeats it */
				AS.card_fail = (uint32_t)(-er);
				ui_toast_error(S_CARD_FAIL, S_CARD_FAIL_SUB);
			}
		}
		if (store_settings_load(&g_set) == 0)
			settings_sanitize(&g_set);
		else
			settings_defaults(&g_set);
		{
			static uint16_t lut[15][64];
			uint32_t mask = 0u;

			if (store_lut_load(lut, &mask) == 0 && mask)
				cam_learn_load(lut, mask);              /* real palette colours from an earlier session */
			A.lut_seq = cam.learn_seq;
		}
		cam_mark(MK_SETTINGS);
		cfg_from_settings();
		ui_set_lang(g_set.lang);
		if (rec_recover() > 0)                              /* a recording cut by a power loss gets its index and header */
			ui_rec_ended(0u);
	}
	lcd_set_brightness(g_set.brightness);
	wdt_arm(WDT_RUN_IDX);                               /* from here on a hung main loop ends in a reset */

	for (;;) {
		uint32_t t = now_ms();

		if (!A.loop_t0) {
			A.loop_t0 = t ? t : 1u;
			fault_run_mark(1);                          /* R1: from here on a reset (watchdog / exception) counts as a crash for the loader */
		}
		if (!A.boot_ok_done && (t - A.loop_t0) >= app_boot_ok_ms && !AS.usb_active) {          /* the main loop runs: the loader's failed-start count goes (E1) */
			A.boot_ok_done = 1u;
			(void)store_boot_ok(1);
		}
		if (!A.healthy_done && (t - A.loop_t0) >= app_healthy_ms && !AS.usb_active) {          /* minutes without a crash: earlier crash evidence goes */
			A.healthy_done = 1u;
			(void)store_boot_ok(2);
		}
		wdt_feed();                                     /* only the main loop (and its idle hook / SD transfers) feeds: never an ISR */

		at32_poll();
		handle_keys();
		cam_service();
		snd_service();
		if (!A.chime && t > 1200u && cam.marks[MK_FIRST_FRAME] != 0xFFFFFFFFu) {
			A.chime = 1u;
			snd_play(SND_START);
		}
		if (at32_get_state()->power_off_requested) {
			app_save_settings_now();
			ui_power_off_screen();
			snd_play(SND_POWEROFF);
			power_off();
		}
		services();
		time_service();
		usb_service();
		if (cam.state == CAM_NO_SIGNAL && t > 4000u)
			AS.no_signal_hint = 1u;
		{
			uint32_t want = (uint32_t)ui_pauses_video();

			if (want != A.video_paused_by_ui) {
				A.video_paused_by_ui = want;
				if (want)
					app_rec_end(RS_GALLERY);                /* the gallery reads the card and stops the picture */
				else
					vplay_close();                          /* left the viewer some other way: the camera's buffer back */
				cam_video_pause((int)want);
			}
		}
		rec_service(now_ms());
		vplay_service(now_ms());
		if (!AS.sleeping) {
			uint32_t t0 = timer_us();

			if (ui_frame(t)) {
				AS.ui_us = timer_us() - t0;
				if (AS.ui_us > AS.ui_us_max)
					AS.ui_us_max = AS.ui_us;
			}
		}
	}
}
