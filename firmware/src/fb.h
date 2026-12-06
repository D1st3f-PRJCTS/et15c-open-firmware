#ifndef ET15C_FB_H
#define ET15C_FB_H

#include <stdint.h>

#define ARGB(a, r, g, b) \
	(((uint32_t)(a) << 24) | ((uint32_t)(r) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(b))

#define COL_TRANSP  ARGB(0x00, 0, 0, 0)
#define COL_BLACK   ARGB(0xFF, 0, 0, 0)
#define COL_WHITE   ARGB(0xFF, 255, 255, 255)
#define COL_RED     ARGB(0xFF, 255, 60, 60)
#define COL_GREEN   ARGB(0xFF, 60, 220, 100)
#define COL_BLUE    ARGB(0xFF, 70, 150, 255)
#define COL_YELLOW  ARGB(0xFF, 255, 220, 40)
#define COL_CYAN    ARGB(0xFF, 40, 220, 255)
#define COL_ACCENT  ARGB(0xFF, 255, 160, 40)
#define COL_PANEL   ARGB(0xFF, 22, 26, 36)
#define COL_BAR_BG  ARGB(0xB8, 12, 16, 24)
#define COL_BORDER  ARGB(0xFF, 68, 84, 110)
#define COL_MUTED   ARGB(0xFF, 150, 165, 185)

void fb_init(void);
uint32_t fb_therm_front_addr(void);
uint32_t fb_therm_back_addr(void);
uint32_t fb_ui_front_addr(void);
uint32_t fb_ui_back_addr(void);
void fb_clear(uint32_t color);
void fb_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color);
void fb_draw_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color);
void fb_draw_crosshair(uint32_t cx, uint32_t cy, uint32_t r, uint32_t color);
void fb_draw_char(uint32_t x, uint32_t y, char ch, uint32_t fg, uint32_t bg, uint32_t scale);
void fb_draw_str(uint32_t x, uint32_t y, const char *s, uint32_t fg, uint32_t bg, uint32_t scale);
void fb_present(int flip_therm);
void fb_therm_swap(void);          /* front <-> back; called by the VBlank ISR after a DEFE run */

#endif
