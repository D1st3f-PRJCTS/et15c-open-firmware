/* ARGB renderer with dirty-rectangle compositing, see gfx.h */
#include "gfx.h"
#include "soc.h"
#include "mmu.h"

#define MAXC GFX_MAXC
#define MAXD 10
#define MAXR 20

struct comp {
	uint16_t id;
	struct rect r;
	uint32_t sig;
	gfx_draw_fn fn;
	const void *arg;
};

static uint32_t *ui_buf;                     /* the displayed layer-1 buffer */
static uint32_t *const scr = (uint32_t *)(uintptr_t)UI_SCRATCH_ADDR;
static struct rect D;                        /* region currently rendered; scratch rows have stride D.w */
static struct rect clip;                     /* D intersected with the component's rect */
static uint32_t opa = 255u;
static uint32_t recip[256];
static uint8_t ctab[MAXR + 1][MAXR * MAXR];  /* corner coverage per radius */

static struct comp cur[MAXC], prev[MAXC];
static int ncur, nprev, all_dirty = 1;
static struct rect dirty[MAXD];
static int ndirty;

/* ---------------------------------------------------------------- basics */
static uint32_t isqrt(uint32_t v)
{
	uint32_t r = 0u, b = 1u << 30;

	while (b > v)
		b >>= 2;
	while (b) {
		if (v >= r + b) {
			v -= r + b;
			r = (r >> 1) + b;
		} else {
			r >>= 1;
		}
		b >>= 2;
	}
	return r;
}

void gfx_init(uint32_t ui_buf_addr)
{
	uint32_t i, r, cx, cy;

	ui_buf = (uint32_t *)(uintptr_t)ui_buf_addr;
	recip[0] = 0u;
	for (i = 1u; i < 256u; i++)
		recip[i] = 65536u / i;
	for (r = 1u; r <= MAXR; r++) {
		for (cy = 0u; cy < r; cy++) {
			for (cx = 0u; cx < r; cx++) {
				int32_t u = 2 * (int32_t)(r - cx) - 1, v = 2 * (int32_t)(r - cy) - 1;
				int32_t d32 = (int32_t)isqrt((uint32_t)(u * u + v * v) * 256u);   /* distance from the centre, 1/32 px */
				int32_t c = (int32_t)(r * 32u) - d32 + 16;

				c = c < 0 ? 0 : c > 32 ? 32 : c;
				ctab[r][cy * r + cx] = (uint8_t)((c * 255 + 16) / 32);
			}
		}
	}
	all_dirty = 1;
}

static inline uint32_t mul255(uint32_t x, uint32_t y)
{
	uint32_t v = x * y + 128u;

	return (v + (v >> 8)) >> 8;
}

static inline uint32_t eff_a(uint32_t argb)
{
	uint32_t a = argb >> 24;

	return opa == 255u ? a : mul255(a, opa);
}

static inline uint32_t *P(int x, int y)
{
	return scr + (uint32_t)(y - D.y) * (uint32_t)D.w + (uint32_t)(x - D.x);
}

/* source-over of (rgb, a) onto a straight-alpha destination pixel */
static inline void bpx(uint32_t *dp, uint32_t rgb, uint32_t a)
{
	uint32_t d, da, oa, ws;
	int32_t dr, dg, db;

	if (!a)
		return;
	if (a >= 255u) {
		*dp = 0xFF000000u | rgb;
		return;
	}
	d = *dp;
	da = d >> 24;
	if (!da) {
		*dp = (a << 24) | rgb;
		return;
	}
	oa = a + mul255(da, 255u - a);
	ws = a * recip[oa];
	dr = (int32_t)((d >> 16) & 255u);
	dg = (int32_t)((d >> 8) & 255u);
	db = (int32_t)(d & 255u);
	dr += ((int32_t)((rgb >> 16) & 255u) - dr) * (int32_t)ws >> 16;
	dg += ((int32_t)((rgb >> 8) & 255u) - dg) * (int32_t)ws >> 16;
	db += ((int32_t)(rgb & 255u) - db) * (int32_t)ws >> 16;
	*dp = (oa << 24) | ((uint32_t)dr << 16) | ((uint32_t)dg << 8) | (uint32_t)db;
}

void gfx_opacity(uint32_t a255)
{
	opa = a255 > 255u ? 255u : a255;
}

