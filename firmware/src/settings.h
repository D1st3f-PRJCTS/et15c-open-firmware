#ifndef ET15C_SETTINGS_H
#define ET15C_SETTINGS_H

#include <stdint.h>

/* Persistent user settings (see store.c: two CRC-protected copies in the reserved blocks before LBA 2048). */
struct settings {
	uint8_t palette;           /* 0..14, module palette order of the manual */
	uint8_t range;             /* 0 -20~150, 1 100~550, 2 auto */
	uint8_t emissivity;        /* percent 10..99 */
	uint8_t units;             /* 0 C, 1 F */
	uint16_t distance_cm;      /* 1..1000 */
	int16_t comp_x10;          /* 0.1 C */
	uint8_t brightness;        /* 10..100 */
	uint8_t sleep_idx;         /* 0 never, 1..4 = 20 / 60 / 120 / 240 s (stock cfg+0x24) */
	uint8_t off_idx;           /* 0 never, 1..3 = 300 / 600 / 1200 s (stock cfg+0x26) */
	uint8_t sound;
	uint8_t alarm_en;
	uint8_t lang;              /* enum ui_lang */
	int16_t alarm_c;           /* alarm threshold, whole degrees C */
	uint8_t dt[6];             /* date/time at dt_base_s: year-2000, month, day, hour, minute, second */
	uint32_t dt_base_s;        /* uptime (s) when dt was set */
	uint32_t next_photo;       /* hint for the next file number (the card is always re-scanned) */
	uint8_t volume;            /* 10..100 % (0 in old blocks = default 70) */
	uint8_t usb_off;           /* 1 = the USB mass-storage mode is disabled (0 = enabled, also in old blocks) */
	uint8_t photo_fmt;         /* 0 = radiometric JPEG (default, also in old blocks), 1 = stock-compatible BMP */
	uint8_t rec_open[4];       /* number of a screen recording that is not finalised yet (LE u32, 0 = none): repaired at the next start */
	uint8_t reserved[17];
};

void settings_defaults(struct settings *s);
void settings_sanitize(struct settings *s);          /* clamp every field into its legal range */
uint32_t settings_sleep_s(const struct settings *s); /* 0 = never */
uint32_t settings_off_s(const struct settings *s);

extern struct settings g_set;

/* current date/time = the stored base + uptime, with calendar carry (no RTC on the board) */
void settings_clock(const struct settings *s, uint32_t uptime_s, uint8_t out[6]);

#endif
