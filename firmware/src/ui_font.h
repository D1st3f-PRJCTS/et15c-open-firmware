#ifndef ET15C_FONT_H
#define ET15C_FONT_H

#include <stdint.h>

/* GENERATED enum list - see tools/mkfont.py */
enum font_id {
	FONT_F11R,
	FONT_F11S,
	FONT_F12R,
	FONT_F12S,
	FONT_F13S,
	FONT_F14R,
	FONT_F14S,
	FONT_F15S,
	FONT_F22S,
	FONT_F18R,
	FONT_F40S,
	FONT_F52S,
	FONT_COUNT
};

struct glyph {                /* 4-bit alpha bitmap, row-major, two pixels per byte (high nibble first), byte aligned per glyph */
	uint16_t cp;
	uint8_t w, h;
	int8_t x, y;                /* ink offset from the pen position / baseline (y = top row, negative = above) */
	uint8_t adv;
	uint32_t off;
};

struct font {
	const struct glyph *g;
	uint16_t n;
	uint8_t px, ascent, descent, digit_w;
};

extern const struct font ui_fonts[FONT_COUNT];
extern const uint8_t font_pix[];

#endif
