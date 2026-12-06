#include "settings.h"

struct settings g_set;

void settings_defaults(struct settings *s)
{
	uint32_t i;
	uint8_t *p = (uint8_t *)s;

	for (i = 0; i < sizeof(*s); i++)
		p[i] = 0u;
	s->palette = 9u;                 /* stock default (COLOR 2) */
	s->range = 0u;
	s->emissivity = 95u;
	s->distance_cm = 30u;
	s->brightness = 100u;
	s->sleep_idx = 2u;               /* 60 s */
	s->off_idx = 2u;                 /* 600 s */
	s->sound = 1u;
	s->lang = 1u;                    /* LANG_UA */
	s->volume = 70u;
	s->alarm_en = 0u;
	s->alarm_c = 80;
	s->dt[0] = 26u;
	s->dt[1] = 1u;
	s->dt[2] = 1u;
}

void settings_sanitize(struct settings *s)
{
	if (s->usb_off > 1u)
		s->usb_off = 0u;
	if (s->photo_fmt > 1u)
		s->photo_fmt = 0u;
	if (!s->volume)
		s->volume = 70u;
	if (s->volume < 10u)
		s->volume = 10u;
	if (s->volume > 100u)
		s->volume = 100u;
	if (s->palette > 14u)
		s->palette = 9u;
	if (s->range > 2u)
		s->range = 0u;
	if (s->emissivity < 10u || s->emissivity > 99u)
		s->emissivity = 95u;
	if (s->units > 1u)
		s->units = 0u;
	if (s->distance_cm < 1u || s->distance_cm > 1000u)
		s->distance_cm = 30u;
	if (s->comp_x10 < -500 || s->comp_x10 > 500)
		s->comp_x10 = 0;
	if (s->brightness < 10u || s->brightness > 100u)
		s->brightness = 100u;
	if (s->sleep_idx > 4u)
		s->sleep_idx = 2u;
	if (s->off_idx > 3u)
		s->off_idx = 2u;
	if (s->lang > 1u)
		s->lang = 0u;
	if (s->alarm_c < 0 || s->alarm_c > 1500)
		s->alarm_c = 80;
	if (s->dt[1] < 1u || s->dt[1] > 12u || s->dt[2] < 1u || s->dt[2] > 31u || s->dt[3] > 23u || s->dt[4] > 59u ||
	    s->dt[5] > 59u) {
		s->dt[0] = 26u; s->dt[1] = 1u; s->dt[2] = 1u; s->dt[3] = 0u; s->dt[4] = 0u; s->dt[5] = 0u;
	}
}

/* exported (const) so the offline tests can shorten the timeouts in RAM */
const uint16_t settings_sleep_tbl[5] = { 0u, 20u, 60u, 120u, 240u };
const uint16_t settings_off_tbl[4] = { 0u, 300u, 600u, 1200u };

uint32_t settings_sleep_s(const struct settings *s)
{
	return settings_sleep_tbl[s->sleep_idx < 5u ? s->sleep_idx : 0u];
}

uint32_t settings_off_s(const struct settings *s)
{
	return settings_off_tbl[s->off_idx < 4u ? s->off_idx : 0u];
}

static uint32_t mdays(uint32_t y, uint32_t m)
{
	static const uint8_t d[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
	if (m == 2u && ((y & 3u) == 0u))                       /* 2000..2099: every 4th year is a leap year */
		return 29u;
	return d[m - 1u];
}

void settings_clock(const struct settings *s, uint32_t uptime_s, uint8_t out[6])
{
	uint32_t add = uptime_s - s->dt_base_s;
	uint32_t y = s->dt[0], mo = s->dt[1], d = s->dt[2], h = s->dt[3], mi = s->dt[4], se = s->dt[5];
	uint32_t days;

	se += add % 60u;
	add /= 60u;
	mi += add % 60u;
	add /= 60u;
	h += add % 24u;
	days = add / 24u;
	if (se >= 60u) { se -= 60u; mi++; }
	if (mi >= 60u) { mi -= 60u; h++; }
	if (h >= 24u) { h -= 24u; days++; }
	while (days--) {
		if (++d > mdays(y, mo)) {
			d = 1u;
			if (++mo > 12u) {
				mo = 1u;
				y++;
			}
		}
	}
	out[0] = (uint8_t)y;
	out[1] = (uint8_t)mo;
	out[2] = (uint8_t)d;
	out[3] = (uint8_t)h;
	out[4] = (uint8_t)mi;
	out[5] = (uint8_t)se;
}
