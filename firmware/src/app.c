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

static void at32_boot(void)
{
	const struct at32_state *a;
	volatile uint32_t *r = (volatile uint32_t *)SPL_RES;

	at32_m3_begin();
	if (spl_handover()) {
		uint32_t flags = r[0x0Cu / 4u];
		uint32_t reason = r[0xB0u / 4u] ? r[0xB0u / 4u] : r[0xB4u / 4u];

		at32_m3_import(r[0xD4u / 4u], (flags & (1u << 9)) ? 1 : 0, reason, !(flags & (1u << 19)), r[0xD8u / 4u]);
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

	if (!store_present() || AS.usb_active || !cam_get_pub(&p))
		return -1;
	snd_play(SND_SHUTTER);                               /* plays by DMA while the file is written */
	in.max_x10 = p.max_x10;
	in.min_x10 = p.min_x10;
	in.ctr_x10 = p.center_x10;
	in.palette = g_set.palette;
	in.range = g_set.range;
	in.units = g_set.units;
	in.emissivity = g_set.emissivity;
	in.comp_x10 = g_set.comp_x10;
	if (!app_clock(in.dt)) {                              /* no clock: a monotonically increasing counter instead of a fake date */
		uint32_t n = ++g_set.next_photo;

		in.dt[3] = (uint8_t)(n >> 16);
		in.dt[4] = (uint8_t)(n >> 8);
		in.dt[5] = (uint8_t)n;
		AS.menu_dirty = 1u;
		A.dirty_ms = now_ms();
	}
	in.plane = (const uint8_t *)(uintptr_t)(p.raw_addr + 0x1600u);
	cam_video_pause(1);
	r = store_photo_save(&in, num);
	cam_video_pause(0);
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
			return;
		}
	}
	while (at32_pop_key(&code)) {
		uint32_t ev = (uint32_t)(code >> 8), mask = code & 0xFFu, kind, cell, found = 0u;

		ui_raw_key(code);
		if (ev == 0x01u || ev == 0x04u)
			snd_play(SND_CLICK);
		if (ev == 0x01u)
			kind = UK_SHORT;
		else if (ev == 0x04u)
			kind = UK_LONG;
		else if (ev == 0x06u)
			kind = UK_REPEAT;
		else
			continue;                                  /* release etc. */
		for (cell = 0u; cell < 4u; cell++) {
			if (ui_keymap[cell] == mask) {
				found = 1u;
				break;
			}
		}
		if (found)
			ui_key(cell, kind);
		else if (mask == 0x10u)
			ui_key(4u, kind);                              /* side button left: palette - */
		else if (mask == 0x20u)
			ui_key(5u, kind);                              /* side button right: palette + */
	}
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
		if ((A.usb_nochg_ms && (t - A.usb_nochg_ms) >= 2000u) || msc_ejected() || AS.usb_exit_req || g_set.usb_off) {
			if (chg)
				A.usb_hold_until = t + 600000u;                       /* the user left the session: no new offer until the cable is replugged */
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

/* ------------------------------------------------------------------ services: sleep, auto-off, alarm */
static void services(void)
{
	uint32_t t = now_ms();
	const struct at32_state *a = at32_get_state();
	uint32_t sleep_s = settings_sleep_s(&g_set), off_s = settings_off_s(&g_set);

	if (AS.usb_active)
		A.last_input_ms = t;                                 /* a running USB session keeps the device awake */
	if (!AS.sleeping && sleep_s && (t - A.last_input_ms) >= sleep_s * 1000u) {
		AS.sleeping = 1u;
		lcd_set_brightness(0u);
	}
	if (off_s && (t - A.last_input_ms) >= off_s * 1000u) {
		if (store_present() && AS.menu_dirty)
			(void)store_settings_save(&g_set);
		snd_play(SND_POWEROFF);
		at32_power_off();                                    /* 0x21(00) x3 + WDT reset, never returns */
	}
	/* live-screen changes (palette, range) are written 3 s after the last one so a battery pull loses nothing */
	if (AS.menu_dirty && !AS.usb_active && (t - A.dirty_ms) >= 3000u) {
		AS.menu_dirty = 0u;
		if (store_present())
			(void)store_settings_save(&g_set);
	}
	if (cam.learn_seq != A.lut_seq) {                            /* a palette ramp was learned: cache it on the card (3 s later, never during a USB session) */
		if (!A.lut_dirty_ms)
			A.lut_dirty_ms = t ? t : 1u;
		if (!AS.usb_active && (t - A.lut_dirty_ms) >= 3000u) {
			A.lut_seq = cam.learn_seq;
			A.lut_dirty_ms = 0u;
			if (store_present())
				(void)store_lut_save(cam.learned, cam.learn_mask);
		}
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
static void bg_idle(void)
{
	at32_poll();
	cam_service();
}

void m1_main(void)
{
	wdt_disable();
	clk_ensure_boot0_safe();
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
	cam.marks[MK_APP_START] = 0u;
	settings_defaults(&g_set);
	ui_set_lang(g_set.lang);
	cfg_from_settings();
	fb_init();
	ui_init();
	at32_boot();
	lcd_set_idle_hook(bg_idle);
	lcd_init(fb_therm_front_addr(), fb_ui_front_addr());
	cam_show_enable();
	A.last_input_ms = now_ms();
	(void)ui_frame(now_ms() + 100u);                   /* first UI frame (status, soft keys) before the SD card is touched */

	/* SD card: settings + photos. Video keeps running from the interrupts meanwhile. */
	if (store_open() == 0) {
		cam_mark(MK_SD_READY);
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
	}
	lcd_set_brightness(g_set.brightness);

	for (;;) {
		uint32_t t = now_ms();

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
			at32_power_off();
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
				cam_video_pause((int)want);
			}
		}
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
