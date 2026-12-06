#ifndef ET15C_LCD_H
#define ET15C_LCD_H

#include <stdint.h>

void lcd_init(uint32_t initial_therm_fb, uint32_t initial_ui_fb);
void lcd_set_backlight(uint32_t on);
void lcd_flip_vsync(uint32_t ui_fb_addr, uint32_t therm_fb_addr);
uint32_t lcd_vsync_count(void);

void lcd_set_vblank_hook(void (*fn)(void));  /* called from the TCON VBlank ISR after a pending UI flip */
void lcd_show_therm(uint32_t therm_fb);      /* ISR-safe: layer 0 framebuffer, latched at the next VBlank */

void lcd_set_idle_hook(void (*fn)(void));    /* called while lcd_init waits (panel power-up delays) */
void lcd_set_brightness(uint32_t pct);       /* 0..100 */

#endif