static int isect(struct rect *o, int x, int y, int w, int h)
{
	int x0 = x > clip.x ? x : clip.x, y0 = y > clip.y ? y : clip.y;
	int x1 = (x + w) < (clip.x + clip.w) ? (x + w) : (clip.x + clip.w);
	int y1 = (y + h) < (clip.y + clip.h) ? (y + h) : (clip.y + clip.h);

	if (x1 <= x0 || y1 <= y0)
		return 0;
	o->x = (int16_t)x0; o->y = (int16_t)y0; o->w = (int16_t)(x1 - x0); o->h = (int16_t)(y1 - y0);
	return 1;
}

static void span(int y, int x0, int x1, uint32_t rgb, uint32_t a)       /* [x0,x1) clipped to clip */
{
	uint32_t *p;
	int x;

	if (y < clip.y || y >= clip.y + clip.h || !a)
		return;
	if (x0 < clip.x)
		x0 = clip.x;
	if (x1 > clip.x + clip.w)
		x1 = clip.x + clip.w;
	if (x1 <= x0)
		return;
	p = P(x0, y);
	if (a >= 255u) {
		for (x = x0; x < x1; x++)
			*p++ = 0xFF000000u | rgb;
	} else {
		for (x = x0; x < x1; x++, p++)
			bpx(p, rgb, a);
	}
}

void gfx_fill(int x, int y, int w, int h, uint32_t argb)
{
	struct rect r;
	int yy;
	uint32_t a = eff_a(argb);

	if (!isect(&r, x, y, w, h))
		return;
	for (yy = r.y; yy < r.y + r.h; yy++)
		span(yy, r.x, r.x + r.w, argb & 0xFFFFFFu, a);
}

/* ---------------------------------------------------------------- rounded shapes */
static inline uint32_t cov_rr(int px, int py, int bx, int by, int bw, int bh, int r)
{
	int dx = px - bx, dy = py - by, cx, cy;

	if (dx < 0 || dy < 0 || dx >= bw || dy >= bh)
		return 0u;
	cx = dx < bw - 1 - dx ? dx : bw - 1 - dx;
	cy = dy < bh - 1 - dy ? dy : bh - 1 - dy;
	if (cx >= r || cy >= r)
		return 255u;
	return ctab[r][cy * r + cx];
}

void gfx_rrect(int x, int y, int w, int h, int r, uint32_t fill, uint32_t stroke, int sw)
{
	struct rect cr;
	int yy, xx, ri, m = w < h ? w : h;
	uint32_t fa = eff_a(fill), sa = stroke ? eff_a(stroke) : 0u;
	uint32_t frgb = fill & 0xFFFFFFu, srgb = stroke & 0xFFFFFFu;

	if (r > m / 2)
		r = m / 2;
	if (r > MAXR)
		r = MAXR;
	if (r < 0)
		r = 0;
	if (!sa)
		sw = 0;
	ri = r - sw > 0 ? r - sw : 0;
	if (!isect(&cr, x, y, w, h))
		return;
	for (yy = cr.y; yy < cr.y + cr.h; yy++) {
		int dy = yy - y;
		int in_row = (dy >= sw && dy < h - sw);
		int corner = (dy < r || dy >= h - r) && r > 0;

		if (!corner) {
			if (sw) {
				if (in_row) {
					span(yy, x, x + sw, srgb, sa);
					span(yy, x + w - sw, x + w, srgb, sa);
					span(yy, x + sw, x + w - sw, frgb, fa);
				} else {
					span(yy, x, x + w, srgb, sa);
				}
			} else {
				span(yy, x, x + w, frgb, fa);
			}
			continue;
		}
		for (xx = cr.x; xx < cr.x + cr.w; xx++) {
			uint32_t co = cov_rr(xx, yy, x, y, w, h, r);
			uint32_t ci = in_row ? cov_rr(xx, yy, x + sw, y + sw, w - 2 * sw, h - 2 * sw, ri) : 0u;
			uint32_t *p = P(xx, yy);

			if (!sw)
				ci = co;
			if (sw && co > ci)
				bpx(p, srgb, mul255(sa, co - ci));
			if (ci)
				bpx(p, frgb, mul255(fa, ci));
		}
	}
}

void gfx_disc(int cx, int cy, int r, uint32_t argb)
{
	gfx_rrect(cx - r, cy - r, 2 * r, 2 * r, r, argb, 0u, 0);
}

