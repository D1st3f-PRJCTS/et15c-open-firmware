#ifndef ET15C_FONT_H
#define ET15C_FONT_H

#include <stdint.h>

/* 8x8 monochrome bitmap font covering ASCII 0x20..0x7E (MSB = leftmost pixel). */
const uint8_t *font8x8_glyph(char ch);

#endif
