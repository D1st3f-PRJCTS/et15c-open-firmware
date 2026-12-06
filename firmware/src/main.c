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
#include "sensor.h"

#ifdef M3
#include "boot3.h"
#include "twi.h"
#define BUILD_ID "ET15C-M3"
#else
#define BUILD_ID "ET15C-M2"
#endif

static void fmt_uint(char *dst, uint32_t v)
{
	char tmp[12];
	int n = 0, i = 0;
	if (v == 0u) {
		dst[0] = '0';
		dst[1] = '\0';
		return;
	}
	while (v > 0u) {
		uint32_t q = udiv32(v, 10u);
		uint32_t r = v - q * 10u;
		tmp[n++] = (char)('0' + r);
		v = q;
	}
	while (n > 0)
		dst[i++] = tmp[--n];
	dst[i] = '\0';
}

static char *append_str(char *dst, const char *s)
{
	while (*s)
		*dst++ = *s++;
	*dst = '\0';
	return dst;
}

static char *append_hex8(char *dst, uint8_t v)
{
	static const char hex[] = "0123456789ABCDEF";
	*dst++ = hex[(v >> 4) & 0xFu];
	*dst++ = hex[v & 0xFu];
	*dst = '\0';
	return dst;
}

static void fmt_temp_x10(char *dst, int32_t t10)
{
	char num[12];
	char *p = dst;
	uint32_t abs_v;
	if (t10 < 0) {
		*p++ = '-';
		abs_v = (uint32_t)(-t10);
	} else {
		abs_v = (uint32_t)t10;
	}
	uint32_t whole = udiv32(abs_v, 10u);
	uint32_t frac = abs_v - whole * 10u;
	fmt_uint(num, whole);
	p = append_str(p, num);
	*p++ = '.';
	*p++ = (char)('0' + frac);
	*p++ = 'C';
	*p = '\0';
}

static void handle_keys(uint32_t *led_cooldown_ms)
{
	uint16_t code;
	while (at32_pop_key(&code)) {
		uint8_t ev = (uint8_t)(code >> 8);
		uint8_t btn = (uint8_t)(code & 0xFFu);
		const struct sensor_state *ss = sensor_get_state();

		if (ev == 0x01u) {
			if (btn == 0x20u) {
				sensor_set_palette((uint8_t)((ss->palette + 1u) % SENSOR_NUM_PALETTES));
			} else if (btn == 0x10u) {
				uint8_t p = (ss->palette == 0u) ? (SENSOR_NUM_PALETTES - 1u) : (uint8_t)(ss->palette - 1u);
				sensor_set_palette(p);
			} else if (btn == 0x01u) {
				sensor_set_range((uint8_t)((ss->range + 1u) % SENSOR_NUM_RANGES));
			} else if (btn == 0x04u) {
				/* OK button while waiting -> retry sensor init */
				if (!ss->frame_valid) {
#ifdef M3
					m3_retry_sensor();
#else
					sensor_init();
#endif
				}
			}
		} else if (ev == 0x04u && btn == 0x10u) {
			uint8_t p = (ss->palette == 0u) ? (SENSOR_NUM_PALETTES - 1u) : (uint8_t)(ss->palette - 1u);
			sensor_set_palette(p);
		} else if (ev == 0x04u && btn == 0x20u) {
			sensor_set_palette((uint8_t)((ss->palette + 1u) % SENSOR_NUM_PALETTES));
		} else if ((ev == 0x06u || ev == 0x04u) && btn == 0x02u) {
			uint32_t now = timer_ms();
			if ((now - *led_cooldown_ms) >= 600u) {
				at32_set_led(!at32_get_state()->led_on);
				*led_cooldown_ms = now;
			}
		}
	}
}

static void draw_power_overlay(const struct at32_state *ast)
{
	if (ast->power_hold_active) {
		fb_fill_rect(50u, 200u, 220u, 44u, COL_RED);
		fb_draw_rect(50u, 200u, 220u, 44u, COL_WHITE);
		fb_draw_str(68u, 214u, "POWER OFF...", COL_WHITE, COL_RED, 2u);
	}
}