void gfx_grad(int x, int y, int w, int h, int r, int vertical, const uint32_t *lut, uint32_t stroke)
{
	struct rect cr;
	int yy, xx, m = w < h ? w : h;

	if (r > m / 2)
		r = m / 2;
	if (r > MAXR)
		r = MAXR;
	if (!isect(&cr, x, y, w, h))
		return;
	for (yy = cr.y; yy < cr.y + cr.h; yy++) {
		for (xx = cr.x; xx < cr.x + cr.w; xx++) {
			uint32_t t = vertical ? (uint32_t)((h - 1 - (yy - y)) * 255 / (h > 1 ? h - 1 : 1))
			                      : (uint32_t)((xx - x) * 255 / (w > 1 ? w - 1 : 1));
			uint32_t c = lut[t > 255u ? 255u : t];
			uint32_t cv = r ? cov_rr(xx, yy, x, y, w, h, r) : 255u;

			bpx(P(xx, yy), c & 0xFFFFFFu, mul255(eff_a(c), cv));
		}
	}
	if (stroke)
		gfx_rrect(x, y, w, h, r, 0u, stroke, 1);
}

void gfx_idx(int x, int y, int w, int h, int r, const uint8_t *src, int sw, int sh, const uint32_t *lut, int smooth)
{
	struct rect cr;
	int yy, xx, m = w < h ? w : h;
	uint32_t sx_step, sy_step;

	if (r > m / 2)
		r = m / 2;
	if (r > MAXR)
		r = MAXR;
	if (!isect(&cr, x, y, w, h))
		return;
	sx_step = ((uint32_t)sw << 16) / (uint32_t)w;
	sy_step = ((uint32_t)sh << 16) / (uint32_t)h;
	for (yy = cr.y; yy < cr.y + cr.h; yy++) {
		int32_t sy = (int32_t)((uint32_t)(yy - y) * sy_step + sy_step / 2u) - 32768;
		int y0, y1;
		uint32_t fy;

		if (sy < 0)
			sy = 0;
		y0 = sy >> 16;
		if (y0 > sh - 1)
			y0 = sh - 1;
		y1 = y0 + 1 < sh ? y0 + 1 : y0;
		fy = (uint32_t)(sy >> 8) & 255u;
		for (xx = cr.x; xx < cr.x + cr.w; xx++) {
			int32_t sx = (int32_t)((uint32_t)(xx - x) * sx_step + sx_step / 2u) - 32768;
			int x0, x1;
			uint32_t v, fx, cv = r ? cov_rr(xx, yy, x, y, w, h, r) : 255u;

			if (sx < 0)
				sx = 0;
			x0 = sx >> 16;
			if (x0 > sw - 1)
				x0 = sw - 1;
			if (!smooth) {
				v = src[y0 * sw + x0];
			} else {
				uint32_t a, b, c, d;

				x1 = x0 + 1 < sw ? x0 + 1 : x0;
				fx = (uint32_t)(sx >> 8) & 255u;
				a = src[y0 * sw + x0]; b = src[y0 * sw + x1];
				c = src[y1 * sw + x0]; d = src[y1 * sw + x1];
				v = (((a * (256u - fx) + b * fx) * (256u - fy) + (c * (256u - fx) + d * fx) * fy) + 32768u) >> 16;
			}
			bpx(P(xx, yy), lut[v] & 0xFFFFFFu, mul255(eff_a(lut[v]), cv));
		}
	}
}

/* RGB565 picture (video thumbnails / first frames), nearest-neighbour scaled into w x h, optional rounded corners */
void gfx_rgb565(int x, int y, int w, int h, int r, const uint16_t *src, int sw, int sh)
{
	struct rect cr;
	int yy, xx, m = w < h ? w : h;
	uint32_t sx_step, sy_step;

	if (r > m / 2)
		r = m / 2;
	if (r > MAXR)
		r = MAXR;
	if (!isect(&cr, x, y, w, h))
		return;
	sx_step = ((uint32_t)sw << 16) / (uint32_t)w;
	sy_step = ((uint32_t)sh << 16) / (uint32_t)h;
	for (yy = cr.y; yy < cr.y + cr.h; yy++) {
		const uint16_t *row = src + (int)(((uint32_t)(yy - y) * sy_step) >> 16) * sw;

		for (xx = cr.x; xx < cr.x + cr.w; xx++) {
			uint32_t v = row[((uint32_t)(xx - x) * sx_step) >> 16], cv = r ? cov_rr(xx, yy, x, y, w, h, r) : 255u;
			uint32_t rgb = (((v >> 11) * 255u / 31u) << 16) | ((((v >> 5) & 63u) * 255u / 63u) << 8) | ((v & 31u) * 255u / 31u);

			bpx(P(xx, yy), rgb, cv);
		}
	}
}

