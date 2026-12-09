#ifndef ET15C_GFX_H
#define ET15C_GFX_H

/* Renderer for the ARGB UI layer (DEBE layer 1, straight alpha over the thermal layer).
 *
 * Retained-mode light: every frame the screen code declares its components in z order (id, rect, signature, draw
 * callback). gfx_flush() compares them with the previous frame, collects the changed rectangles (old and new
 * position), renders each rectangle into a CPU-only scratch buffer (all components that touch it, clipped) and copies
 * it into the displayed buffer in one go. Unchanged components cost nothing; nothing is ever cleared on screen first.
 * Primitives are anti-aliased: rounded rects with fill + inside stroke, triangles, gradients, A4 glyphs. */

#include <stdint.h>
#include "ui_font.h"

struct rect {
	int16_t x, y, w, h;
};

typedef void (*gfx_draw_fn)(const void *arg);

void gfx_init(uint32_t ui_buf_addr);
void gfx_invalidate(void);                    /* everything is redrawn by the next flush */
void gfx_begin(void);
void gfx_comp(uint16_t id, int x, int y, int w, int h, uint32_t sig, gfx_draw_fn fn, const void *arg);
void gfx_flush(void);
#define GFX_MAXC 56
/* the rectangles of the components on the screen (as of the last flush): every UI pixel outside them is transparent;
 * -1 = more than max */
int gfx_rects(struct rect *out, int max);

static inline uint32_t gfx_h(uint32_t h, uint32_t v)       /* signature helper */
{
	return (h ^ v) * 16777619u;
}

/* ---- primitives (only inside draw callbacks) ---- */
void gfx_opacity(uint32_t a255);              /* multiplies the alpha of everything drawn next; 255 = off */
void gfx_fill(int x, int y, int w, int h, uint32_t argb);
void gfx_rrect(int x, int y, int w, int h, int r, uint32_t fill, uint32_t stroke, int stroke_w);
void gfx_tri(int x0, int y0, int x1, int y1, int x2, int y2, uint32_t argb);
/* gradient fill of a rounded rect: lut = 256 opaque ARGB entries, 0 = start; vertical: entry 0 at the bottom */
void gfx_grad(int x, int y, int w, int h, int r, int vertical, const uint32_t *lut, uint32_t stroke);
/* 8-bit index image scaled to w x h (bilinear on the index when smooth), through lut, rounded corners r */
void gfx_idx(int x, int y, int w, int h, int r, const uint8_t *src, int sw, int sh, const uint32_t *lut, int smooth);
void gfx_rgb565(int x, int y, int w, int h, int r, const uint16_t *src, int sw, int sh);
/* ring with a 90 degree highlighted arc (spinner); phase 0..7 */
void gfx_spinner(int cx, int cy, int r, uint32_t phase, uint32_t track, uint32_t arc);
void gfx_disc(int cx, int cy, int r, uint32_t argb);
/* inner edge glow of a box: `solid` px of rgb at the border, then a quadratic fade over `depth` px down from amax (0..255) */
void gfx_edge_glow(int x, int y, int w, int h, uint32_t rgb, int solid, int depth, uint32_t amax);

/* text: x = pen start, y = baseline. Control characters 1..6 draw the icons up, down, left, right, chevron, check. */
int gfx_text(uint32_t font, int x, int y, uint32_t argb, const char *s);        /* returns the advance in px */
int gfx_text_w(uint32_t font, const char *s);
void gfx_text_r(uint32_t font, int xr, int y, uint32_t argb, const char *s);
void gfx_text_c(uint32_t font, int xc, int y, uint32_t argb, const char *s);
#define GI_UP "\x01"
#define GI_DOWN "\x02"
#define GI_LEFT "\x03"
#define GI_RIGHT "\x04"
#define GI_CHEV "\x05"
#define GI_CHECK "\x06"

#endif