static void draw_hud(uint32_t frame_us, uint32_t fps)
{
	const struct at32_state *ast = at32_get_state();
	const struct sensor_state *sst = sensor_get_state();
	char line[40];
	char num[16];
	char *p;

#ifdef M3
	if (!sst->frame_valid) {
		m3_draw_boot_hud();
		draw_power_overlay(ast);
		return;
	}
#endif

	/* Clear transparent thermal viewport + redraw opaque top/bottom HUD */
	fb_fill_rect(0u, 1u, LCD_W, THERM_H, COL_TRANSP);

	/* Top status bar (y=0..25) */
	fb_fill_rect(0u, 0u, LCD_W, 26u, COL_BAR_BG);
	p = append_str(line, sensor_palette_name(sst->palette));
	p = append_str(p, " ");
	p = append_str(p, sensor_range_name(sst->range));
	p = append_str(p, " E.");
	fmt_uint(num, sst->emissivity);
	append_str(p, num);
	fb_draw_str(6u, 9u, line, COL_WHITE, COL_BAR_BG, 1u);

	/* Battery icon in top-right */
	fb_draw_rect(264u, 6u, 46u, 14u, COL_BORDER);
	fb_fill_rect(310u, 10u, 3u, 6u, COL_BORDER);
	fb_fill_rect(266u, 8u, 42u, 10u, COL_BLACK);
	if (ast->batt_valid) {
		uint32_t lvl = ast->batt_level > 5u ? 5u : ast->batt_level;
		uint32_t bcol = (lvl <= 1u && !ast->batt_charging) ? COL_RED :
		                ast->batt_charging ? COL_CYAN : COL_GREEN;
		if (lvl > 0u)
			fb_fill_rect(266u, 8u, lvl * 8u, 10u, bcol);
	}

	/* Center spot crosshair + big readout */
	fb_draw_crosshair(160u, 214u, 10u, COL_WHITE);
	if (sst->frame_valid) {
		/* Min / Max crosshairs on thermal layer */
		fb_draw_crosshair(sst->max_x, sst->max_y, 7u, COL_RED);
		fb_draw_crosshair(sst->min_x, sst->min_y, 7u, COL_CYAN);

		fmt_temp_x10(num, sst->center_x10);
		fb_fill_rect(108u, 34u, 104u, 22u, COL_BAR_BG);
		fb_draw_rect(108u, 34u, 104u, 22u, COL_BORDER);
		fb_draw_str(116u, 37u, num, COL_WHITE, COL_BAR_BG, 2u);
	} else {
		fb_fill_rect(44u, 198u, 232u, 30u, COL_PANEL);
		fb_draw_rect(44u, 198u, 232u, 30u, COL_ACCENT);
		fb_draw_str(54u, 206u, "WAIT THERMAL FRAME...", COL_ACCENT, COL_PANEL, 1u);
	}

	/* Bottom telemetry bar (y=428..479, opaque) */
	fb_fill_rect(0u, 428u, LCD_W, 52u, COL_PANEL);
	fb_fill_rect(0u, 428u, LCD_W, 1u, COL_BORDER);

	if (sst->frame_valid) {
		p = append_str(line, "MAX ");
		fmt_temp_x10(num, sst->max_x10); p = append_str(p, num);
		fb_draw_str(8u, 434u, line, COL_RED, COL_PANEL, 1u);

		p = append_str(line, "MIN ");
		fmt_temp_x10(num, sst->min_x10); p = append_str(p, num);
		fb_draw_str(168u, 434u, line, COL_CYAN, COL_PANEL, 1u);
	} else {
		p = append_str(line, "T:");
		fmt_uint(num, sst->twi_fail_step); p = append_str(p, num);
		p = append_str(p, "/");
		p = append_hex8(p, sst->twi_fail_stat);
		p = append_str(p, " L:");
		p = append_hex8(p, sst->twi_lcr);
		p = append_str(p, " P:");
		*p++ = sst->scl_in ? '1' : '0';
		*p++ = sst->sda_in ? '1' : '0';
		*p++ = '/';
		*p++ = sst->scl_nopull ? '1' : '0';
		*p++ = sst->sda_nopull ? '1' : '0';
		*p++ = sst->pe5_in ? '1' : '0';
		*p = '\0';
		p = append_str(p, " R:");
		fmt_uint(num, sst->resp_diag); p = append_str(p, num);
		p = append_str(p, "/");
		p = append_hex8(p, (uint8_t)(sst->resp_last_len >> 8));
		append_hex8(p, (uint8_t)(sst->resp_last_len & 0xFFu));
		fb_draw_str(8u, 434u, line, COL_MUTED, COL_PANEL, 1u);
	}

	p = append_str(line, BUILD_ID " F:");
	fmt_uint(num, sst->frames); p = append_str(p, num);
	p = append_str(p, " FPS:");
	fmt_uint(num, fps); p = append_str(p, num);
	p = append_str(p, " ");
	fmt_uint(num, frame_us); p = append_str(p, num);
	append_str(p, "us");
	fb_draw_str(8u, 450u, line, COL_YELLOW, COL_PANEL, 1u);

	if (sst->frame_valid) {
		p = append_str(line, "KEY:");
		if (ast->key_events > 0u) {
			p = append_str(p, at32_key_button_name(ast->last_key_code));
		} else {
			p = append_str(p, "NONE ");
		}
		p = append_str(p, " LED:");
		p = append_str(p, ast->led_on ? "ON " : "OFF");
		p = append_str(p, " I:");
		fmt_uint(num, sst->init_errs); p = append_str(p, num);
		p = append_str(p, " D:");
		fmt_uint(num, sst->dma_errs); p = append_str(p, num);
#ifdef M3
		/* raw YUV plane probe: (Y,U) of pixel 0 in rows 255, 224, 128 - tells data from display faults */
		p = append_str(p, " R:");
		{
			uint32_t k;
			for (k = 0u; k < 6u; k++)
				p = append_hex8(p, sst->raw_probe[k]);
		}
#endif
		*p = '\0';
	} else {
		p = append_str(line, "I:");
		fmt_uint(num, sst->init_errs); p = append_str(p, num);
		p = append_str(p, " D:");
		fmt_uint(num, sst->dma_errs); p = append_str(p, num);
		p = append_str(p, " E5:");
		fmt_uint(num, sst->vsync_irqs); p = append_str(p, num);
		p = append_str(p, " AT:");
		fmt_uint(num, ast->rx_frames); p = append_str(p, num);
		p = append_str(p, " S:");
		if (sst->i2c_found_cnt == 0u) {
			append_str(p, "NO");
		} else {
			uint32_t j;
			for (j = 0u; j < sst->i2c_found_cnt && j < 2u; j++) {
				if (j > 0u)
					p = append_str(p, ",");
				p = append_hex8(p, sst->i2c_found[j]);
			}
		}
	}
	fb_draw_str(8u, 464u, line, COL_MUTED, COL_PANEL, 1u);

#ifdef M3
	if ((int32_t)(timer_ms() - sst->rt_range_until_ms) < 0) {
		fb_fill_rect(70u, 300u, 180u, 30u, COL_PANEL);
		fb_draw_rect(70u, 300u, 180u, 30u, COL_ACCENT);
		fb_draw_str(84u, 308u, "RANGE...", COL_ACCENT, COL_PANEL, 2u);
	}
#endif
	draw_power_overlay(ast);
}