/* ---------------------------------------------------------------- triangles (coordinates in 1/4 px) */
static void tri4(int x0, int y0, int x1, int y1, int x2, int y2, uint32_t argb)
{
	struct rect cr;
	int minx = x0, maxx = x0, miny = y0, maxy = y0, px, py, area;
	uint32_t a = eff_a(argb);

	if (x1 < minx)
		minx = x1;
	if (x2 < minx)
		minx = x2;
	if (x1 > maxx)
		maxx = x1;
	if (x2 > maxx)
		maxx = x2;
	if (y1 < miny)
		miny = y1;
	if (y2 < miny)
		miny = y2;
	if (y1 > maxy)
		maxy = y1;
	if (y2 > maxy)
		maxy = y2;
	if (!isect(&cr, minx >> 2, miny >> 2, ((maxx + 3) >> 2) - (minx >> 2) + 1, ((maxy + 3) >> 2) - (miny >> 2) + 1))
		return;
	area = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0);
	if (!area)
		return;
	if (area < 0) {                                 /* make it counter-clockwise */
		int t = x1; x1 = x2; x2 = t;
		t = y1; y1 = y2; y2 = t;
	}
	for (py = cr.y; py < cr.y + cr.h; py++) {
		for (px = cr.x; px < cr.x + cr.w; px++) {
			int sy, sx, cnt = 0;

			for (sy = 0; sy < 4; sy++) {
				for (sx = 0; sx < 4; sx++) {
					int X = px * 4 + sx, Y = py * 4 + sy;       /* sample position, quarter pixels (top-left based) */
					int e0 = (x1 - x0) * (Y - y0) - (y1 - y0) * (X - x0);
					int e1 = (x2 - x1) * (Y - y1) - (y2 - y1) * (X - x1);
					int e2 = (x0 - x2) * (Y - y2) - (y0 - y2) * (X - x2);

					if (e0 >= 0 && e1 >= 0 && e2 >= 0)
						cnt++;
				}
			}
			if (cnt)
				bpx(P(px, py), argb & 0xFFFFFFu, mul255(a, (uint32_t)cnt * 255u / 16u));
		}
	}
}

void gfx_tri(int x0, int y0, int x1, int y1, int x2, int y2, uint32_t argb)
{
	tri4(x0 * 4, y0 * 4, x1 * 4, y1 * 4, x2 * 4, y2 * 4, argb);
}

/* thick segment as two triangles, coordinates in 1/4 px, half width t4 */
static void seg4(int x0, int y0, int x1, int y1, int t4, uint32_t argb)
{
	int dx = x1 - x0, dy = y1 - y0;
	int len = (int)isqrt((uint32_t)(dx * dx + dy * dy));
	int nx, ny;

	if (!len)
		return;
	nx = -dy * t4 / len;
	ny = dx * t4 / len;
	tri4(x0 + nx, y0 + ny, x0 - nx, y0 - ny, x1 + nx, y1 + ny, argb);
	tri4(x1 + nx, y1 + ny, x0 - nx, y0 - ny, x1 - nx, y1 - ny, argb);
}

void gfx_edge_glow(int x, int y, int w, int h, uint32_t rgb, int solid, int depth, uint32_t amax)
{
	struct rect cr;
	int px, py;

	if (!isect(&cr, x, y, w, h))
		return;
	for (py = cr.y; py < cr.y + cr.h; py++) {
		for (px = cr.x; px < cr.x + cr.w; px++) {
			int d = px - x, t;

			if (py - y < d) d = py - y;
			if (x + w - 1 - px < d) d = x + w - 1 - px;
			if (y + h - 1 - py < d) d = y + h - 1 - py;
			if (d >= solid + depth)
				continue;
			if (d < solid) {
				bpx(P(px, py), rgb, mul255(255u, opa));
			} else {
				t = depth - (d - solid);
				bpx(P(px, py), rgb, mul255((amax * (uint32_t)(t * t)) / (uint32_t)(depth * depth), opa));
			}
		}
	}
}

