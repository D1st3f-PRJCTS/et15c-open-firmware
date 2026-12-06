#include "fb.h"
#include "soc.h"
#include "font.h"
#include "lcd.h"
#include "mmu.h"

static uint32_t therm_front;
static uint32_t therm_back;
static uint32_t ui_front;
static uint32_t ui_back;

static void fill_u32(uint32_t addr, uint32_t words, uint32_t val)
{
	volatile uint32_t *p = (volatile uint32_t *)(uintptr_t)addr;
	uint32_t i;
	for (i = 0u; i < words; i++)
		p[i] = val;
}

void fb_init(void)
{
	therm_front = FB_THERM0_ADDR;
	therm_back = FB_THERM1_ADDR;
	ui_front = FB_UI0_ADDR;
	ui_back = FB_UI1_ADDR;

	fill_u32(therm_front, THERM_W * THERM_H, COL_BLACK);
	fill_u32(therm_back, THERM_W * THERM_H, COL_BLACK);
	dcache_clean_range(therm_front, FB_THERM_SIZE);
	dcache_clean_range(therm_back, FB_THERM_SIZE);

	fill_u32(ui_front, LCD_W * LCD_H, COL_TRANSP);
	fill_u32(ui_back, LCD_W * LCD_H, COL_TRANSP);
	dcache_clean_range(ui_front, FB_UI_SIZE);
	dcache_clean_range(ui_back, FB_UI_SIZE);
}

uint32_t fb_therm_front_addr(void) { return therm_front; }
uint32_t fb_therm_back_addr(void)  { return therm_back; }
uint32_t fb_ui_front_addr(void)    { return ui_front; }
uint32_t fb_ui_back_addr(void)     { return ui_back; }

void fb_clear(uint32_t color)
{
	fill_u32(ui_back, LCD_W * LCD_H, color);
}

void fb_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color)
{
	uint32_t *fb = (uint32_t *)(uintptr_t)ui_back;
	uint32_t row, col;

	if (x >= LCD_W || y >= LCD_H)
		return;
	if (x + w > LCD_W)
		w = LCD_W - x;
	if (y + h > LCD_H)
		h = LCD_H - y;

	for (row = 0u; row < h; row++) {
		uint32_t *dst = fb + (y + row) * LCD_W + x;
		for (col = 0u; col < w; col++)
			dst[col] = color;
	}
}

void fb_draw_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color)
{
	if (w == 0u || h == 0u)
		return;
	fb_fill_rect(x, y, w, 1u, color);
	fb_fill_rect(x, y + h - 1u, w, 1u, color);
	fb_fill_rect(x, y, 1u, h, color);
	fb_fill_rect(x + w - 1u, y, 1u, h, color);
}

void fb_draw_crosshair(uint32_t cx, uint32_t cy, uint32_t r, uint32_t color)
{
	uint32_t x0 = (cx > r) ? (cx - r) : 0u;
	uint32_t y0 = (cy > r) ? (cy - r) : 0u;
	uint32_t x1 = (cx + r < LCD_W) ? (cx + r) : (LCD_W - 1u);
	uint32_t y1 = (cy + r < LCD_H) ? (cy + r) : (LCD_H - 1u);

	/* Dark outline + bright reticle for visibility on any palette */
	if (x0 > 0u && y0 > 0u) {
		fb_fill_rect(x0 - 1u, cy - 1u, (x1 - x0) + 3u, 3u, COL_BLACK);
		fb_fill_rect(cx - 1u, y0 - 1u, 3u, (y1 - y0) + 3u, COL_BLACK);
	}
	fb_fill_rect(x0, cy, (x1 - x0) + 1u, 1u, color);
	fb_fill_rect(cx, y0, 1u, (y1 - y0) + 1u, color);
}

void fb_draw_char(uint32_t x, uint32_t y, char ch, uint32_t fg, uint32_t bg, uint32_t scale)
{
	const uint8_t *glyph = font8x8_glyph(ch);
	uint32_t *fb = (uint32_t *)(uintptr_t)ui_back;
	uint32_t gy, gx, sy, sx;

	if (scale == 0u)
		scale = 1u;
	if (x + 8u * scale > LCD_W || y + 8u * scale > LCD_H)
		return;

	for (gy = 0u; gy < 8u; gy++) {
		uint8_t bits = glyph[gy];
		for (sy = 0u; sy < scale; sy++) {
			uint32_t *dst = fb + (y + gy * scale + sy) * LCD_W + x;
			for (gx = 0u; gx < 8u; gx++) {
				uint32_t c = (bits & (1u << gx)) ? fg : bg;
				for (sx = 0u; sx < scale; sx++)
					*dst++ = c;
			}
		}
	}
}

void fb_draw_str(uint32_t x, uint32_t y, const char *s, uint32_t fg, uint32_t bg, uint32_t scale)
{
	uint32_t step = 8u * (scale ? scale : 1u);
	while (*s) {
		if (x + step > LCD_W)
			break;
		fb_draw_char(x, y, *s++, fg, bg, scale);
		x += step;
	}
}

void fb_therm_swap(void)
{
	uint32_t t = therm_front;
	therm_front = therm_back;
	therm_back = t;
}

void fb_present(int flip_therm)
{
	uint32_t next_ui = ui_back;
	uint32_t next_therm = flip_therm ? therm_back : 0u;

	dcache_clean_range(next_ui, FB_UI_SIZE);
	lcd_flip_vsync(next_ui, next_therm);

	ui_back = ui_front;
	ui_front = next_ui;
	if (flip_therm) {
		therm_back = therm_front;
		therm_front = next_therm;
	}
}