void m1_main(void)
{
	uint32_t last_batt_ms = 0u;
	uint32_t last_fps_ms = 0u;
	uint32_t fps_cnt = 0u;
	uint32_t fps = 0u;
	uint32_t last_ui_us = 0u;
	uint32_t led_cooldown_ms = 0u;
	uint32_t last_ui_draw_ms = 0u;

	wdt_disable();
	clk_ensure_boot0_safe();
	mmu_init_enable();
	timer_init();
	irq_init();
	irq_global_enable();

#ifdef ENABLE_UART1_CONSOLE
	uart1_init_tx(460800u);
	uart1_puts("\n[" BUILD_ID "] boot OK\n");
#endif

	fb_init();
	lcd_init(fb_therm_front_addr(), fb_ui_front_addr());
#ifdef M3
	draw_hud(0u, 0u);
	fb_present(0);
	m3_boot();
#else
	at32_init();
	sensor_init();
#endif

	draw_hud(0u, 0u);
	fb_present(0);

	last_fps_ms = timer_ms();
	last_ui_draw_ms = last_fps_ms;

	for (;;) {
		int got_therm;
		uint32_t now_ms;

		at32_poll();
		handle_keys(&led_cooldown_ms);

		if (at32_get_state()->power_off_requested) {
			draw_hud(last_ui_us, fps);
			fb_present(0);
#ifdef ENABLE_UART1_CONSOLE
			uart1_puts("[" BUILD_ID "] power off\n");
#endif
			at32_power_off();
		}

#ifdef M3
		sensor_m3_service();                 /* queued runtime commands, one per call, 400 ms apart */
#endif
		got_therm = sensor_poll_frame(fb_therm_back_addr());
		if (got_therm)
			fps_cnt++;

		now_ms = timer_ms();
		if ((now_ms - last_fps_ms) >= 1000u) {
			fps = fps_cnt;
			fps_cnt = 0u;
			last_fps_ms = now_ms;
		}
		if ((now_ms - last_batt_ms) >= 3000u) {
			at32_poll_battery();
			last_batt_ms = now_ms;
		}

		/* Present immediately on new thermal frame or at least every ~50 ms for UI */
		if (got_therm || (now_ms - last_ui_draw_ms) >= 50u) {
			uint32_t t0 = timer_us();
			draw_hud(last_ui_us, fps);
			last_ui_us = timer_us() - t0;
#ifdef M3
			fb_present(0);                   /* thermal layer is flipped by the VBlank ISR */
#else
			fb_present(got_therm);
#endif
			last_ui_draw_ms = now_ms;
		}
	}
}