/* ---------------------------------------------------------------- spinner */
void gfx_spinner(int cx, int cy, int r, uint32_t phase, uint32_t track, uint32_t arc)
{
	int x, y, th = 3;
	struct rect cr;

	if (r > MAXR)
		r = MAXR;
	if (!isect(&cr, cx - r, cy - r, 2 * r, 2 * r))
		return;
	for (y = cr.y; y < cr.y + cr.h; y++) {
		for (x = cr.x; x < cr.x + cr.w; x++) {
			uint32_t co = cov_rr(x, y, cx - r, cy - r, 2 * r, 2 * r, r);
			uint32_t ci = cov_rr(x, y, cx - r + th, cy - r + th, 2 * (r - th), 2 * (r - th), r - th);
			uint32_t ring, col;
			int dx = 2 * (x - cx) + 1, dy = 2 * (y - cy) + 1, oct, ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;

			if (co <= ci)
				continue;
			ring = co - ci;
			/* octant 0 = right-down (clockwise from 3 o'clock) */
			if (dy >= 0)
				oct = dx >= 0 ? (ax > ay ? 0 : 1) : (ax > ay ? 3 : 2);
			else
				oct = dx < 0 ? (ax > ay ? 4 : 5) : (ax > ay ? 7 : 6);
			col = (((uint32_t)oct - phase) & 7u) < 2u ? arc : track;
			bpx(P(x, y), col & 0xFFFFFFu, mul255(eff_a(col), ring));
		}
	}
}

/* ---------------------------------------------------------------- text */
static uint32_t utf8_next(const char **ps)
{
	const uint8_t *s = (const uint8_t *)*ps;
	uint32_t c = *s++;

	if (c >= 0xE0u && (s[0] & 0xC0u) == 0x80u && (s[1] & 0xC0u) == 0x80u) {
		c = ((c & 0x0Fu) << 12) | ((uint32_t)(s[0] & 0x3Fu) << 6) | (s[1] & 0x3Fu);
		s += 2;
	} else if (c >= 0xC0u && (s[0] & 0xC0u) == 0x80u) {
		c = ((c & 0x1Fu) << 6) | (s[0] & 0x3Fu);
		s++;
	}
	*ps = (const char *)s;
	return c;
}

static const struct glyph *gfind(const struct font *f, uint32_t cp)
{
	uint32_t lo = 0u, hi = f->n;

	while (lo < hi) {
		uint32_t mid = (lo + hi) / 2u;

		if (f->g[mid].cp == cp)
			return &f->g[mid];
		if (f->g[mid].cp < cp)
			lo = mid + 1u;
		else
			hi = mid;
	}
	return 0;
}

static int icon(const struct font *f, uint32_t code, int x, int y, uint32_t argb)
{
	int px = f->px, adv = px * 3 / 4 + 1;
	int cx4 = x * 4 + adv * 2, cy4 = (y - px * 36 / 100) * 4;       /* centre of the icon, quarter pixels */
	int hw = px * 30 / 100 * 4 + 2, hh = px * 28 / 100 * 4 + 2;

	switch (code) {
	case 1u: tri4(cx4, cy4 - hh, cx4 - hw, cy4 + hh, cx4 + hw, cy4 + hh, argb); break;
	case 2u: tri4(cx4, cy4 + hh, cx4 - hw, cy4 - hh, cx4 + hw, cy4 - hh, argb); break;
	case 3u: tri4(cx4 - hh, cy4, cx4 + hh, cy4 - hw, cx4 + hh, cy4 + hw, argb); break;
	case 4u: tri4(cx4 + hh, cy4, cx4 - hh, cy4 - hw, cx4 - hh, cy4 + hw, argb); break;
	case 5u: {
		int t = px * 6 / 100 * 4 + 3;
		seg4(cx4 - hh / 2, cy4 - hh - 2, cx4 + hh / 2, cy4, t, argb);
		seg4(cx4 + hh / 2, cy4, cx4 - hh / 2, cy4 + hh + 2, t, argb);
		break;
	}
	default: {
		int t = px * 6 / 100 * 4 + 3;
		seg4(cx4 - hw, cy4, cx4 - hw / 3, cy4 + hh, t, argb);
		seg4(cx4 - hw / 3, cy4 + hh, cx4 + hw + 4, cy4 - hh, t, argb);
		break;
	}
	}
	return adv;
}

int gfx_text(uint32_t font, int x, int y, uint32_t argb, const char *s)
{
	const struct font *f = &ui_fonts[font];
	int pen = x;
	uint32_t ca = eff_a(argb), rgb = argb & 0xFFFFFFu;
	int vis = !(y - f->ascent >= clip.y + clip.h || y + f->descent <= clip.y);

	while (*s) {
		uint32_t cp = utf8_next(&s);
		const struct glyph *g;

		if (cp < 0x20u) {
			if (vis)
				pen += icon(f, cp, pen, y, argb);
			else
				pen += (int)f->px * 3 / 4 + 1;
			continue;
		}
		g = gfind(f, cp);
		if (!g)
			g = gfind(f, '?');
		if (!g)
			continue;
		if (vis && g->w && pen + g->x < clip.x + clip.w && pen + g->x + g->w > clip.x) {
			int gx0 = pen + g->x, gy0 = y + g->y, gy, gx;
			const uint8_t *pix = font_pix + g->off;

			for (gy = 0; gy < g->h; gy++) {
				int py = gy0 + gy;

				if (py < clip.y || py >= clip.y + clip.h)
					continue;
				for (gx = 0; gx < g->w; gx++) {
					int px = gx0 + gx;
					uint32_t n = (uint32_t)(gy * g->w + gx), v, a;

					if (px < clip.x || px >= clip.x + clip.w)
						continue;
					v = pix[n >> 1];
					v = (n & 1u) ? (v & 15u) : (v >> 4);
					if (!v)
						continue;
					a = (v * 17u * (ca + 1u)) >> 8;
					bpx(P(px, py), rgb, a);
				}
			}
		}
		pen += g->adv;
	}
	return pen - x;
}

int gfx_text_w(uint32_t font, const char *s)
{
	const struct font *f = &ui_fonts[font];
	int w = 0;

	while (*s) {
		uint32_t cp = utf8_next(&s);
		const struct glyph *g;

		if (cp < 0x20u) {
			w += (int)f->px * 3 / 4 + 1;
			continue;
		}
		g = gfind(f, cp);
		if (!g)
			g = gfind(f, '?');
		if (g)
			w += g->adv;
	}
	return w;
}

void gfx_text_r(uint32_t font, int xr, int y, uint32_t argb, const char *s)
{
	(void)gfx_text(font, xr - gfx_text_w(font, s), y, argb, s);
}

void gfx_text_c(uint32_t font, int xc, int y, uint32_t argb, const char *s)
{
	(void)gfx_text(font, xc - gfx_text_w(font, s) / 2, y, argb, s);
}

/* ---------------------------------------------------------------- compositor */
void gfx_invalidate(void)
{
	all_dirty = 1;
}

void gfx_begin(void)
{
	ncur = 0;
}

void gfx_comp(uint16_t id, int x, int y, int w, int h, uint32_t sig, gfx_draw_fn fn, const void *arg)
{
	struct comp *c;

	if (ncur >= MAXC)
		return;
	c = &cur[ncur++];
	c->id = id;
	c->r.x = (int16_t)x; c->r.y = (int16_t)y; c->r.w = (int16_t)w; c->r.h = (int16_t)h;
	c->sig = sig;
	c->fn = fn;
	c->arg = arg;
}

static int overlap(const struct rect *a, const struct rect *b)       /* touching counts: merging adjacent boxes is cheap */
{
	return a->x <= b->x + b->w && b->x <= a->x + a->w && a->y <= b->y + b->h && b->y <= a->y + a->h;
}

static void uni(struct rect *a, const struct rect *b)
{
	int x0 = a->x < b->x ? a->x : b->x, y0 = a->y < b->y ? a->y : b->y;
	int x1 = (a->x + a->w) > (b->x + b->w) ? (a->x + a->w) : (b->x + b->w);
	int y1 = (a->y + a->h) > (b->y + b->h) ? (a->y + a->h) : (b->y + b->h);

	a->x = (int16_t)x0; a->y = (int16_t)y0; a->w = (int16_t)(x1 - x0); a->h = (int16_t)(y1 - y0);
}

static void add_dirty(const struct rect *r)
{
	struct rect n = *r;
	int i;

	if (n.w <= 0 || n.h <= 0)
		return;
	if (n.x < 0) { n.w = (int16_t)(n.w + n.x); n.x = 0; }
	if (n.y < 0) { n.h = (int16_t)(n.h + n.y); n.y = 0; }
	if (n.x + n.w > (int)LCD_W) n.w = (int16_t)(LCD_W - (uint32_t)n.x);
	if (n.y + n.h > (int)LCD_H) n.h = (int16_t)(LCD_H - (uint32_t)n.y);
	if (n.w <= 0 || n.h <= 0)
		return;
	for (i = 0; i < ndirty; i++) {
		if (overlap(&dirty[i], &n)) {
			uni(&dirty[i], &n);
			n = dirty[i];
			dirty[i] = dirty[--ndirty];                 /* re-add the grown box: it may now touch others */
			i = -1;
		}
	}
	if (ndirty == MAXD) {                                   /* out of slots: collapse into one box */
		for (i = 1; i < ndirty; i++)
			uni(&dirty[0], &dirty[i]);
		ndirty = 1;
		uni(&dirty[0], &n);
		return;
	}
	dirty[ndirty++] = n;
}

static void render(const struct rect *d)
{
	int i, y;

	D = *d;
	for (y = 0; y < D.w * D.h; y++)
		scr[y] = 0u;
	for (i = 0; i < ncur; i++) {
		const struct comp *c = &cur[i];
		int x0 = c->r.x > D.x ? c->r.x : D.x, y0 = c->r.y > D.y ? c->r.y : D.y;
		int x1 = (c->r.x + c->r.w) < (D.x + D.w) ? (c->r.x + c->r.w) : (D.x + D.w);
		int y1 = (c->r.y + c->r.h) < (D.y + D.h) ? (c->r.y + c->r.h) : (D.y + D.h);

		if (x1 <= x0 || y1 <= y0)
			continue;
		clip.x = (int16_t)x0; clip.y = (int16_t)y0; clip.w = (int16_t)(x1 - x0); clip.h = (int16_t)(y1 - y0);
		opa = 255u;
		c->fn(c->arg);
	}
	opa = 255u;
	for (y = 0; y < D.h; y++) {
		uint32_t *dst = ui_buf + (uint32_t)(D.y + y) * LCD_W + (uint32_t)D.x;
		const uint32_t *src = scr + (uint32_t)y * (uint32_t)D.w;
		int x;

		for (x = 0; x < D.w; x++)
			dst[x] = src[x];
		dcache_clean_range((uint32_t)(uintptr_t)dst, (uint32_t)D.w * 4u);
	}
}

void gfx_flush(void)
{
	int i, j;

	ndirty = 0;
	if (all_dirty) {
		struct rect full = { 0, 0, (int16_t)LCD_W, (int16_t)LCD_H };

		add_dirty(&full);
		all_dirty = 0;
	} else {
		for (i = 0; i < ncur; i++) {
			const struct comp *c = &cur[i];
			const struct comp *p = 0;

			for (j = 0; j < nprev; j++)
				if (prev[j].id == c->id) {
					p = &prev[j];
					break;
				}
			if (!p) {
				add_dirty(&c->r);
			} else if (p->sig != c->sig || p->r.x != c->r.x || p->r.y != c->r.y || p->r.w != c->r.w || p->r.h != c->r.h) {
				add_dirty(&c->r);
				if (p->r.x != c->r.x || p->r.y != c->r.y || p->r.w != c->r.w || p->r.h != c->r.h)
					add_dirty(&p->r);
			}
		}
		for (j = 0; j < nprev; j++) {
			int found = 0;

			for (i = 0; i < ncur; i++)
				if (cur[i].id == prev[j].id) {
					found = 1;
					break;
				}
			if (!found)
				add_dirty(&prev[j].r);
		}
	}
	for (i = 0; i < ndirty; i++)
		render(&dirty[i]);
	for (i = 0; i < ncur; i++)
		prev[i] = cur[i];
	nprev = ncur;
}

int gfx_rects(struct rect *out, int max)
{
	int i;

	if (nprev > max)
		return -1;
	for (i = 0; i < nprev; i++)
		out[i] = prev[i].r;
	return nprev;
}
