/* The screens of the OS: live, palette sheet, settings / about lists, value editors, gallery grid + photo viewer,
 * diagnostics and the hidden button test. Layout numbers are copied from the design boards (assets/os.css of the
 * canvas artifact et15c-ui). Every screen builds its component list each frame (gfx_comp); gfx.c redraws only what
 * changed. All text comes from strings.def. */
#include "soc.h"
#include "timer.h"
#include "cam.h"
#include "at32.h"
#include "settings.h"
#include "store.h"
#include "sd.h"
#include "rec.h"
#include "vplay.h"
#include "fb.h"
#include "ui.h"
#include "gfx.h"
#include "app.h"
#include "snd.h"
#include "uart.h"
#include "palette_lut.h"
#include "ui_scr.h"

/* ---- design tokens (os.css) ---- */
#define C_TEXT   0xFFF4F5F7u
#define C_TEXT2  0xB8ECEFF5u              /* 72 % */
#define C_TEXT3  0x85ECEFF5u              /* 52 % */
#define C_HOT    0xFFFF5A4Au
#define C_COLD   0xFF58C4FFu
#define C_ACC    0xFFFFB224u
#define C_OK     0xFF3DDC84u
#define C_GLASS  0xA30E1014u              /* rgba(14,16,20,.64) */
#define C_GLASS2 0xD10E1014u              /* .82 */
#define C_HAIR   0x1AFFFFFFu              /* rgba(255,255,255,.10) */
#define C_BG     0xFF0B0D10u
#define C_GROUP  0xFF15181Du
#define C_FOCUS  0x29FFB224u              /* rgba(255,178,36,.16) */
#define C_TRACK  0xFF2A2F37u
#define C_BORDER_A 0xFF44566Eu
#define SOFT_Y   430
#define IMG_H    427

/* keys: one table cell -> AT32 button mask (see ui_scr.h) */
const uint8_t ui_keymap[4] = { 0x04u, 0x01u, 0x02u, 0x08u };    /* owner-verified, left to right: MENU = OK, MARK = UP, HOLD (torch) = DOWN, SAVE = BACK */

enum { SC_LIVE, SC_PAL, SC_SET, SC_ABOUT, SC_EDIT, SC_GAL, SC_VIEW, SC_DEBUG, SC_BTEST, SC_TIME, SC_USB };

static struct {
	uint32_t scr, now, last_ms;
	uint32_t latch_ms;
	uint32_t toast_until, toast_kind, toast_title, toast_sub_id;
	char toast_text[96];                        /* worst case: the longest UTF-8 title (37 B) or "Збережено ir4294967295.bmp" (35 B), bounded copies only */
	char toast_sub[64];                         /* a "saved" toast with its own second line (videos); empty = the photo text */
	uint32_t pal_entry;                         /* palette at the time the sheet opened (Back restores it) */
	int32_t rec[4];
	uint32_t rec_n;
	uint32_t confirm;                           /* 0 none, 1 delete this photo, 2 delete all */
	uint32_t frozen_btn;
	uint32_t closing;
	uint32_t rep_lvl;                           /* auto-repeat speed of the step being delivered: 0, 1 (faster), 2 (big steps) */
	uint32_t side;                              /* the key being handled is a side button (the video viewer steps frames with them) */
	uint32_t vkey_ms;                           /* video viewer: last key (the controls show for 3 s while playing) */
} U;

/* ---------------------------------------------------------------- palettes (approximation of the module's 15 LUTs)
 * Stops are the gradients of the design board "palette"; they are NOT sampled from the module yet (TODO: replace by
 * LUTs captured from real frames). First stop = cold end, last = hot end. */
static const uint32_t pal_stops[15][5] = {
	{ 0x000000, 0xFFFFFF },
	{ 0xFFFFFF, 0x000000 },
	{ 0x1B1B6B, 0xA12BD1, 0xFF8A00, 0xFFF2A8 },
	{ 0x2100A8, 0x00C3FF, 0x28E06A, 0xFFE600, 0xFF2A00 },
	{ 0x0B2D5E, 0x3BA7A0, 0xF5D76E, 0xFF5A3C },
	{ 0x120634, 0xA01A7A, 0xE2431E, 0xFFD24A, 0xFFFBD6 },
	{ 0x000000, 0x7A1010, 0xFF6A00, 0xFFFFFF },
	{ 0x1A0F08, 0x6B3A17, 0xC98B4C, 0xF4DDB2 },
	{ 0x001B6B, 0x00A3A3, 0xE6E600, 0xE60000 },
	{ 0x0000C8, 0x00E0FF, 0x00FF40, 0xFF0000 },
	{ 0x00E5FF, 0x0039A8, 0x000000, 0xA80000, 0xFFD000 },
	{ 0x08306B, 0x4292C6, 0xC6DBEF, 0xFFFFFF },
	{ 0x001A00, 0x00B33C, 0xC8FFC8 },
	{ 0x1A0000, 0xC80000, 0xFFC8C8 },
	{ 0x000814, 0x003566, 0x00B4D8, 0xCAF0F8 },
};
static const uint8_t pal_n[15] = { 2, 2, 4, 5, 4, 5, 4, 4, 4, 4, 5, 4, 3, 3, 4 };
static uint32_t pal_lut[15][256];

static void pal_build(void)
{
	uint32_t p, i;

	for (p = 0u; p < 15u; p++) {
		static uint32_t rgb64[64];
		int have64 = 0;

		if (cam.learn_mask & (1u << p)) {                /* learned from the live picture (cam.c learn_service): the real colours */
			for (i = 0u; i < 64u; i++) {
				uint32_t c = cam.learned[p][i];

				rgb64[i] = (((c >> 11) & 31u) * 255u / 31u) << 16 | (((c >> 5) & 63u) * 255u / 63u) << 8 | ((c & 31u) * 255u / 31u);
			}
			have64 = 1;
		} else if (palette_lut_valid[p]) {              /* captured from the module (tools/palextract.py) */
			for (i = 0u; i < 64u; i++)
				rgb64[i] = palette_lut[p][i];
			have64 = 1;
		}
		if (have64) {
			for (i = 0u; i < 256u; i++) {
				uint32_t pos = i * 63u * 256u / 255u, seg = pos >> 8, f = pos & 255u, c0, c1, ch, out = 0xFF000000u, sh;

				if (seg > 62u) {
					seg = 62u;
					f = 256u;
				}
				c0 = rgb64[seg];
				c1 = rgb64[seg + 1u];
				for (sh = 0u; sh < 24u; sh += 8u) {
					ch = ((((c0 >> sh) & 255u) * (256u - f)) + (((c1 >> sh) & 255u) * f)) >> 8;
					out |= (ch > 255u ? 255u : ch) << sh;
				}
				pal_lut[p][i] = out;
			}
			continue;
		}
		for (i = 0u; i < 256u; i++) {
			uint32_t pos = i * (uint32_t)(pal_n[p] - 1u) * 256u / 255u, seg = pos >> 8, f = pos & 255u, c0, c1, ch, out = 0xFF000000u;
			uint32_t sh;

			if (seg > (uint32_t)pal_n[p] - 2u) {
				seg = (uint32_t)pal_n[p] - 2u;
				f = 256u;
			}
			c0 = pal_stops[p][seg];
			c1 = pal_stops[p][seg + 1u];
			for (sh = 0u; sh < 24u; sh += 8u) {
				uint32_t a = (c0 >> sh) & 255u, b = (c1 >> sh) & 255u;

				ch = (a * (256u - f) + b * f) >> 8;
				out |= (ch > 255u ? 255u : ch) << sh;
			}
			pal_lut[p][i] = out;
		}
	}
}

/* ---------------------------------------------------------------- small helpers */
static uint32_t hs(uint32_t h, const char *s)
{
	while (*s)
		h = gfx_h(h, (uint32_t)(uint8_t)*s++);
	return h;
}

static char *put_t(char *d, int32_t t_x10, int dec)
{
	return ui_put_t10(d, t_x10, g_set.units, dec);
}

static const char *unit_str(void)
{
	return g_set.units ? "°F" : "°C";
}

static const char *range_str(uint32_t r)
{
	static const char *const n[3] = { "−20…150°", "100…550°", 0 };

	return r < 2u ? n[r] : ui_str(S_AUTO);
}

static uint32_t chip_h(uint32_t font)
{
	return font == FONT_F13S ? 22u : 17u;
}

/* translucent "glass" chip with text; returns its width */
static int chip(int x, int y, uint32_t font, uint32_t col, const char *s, int padx)
{
	int w = gfx_text_w(font, s) + 2 * padx, h = (int)chip_h(font);

	gfx_rrect(x, y, w, h, font == FONT_F13S ? 8 : 6, C_GLASS2, C_HAIR, 1);
	gfx_text(font, x + padx, y + h - (font == FONT_F13S ? 6 : 5), col, s);
	return w;
}

/* ---------------------------------------------------------------- soft keys */
struct sk {
	const char *l[4];
	const char *s[4];
};
static struct sk SK;

/* physical order, left to right: MENU, MARK, HOLD, SAVE */
static void sk_set_live(const char *l0, const char *s0, const char *l1, const char *s1, const char *l2, const char *s2,
                        const char *l3, const char *s3)
{
	SK.l[0] = l0; SK.s[0] = s0; SK.l[1] = l1; SK.s[1] = s1; SK.l[2] = l2; SK.s[2] = s2; SK.l[3] = l3; SK.s[3] = s3;
}

/* every other screen is written as (back/cancel, up/minus, down/plus, select/done) and shown mirrored: MENU = select / done,
 * MARK = up / minus, HOLD = down / plus, SAVE = back (the key handlers translate the same way, see ui_key) */
static void sk_set(const char *l0, const char *s0, const char *l1, const char *s1, const char *l2, const char *s2,
                   const char *l3, const char *s3)
{
	sk_set_live(l3, s3, l1, s1, l2, s2, l0, s0);
}

static void d_softkeys(const void *arg)
{
	const struct sk *k = arg;
	int i;

	gfx_fill(0, SOFT_Y, 320, 50, C_GLASS2);
	gfx_fill(0, SOFT_Y, 320, 1, C_HAIR);
	for (i = 0; i < 4; i++) {
		if (i)
			gfx_fill(i * 80, SOFT_Y + 1, 1, 49, C_HAIR);
		if (k->l[i])
			gfx_text_c(FONT_F12S, i * 80 + 40, 452, C_TEXT, k->l[i]);
		if (k->s[i] && k->s[i][0])
			gfx_text_c(FONT_F11R, i * 80 + 40, 466, C_TEXT3, k->s[i]);
	}
}

static void comp_softkeys(void)
{
	uint32_t h = 1u, i;

	for (i = 0u; i < 4u; i++) {
		h = hs(h, SK.l[i] ? SK.l[i] : "");
		h = hs(h, SK.s[i] ? SK.s[i] : "");
	}
	gfx_comp(1, 0, SOFT_Y, 320, 50, h, d_softkeys, &SK);
}

/* ---------------------------------------------------------------- centred plate (calibrating, saved, errors) */
struct plate {
	int x, y, w, h;
	uint32_t kind;                              /* 0 spinner, 1 check, 2 error, 3 info */
	uint32_t phase;
	const char *title, *sub;
};
static struct plate PL, PT;                     /* PL: state plate, PT: toast */

static void plate_layout(struct plate *p, int y)
{
	int tw = gfx_text_w(FONT_F15S, p->title), sw = p->sub ? gfx_text_w(FONT_F12R, p->sub) : 0;

	p->w = 18 + 22 + 12 + (tw > sw ? tw : sw) + 18;
	if (p->w > 312)
		p->w = 312;
	p->h = p->sub ? 65 : 50;
	p->x = (320 - p->w) / 2;
	p->y = y;
}

static void d_plate(const void *arg)
{
	const struct plate *p = arg;
	int ix = p->x + 18 + 11, iy = p->y + p->h / 2, tx = p->x + 18 + 22 + 12;

	gfx_rrect(p->x, p->y, p->w, p->h, 18, C_GLASS2, C_HAIR, 1);
	if (p->kind == 0u) {
		gfx_spinner(ix, iy, 11, p->phase, 0x2EFFFFFFu, C_ACC);
	} else if (p->kind == 1u) {
		gfx_disc(ix, iy, 11, C_OK);
		(void)gfx_text(FONT_F15S, ix - 6, iy + 8, 0xFF06210Fu, GI_CHECK);
	} else {
		gfx_disc(ix, iy, 11, p->kind == 2u ? C_HOT : C_COLD);
		gfx_text_c(FONT_F15S, ix, iy + 6, 0xFF1A0705u, "!");
	}
	if (p->sub) {
		gfx_text(FONT_F15S, tx, p->y + 29, C_TEXT, p->title);
		gfx_text(FONT_F12R, tx, p->y + 47, C_TEXT2, p->sub);
	} else {
		gfx_text(FONT_F15S, tx, p->y + 30, C_TEXT, p->title);
	}
}

/* ---------------------------------------------------------------- LIVE */
struct live_view {
	uint8_t usb, have, cal, nosig, warm, frozen, alarm, torch, charging, batt_valid, batt_lvl, spin;
	int32_t ctr, mx, mn;
	int16_t mxx, mxy, mnx, mny;
	uint32_t pal;
	char status_l[40], status_r[40], big[20], cap[64], hot[20], cold[20], smax[16], smin[16], rng[24], eps[16], pct[12];
	char alarm_l[44];
	char warm_sub[72];
	uint8_t rec;                                 /* a screen recording runs: red dot + mm:ss in the status pill */
	char rec_t[12];
};
static struct live_view LV;

struct marker {
	int x, y;
	uint32_t col, tcol;
	char txt[20];
	int chx, chy, chw, leader;        /* value chip position (chosen by marker_place), leader line to the crosshair */
	int bx, by, bw, bh;               /* bounding box of crosshair + chip + leader (the component rectangle) */
};
static struct marker MH, MC;

static void d_dim(const void *arg)
{
	(void)arg;
	gfx_fill(0, 0, 320, IMG_H + 3, 0x73000000u);
}

static void d_edge(const void *arg)
{
	(void)arg;
	gfx_edge_glow(0, 0, 320, SOFT_Y, 0xFF5A4Au, 4, 36, 115u);
}

static void d_battery(int xr, int yc, const struct live_view *v, const char *pct)
{
	int tw = pct[0] ? gfx_text_w(FONT_F12R, pct) : 0, x = xr - tw - (tw ? 4 : 0) - 22, y = yc - 5;
	uint32_t col = v->charging ? C_COLD : (v->batt_lvl <= 1u ? C_HOT : C_OK);

	gfx_rrect(x, y, 22, 11, 3, 0u, C_TEXT2, 1);
	if (v->batt_valid && v->batt_lvl)
		gfx_rrect(x + 2, y + 2, (18 * (int)v->batt_lvl) / 5, 7, 1, col, 0u, 0);
	if (tw)
		gfx_text(FONT_F12R, x + 22 + 4, yc + 4, C_TEXT, pct);
}

/* the status pill: right to left the battery, the REC chip (recording), then from the left palette, range, emissivity and the
 * PAUSED / PC chips and the torch dot - each only while it still fits, so nothing is ever drawn over the battery or the REC chip
 * (device frame 2026-12-09: the REC timer ran under the battery). Emissivity goes first, then the range text. */
static void d_status(const void *arg)
{
	const struct live_view *v = arg;
	int x = 18, lim, w_bat, w_paused = 0, w_usb = 0, w_eps, w_rng, need;

	if (v->alarm) {
		gfx_rrect(8, 8, 304, 30, 15, 0xD178120Cu, C_HAIR, 1);
		x += gfx_text(FONT_F12S, x, 27, C_TEXT, v->alarm_l);
		gfx_text_r(FONT_F12R, 302, 27, C_TEXT2, v->status_r);
		return;
	}
	gfx_rrect(8, 8, 304, 30, 15, C_GLASS, C_HAIR, 1);
	w_bat = 22 + (v->pct[0] ? gfx_text_w(FONT_F12R, v->pct) + 4 : 0);
	lim = 302 - w_bat - 8;                                    /* everything else ends left of this */
	if (v->rec) {
		int w = 18 + gfx_text_w(FONT_F12S, v->rec_t) + 8, rx = lim - w;

		gfx_rrect(rx, 13, w, 20, 10, 0x59000000u, 0u, 0);
		gfx_disc(rx + 10, 23, 5, 0xFFFF3B30u);
		gfx_text(FONT_F12S, rx + 20, 27, C_TEXT, v->rec_t);
		lim = rx - 6;
	}
	if (v->frozen)
		w_paused = gfx_text_w(FONT_F11S, ui_str(S_PAUSED)) + 12 + 8;
	if (v->usb)
		w_usb = gfx_text_w(FONT_F11S, ui_str(S_USB_CHIP)) + 12 + 8;
	w_rng = gfx_text_w(FONT_F12R, v->rng) + 8;
	w_eps = gfx_text_w(FONT_F12R, v->eps) + 8;
	x += gfx_text(FONT_F12S, x, 27, C_TEXT, v->status_l) + 8;
	need = w_paused + w_usb + (v->torch ? 14 : 0);            /* the chips have priority over the two texts */
	if (x + w_rng + w_eps + need <= lim) {
		x += gfx_text(FONT_F12R, x, 27, C_TEXT2, v->rng) + 8;
		x += gfx_text(FONT_F12R, x, 27, C_TEXT2, v->eps) + 8;
	} else if (x + w_rng + need <= lim) {
		x += gfx_text(FONT_F12R, x, 27, C_TEXT2, v->rng) + 8;
	}
	if (v->frozen && x + w_paused - 8 <= lim) {
		int w = w_paused - 8;

		gfx_rrect(x, 14, w, 18, 9, 0x40FFB224u, 0u, 0);
		gfx_text(FONT_F11S, x + 6, 27, C_ACC, ui_str(S_PAUSED));
		x += w + 8;
	}
	if (v->usb && x + w_usb - 8 <= lim) {
		int w = w_usb - 8;

		gfx_rrect(x, 14, w, 18, 9, 0x4058C4FFu, 0u, 0);
		gfx_text(FONT_F11S, x + 6, 27, C_COLD, ui_str(S_USB_CHIP));
		x += w + 8;
	}
	if (v->torch && x + 8 <= lim)
		gfx_disc(x + 4, 23, 4, C_ACC);
	d_battery(302, 23, v, v->pct);
}

static void d_cross(const void *arg)
{
	int cx = (int)(intptr_t)arg >> 16, cy = (int)(intptr_t)arg & 0xFFFF;

	gfx_fill(cx - 2, cy - 10, 4, 20, 0x8C000000u);
	gfx_fill(cx - 10, cy - 2, 20, 4, 0x8C000000u);
	gfx_fill(cx - 1, cy - 9, 2, 18, C_TEXT);
	gfx_fill(cx - 9, cy - 1, 18, 2, C_TEXT);
}

static int rects_hit(int ax, int ay, int aw, int ah, int bx, int by, int bw, int bh)
{
	return ax < bx + bw && bx < ax + aw && ay < by + bh && by < ay + ah;
}

/* the chip must stay clear of the status pill, the colour-scale column and the readout card */
static int chip_free(int x, int y, int w, int h)
{
	if (x < 4 || x + w > 316 || y < 44 || y + h > 428)
		return 0;
	return !rects_hit(x, y, w, h, 0, 0, 320, 44) && !rects_hit(x, y, w, h, 268, 88, 52, 260) &&
	       !rects_hit(x, y, w, h, 6, 342, 308, 84);
}

/* nearest point of the chip rectangle to the crosshair centre */
static void chip_near(const struct marker *m, int *nx, int *ny)
{
	int x = m->x, y = m->y;

	*nx = x < m->chx ? m->chx : x > m->chx + m->chw ? m->chx + m->chw : x;
	*ny = y < m->chy ? m->chy : y > m->chy + 22 ? m->chy + 22 : y;
}

/* The crosshair stays at the true position; the value chip goes to the first free side: right, left, above, below. When none of those
 * is free (point under the status pill, scale column or readout card) the chip takes the free spot NEAREST to the point - it may lie
 * over the picture, only the pill / scale / card rectangles are avoided - and a thin leader joins it to the crosshair. */
static void marker_place(struct marker *m)
{
	int w = gfx_text_w(FONT_F13S, m->txt) + 14, h = 22, cx = m->x, cy = m->y, x = 0, y = 0, ok = 0, i;
	int cand[4][2];

	cand[0][0] = cx + 12;       cand[0][1] = cy - 11;
	cand[1][0] = cx - 12 - w;   cand[1][1] = cy - 11;
	cand[2][0] = cx - w / 2;    cand[2][1] = cy - 12 - h;
	cand[3][0] = cx - w / 2;    cand[3][1] = cy + 14;
	m->leader = 0;
	for (i = 0; i < 4 && !ok; i++) {
		x = cand[i][0];
		y = cand[i][1];
		if (i >= 2) {                                   /* above / below: slide sideways into the free area */
			if (x < 4)
				x = 4;
			if (x + w > 316)
				x = 316 - w;
		}
		if (chip_free(x, y, w, h))
			ok = 1;
	}
	if (!ok) {
		int best = 0x7FFFFFFF, px, py;

		for (py = 44; py + h <= 428; py += 2) {
			for (px = 4; px + w <= 316; px += 3) {
				int nx = cx < px ? px : cx > px + w ? px + w : cx, ny = cy < py ? py : cy > py + h ? py + h : cy;
				int dx = nx - cx, dy = ny - cy, d = dx * dx + dy * dy;

				if (d < 11 * 11 || d >= best || !chip_free(px, py, w, h))
					continue;
				best = d;
				x = px;
				y = py;
				ok = 1;
			}
		}
		if (ok && best > 16 * 16)
			m->leader = 1;
	}
	if (!ok) {                                          /* nothing free at all: above the card */
		x = cx - w / 2;
		if (x > 266 - w)
			x = 266 - w;
		if (x < 4)
			x = 4;
		y = 342 - h - 4;
		m->leader = 1;
	}
	m->chx = x;
	m->chy = y;
	m->chw = w;
	{
		int x0 = cx - 11, y0 = cy - 11, x1 = cx + 11, y1 = cy + 11;      /* bounding box */

		if (x < x0) x0 = x;
		if (y < y0) y0 = y;
		if (x + w > x1) x1 = x + w;
		if (y + h > y1) y1 = y + h;
		if (x0 < 0) x0 = 0;
		if (y0 < 0) y0 = 0;
		if (x1 > 320) x1 = 320;
		if (y1 > 430) y1 = 430;
		m->bx = x0; m->by = y0; m->bw = x1 - x0; m->bh = y1 - y0;
	}
}

static void d_marker(const void *arg)
{
	const struct marker *m = arg;
	int cx = m->x, cy = m->y;

	gfx_fill(cx - 2, cy - 10, 4, 20, 0x8C000000u);
	gfx_fill(cx - 10, cy - 2, 20, 4, 0x8C000000u);
	gfx_fill(cx - 1, cy - 9, 2, 18, m->col);
	gfx_fill(cx - 9, cy - 1, 18, 2, m->col);
	if (m->leader) {                                    /* the chip is not next to its point: a thin leader (Bresenham) to the crosshair */
		int nx, ny, dx, dy, sx, sy, err, x, y;

		chip_near(m, &nx, &ny);
		x = nx;
		y = ny;
		dx = cx > nx ? cx - nx : nx - cx;
		dy = cy > ny ? ny - cy : cy - ny;                 /* -|dy| */
		sx = nx < cx ? 1 : -1;
		sy = ny < cy ? 1 : -1;
		err = dx + dy;
		for (;;) {
			int e2 = 2 * err;

			if ((x - cx) * (x - cx) + (y - cy) * (y - cy) <= 12 * 12)
				break;
			gfx_fill(x, y, 2, 2, m->col);
			if (e2 >= dy) { err += dy; x += sx; }
			if (e2 <= dx) { err += dx; y += sy; }
		}
	}
	(void)chip(m->chx, m->chy, FONT_F13S, m->tcol, m->txt, 7);
}

static void d_scale(const void *arg)
{
	const struct live_view *v = arg;
	int cx = 276 + 17, tw;

	tw = gfx_text_w(FONT_F11S, v->smax) + 8;
	gfx_rrect(cx - tw / 2, 92, tw, 17, 6, C_GLASS2, 0u, 0);
	gfx_text(FONT_F11S, cx - tw / 2 + 4, 92 + 12, C_TEXT, v->smax);
	tw = gfx_text_w(FONT_F11S, v->smin) + 8;
	gfx_rrect(cx - tw / 2, 342 - 17, tw, 17, 6, C_GLASS2, 0u, 0);
	gfx_text(FONT_F11S, cx - tw / 2 + 4, 342 - 5, C_TEXT, v->smin);
	gfx_grad(cx - 4, 92 + 17 + 6, 8, 250 - 2 * (17 + 6), 4, 1, pal_lut[v->pal], 0x40FFFFFFu);
}

static void d_readout(const void *arg)
{
	const struct live_view *v = arg;
	int x, tw;

	if (v->cal)
		gfx_opacity(140u);
	gfx_rrect(10, 346, 300, 72, 14, C_GLASS, C_HAIR, 1);
	x = 24 + gfx_text(FONT_F40S, 24, 389, v->have ? C_TEXT : C_TEXT3, v->big);
	if (v->have)
		(void)gfx_text(FONT_F18R, x + 2, 389, C_TEXT2, unit_str());
	gfx_text(FONT_F11R, 24, 407, C_TEXT3, v->cap);
	if (v->have) {
		tw = gfx_text_w(FONT_F14S, v->hot);
		gfx_text(FONT_F14S, 296 - tw, 376, 0xFFFFB3A9u, v->hot);
		gfx_tri(288 - tw, 367, 284 - tw, 375, 292 - tw, 375, 0xFFFFB3A9u);
		tw = gfx_text_w(FONT_F14S, v->cold);
		gfx_text(FONT_F14S, 296 - tw, 398, 0xFFA9E1FFu, v->cold);
		gfx_tri(288 - tw, 397, 284 - tw, 389, 292 - tw, 389, 0xFFA9E1FFu);
	}
	gfx_opacity(255u);
}

static void d_toast(const void *arg)
{
	d_plate(arg);
}

static void d_rec(const void *arg)
{
	int i;

	(void)arg;
	for (i = 0; i < (int)U.rec_n; i++) {
		char b[16];
		char *p = b;

		*p++ = 'P';
		*p++ = (char)('1' + i);
		*p++ = ' ';
		(void)put_t(p, U.rec[i], 1);
		(void)chip(8, 46 + i * 22, FONT_F12S, C_TEXT, b, 7);
	}
}

static void live_latch(void)
{
	struct cam_pub p;
	struct live_view *v = &LV;
	char *q;
	const struct at32_state *a = at32_get_state();

	v->have = (uint8_t)cam_get_pub(&p);
	v->cal = cam.state == CAM_CALIBRATING && cam.boot_state == CB_DONE;           /* before that: the start-up plate */
	v->nosig = cam.state == CAM_NO_SIGNAL;
	v->warm = cam.state == CAM_WARMUP || (!v->have && !v->nosig && !v->cal);
	v->frozen = cam.frozen;
	v->usb = AS.usb_host && !AS.usb_active;
	{
		const struct rec_status *rs = rec_status();
		uint32_t sec = rs->ms / 1000u;

		v->rec = (uint8_t)rs->on;
		v->rec_t[0] = (char)('0' + (sec / 600u) % 10u); v->rec_t[1] = (char)('0' + (sec / 60u) % 10u); v->rec_t[2] = ':';
		v->rec_t[3] = (char)('0' + (sec % 60u) / 10u); v->rec_t[4] = (char)('0' + sec % 10u); v->rec_t[5] = '\0';
	}
	v->alarm = AS.alarm_on && !AS.alarm_muted;
	v->torch = (uint8_t)AS.torch;
	v->pal = g_set.palette < 15u ? g_set.palette : 0u;
	v->charging = a->batt_charging;
	v->batt_valid = a->batt_valid;
	v->batt_lvl = a->batt_level > 5u ? 5u : (uint8_t)a->batt_level;
	v->spin = (uint8_t)((U.now / 110u) & 7u);
	if (v->have) {
		v->ctr = p.center_x10; v->mx = p.max_x10; v->mn = p.min_x10;
		v->mxx = (int16_t)p.max_x; v->mxy = (int16_t)p.max_y; v->mnx = (int16_t)p.min_x; v->mny = (int16_t)p.min_y;
	}
	(void)ui_put_s(v->status_l, ui_str(S_PAL0 + v->pal));
	(void)ui_put_s(v->rng, range_str(g_set.range));
	q = ui_put_s(v->eps, "ε ");
	(void)ui_put_fixed(q, g_set.emissivity, 2, 0);
	v->pct[0] = '\0';
	if (a->batt_valid) {
		q = ui_put_dec(v->pct, (uint32_t)v->batt_lvl * 20u);
		(void)ui_put_s(q, "%");
	}
	if (v->have) {
		q = put_t(v->big, v->ctr, 1);
		(void)q;
		q = put_t(v->hot, v->mx, 1);
		(void)ui_put_s(q, "°");
		q = put_t(v->cold, v->mn, 1);
		(void)ui_put_s(q, "°");
		q = put_t(v->smax, v->mx, 0);
		(void)ui_put_s(q, "°");
		q = put_t(v->smin, v->mn, 0);
		(void)ui_put_s(q, "°");
	} else {
		(void)ui_put_s(v->big, "--.-");
		v->hot[0] = v->cold[0] = v->smax[0] = v->smin[0] = '\0';
	}
	q = ui_put_s(v->cap, v->cal ? ui_str(S_LAST_VALUE) : ui_str(S_CENTER));
	if (!v->cal) {
		q = ui_put_s(q, " · ");
		q = ui_put_dec(q, g_set.distance_cm);
		q = ui_put_s(q, " ");
		(void)ui_put_s(q, ui_str(S_CM));
	}
	/* start-up plate text: waiting for the module, then the progress of the init script */
	if (cam.boot_state < CB_SCRIPT) {
		q = ui_put_s(v->warm_sub, cam.boot_attempt ? ui_str(S_CAM_RETRY) : ui_str(S_CAM_WAIT));
		(void)ui_put_s(q, "…");
	} else if (cam.boot_state == CB_SCRIPT) {
		q = ui_put_s(v->warm_sub, ui_str(S_CAM_CONF));
		q = ui_put_s(q, " ");
		q = ui_put_dec(q, cam.script_step < cam.cmd_n ? cam.script_step + 1u : cam.cmd_n);
		q = ui_put_s(q, " / ");
		(void)ui_put_dec(q, cam.cmd_n);
	} else {
		v->warm_sub[0] = '\0';
	}
	if (v->alarm) {
		q = ui_put_s(v->alarm_l, ui_str(S_OVERHEAT));
		q = ui_put_s(q, " ");
		q = put_t(q, v->mx, 1);
		q = ui_put_s(q, " ");
		(void)ui_put_s(q, unit_str());
		q = ui_put_s(v->status_r, ui_str(S_THRESHOLD));
		q = ui_put_s(q, " ");
		q = put_t(q, (int32_t)g_set.alarm_c * 10, 0);                 /* L11: the threshold is stored in C, shown in the chosen unit */
		q = ui_put_s(q, " ");
		(void)ui_put_s(q, unit_str());
	}
	/* markers */
	MH.x = v->mxx; MH.y = v->mxy + (int)THERM_Y; MH.col = C_HOT; MH.tcol = 0xFFFFD0CAu;
	(void)ui_put_s(MH.txt, v->hot);
	MC.x = v->mnx; MC.y = v->mny + (int)THERM_Y; MC.col = C_COLD; MC.tcol = 0xFFCFEEFFu;
	(void)ui_put_s(MC.txt, v->cold);
	marker_place(&MH);
	marker_place(&MC);
}

static uint32_t lv_sig_status(const struct live_view *v)
{
	uint32_t h = 7u;

	h = hs(h, v->status_l); h = hs(h, v->rng); h = hs(h, v->eps); h = hs(h, v->pct);
	h = gfx_h(h, (uint32_t)v->frozen | (uint32_t)v->torch << 1 | (uint32_t)v->charging << 2 | (uint32_t)v->batt_lvl << 3 |
	             (uint32_t)v->alarm << 8 | (uint32_t)v->batt_valid << 9 | (uint32_t)v->usb << 10 | (uint32_t)v->rec << 11);
	if (v->rec)
		h = hs(h, v->rec_t);
	if (v->alarm) {
		h = hs(h, v->alarm_l);
		h = hs(h, v->status_r);
	}
	return gfx_h(h, ui_lang());
}

static void build_live(void)
{
	struct live_view *v = &LV;
	const char *l0 = ui_str(S_MENU), *l2 = v->frozen ? ui_str(S_RESUME) : ui_str(S_HOLD);
	uint32_t h;
	int show_img = v->have && !v->nosig && !(v->warm && !v->have);

	if (v->alarm)
		l2 = ui_str(S_MUTE);
	else if (AS.usb_host && AS.usb_offer)
		l2 = ui_str(S_USB_DISK);
	/* UI_KEYS.md: the four front buttons carry a long action here (no auto-repeat), and every one is named in the second line -
	 * also while calibrating, during an alarm and while the "saved" toast offers the gallery */
	sk_set_live(l0, U.rec_n < 4u ? ui_str(S_LONG_POINTS) : "", ui_str(S_SNAP), v->rec ? ui_str(S_LONG_STOP) : ui_str(S_LONG_VIDEO), l2,
	            ui_str(S_LONG_TORCH), ui_str(S_PALETTE), ui_str(S_LONG_RANGE));
	if (U.now < U.toast_until && U.toast_kind == 1u && !v->cal)
		SK.l[1] = ui_str(S_GALLERY);
	if (v->cal)
		gfx_comp(10, 0, 0, 320, IMG_H + 3, 1u, d_dim, 0);
	if (v->alarm)
		gfx_comp(11, 0, 0, 320, SOFT_Y, 1u, d_edge, 0);
	gfx_comp(12, 0, 0, 320, 44, lv_sig_status(v), d_status, v);
	if (U.rec_n) {
		h = U.rec_n;
		{
			uint32_t i;
			for (i = 0u; i < U.rec_n; i++)
				h = gfx_h(h, (uint32_t)U.rec[i]);
		}
		gfx_comp(13, 8, 46, 100, (int)U.rec_n * 22, gfx_h(h, g_set.units), d_rec, 0);
	}
	if (show_img && !v->cal) {
		if (!v->alarm)
			gfx_comp(14, 160 - 11, 213 - 11, 22, 22, 1u, d_cross, (const void *)(intptr_t)((160 << 16) | 213));
		if (!v->alarm) {
			h = hs(gfx_h(2u, (uint32_t)MC.x << 16 | (uint32_t)MC.y), MC.txt);
			gfx_comp(15, MC.bx, MC.by, MC.bw, MC.bh, hs(gfx_h(h, (uint32_t)MC.chx << 12 | (uint32_t)MC.chy), MC.txt), d_marker, &MC);
		}
		h = hs(gfx_h(3u, (uint32_t)MH.x << 16 | (uint32_t)MH.y), MH.txt);
		gfx_comp(16, MH.bx, MH.by, MH.bw, MH.bh, hs(gfx_h(h, (uint32_t)MH.chx << 12 | (uint32_t)MH.chy), MH.txt), d_marker, &MH);
		h = hs(hs(gfx_h(5u, v->pal | cam.learn_seq << 8), v->smax), v->smin);
		gfx_comp(17, 276, 92, 34, 250, h, d_scale, v);
	}
	h = hs(hs(hs(gfx_h(9u, v->have | (uint32_t)v->cal << 1), v->big), v->hot), v->cold);
	h = hs(gfx_h(h, g_set.units), v->cap);
	gfx_comp(18, 10, 346, 300, 72, h, d_readout, v);
	if (v->cal || v->nosig || (!v->have && cam.state != CAM_LIVE)) {
		const char *t, *s;
		uint32_t kind = 0u;

		if (v->cal) {
			t = ui_str(S_CALIBRATING); s = ui_str(S_CAL_SUB);
		} else if (v->nosig) {
			t = ui_str(S_NO_SIGNAL); s = AS.no_signal_hint ? ui_str(S_NO_SIGNAL_HINT) : ui_str(S_NO_SIGNAL_SUB); kind = 2u;
		} else {
			t = ui_str(S_CAM_START); s = v->warm_sub[0] ? v->warm_sub : ui_str(S_WARMUP_SUB);
		}
		PL.title = t; PL.sub = s; PL.kind = kind; PL.phase = v->spin;
		plate_layout(&PL, 190);
		gfx_comp(19, PL.x, PL.y, PL.w, PL.h, hs(hs(gfx_h(11u, kind << 8 | (kind ? 0u : v->spin)), t), s), d_plate, &PL);
	}
	if (U.now < U.toast_until) {
		PT.title = U.toast_text;
		PT.sub = U.toast_kind == 1u ? (U.toast_sub[0] ? U.toast_sub : ui_str(S_SAVED_SUB)) : ui_str(U.toast_sub_id);
		PT.kind = U.toast_kind == 1u ? 1u : 2u;
		plate_layout(&PT, 64);
		gfx_comp(20, PT.x, PT.y, PT.w, PT.h, hs(hs(13u, PT.title), PT.sub), d_toast, &PT);
	}
	if (AS.usb_host && AS.usb_offer && !v->cal) {
		static struct plate PU;

		PU.title = ui_str(S_USB_PC);
		PU.sub = ui_str(S_USB_ASK);
		PU.kind = 3u;
		plate_layout(&PU, U.now < U.toast_until ? 136 : 64);
		gfx_comp(21, PU.x, PU.y, PU.w, PU.h, hs(hs(15u, PU.title), PU.sub), d_plate, &PU);
	}
	comp_softkeys();
}

/* ---------------------------------------------------------------- PALETTE sheet */
static uint32_t pal_seq_seen;

static void d_sheet(const void *arg)
{
	char b[12];
	char *q;
	int i, sel = (int)g_set.palette;

	(void)arg;
	gfx_rrect(0, 218, 320, 212 + 24, 20, C_GLASS2, C_HAIR, 1);
	gfx_text(FONT_F15S, 16, 218 + 14 + 14, C_TEXT, ui_str(S_PALETTE));
	q = ui_put_dec(b, (uint32_t)sel + 1u);
	q = ui_put_s(q, " / 15");
	gfx_text_r(FONT_F12R, 304, 218 + 14 + 14, C_TEXT3, b);
	for (i = 0; i < 15; i++) {
		int col = i % 5, row = i / 5;
		int cx = 12 + (296 - 32) * 0 + (int)((296 * (2 * col + 1)) / 10) - 0;
		int x = cx - 24, y = 218 + 14 + 20 + 10 + row * (30 + 4 + 13 + 8) + 0;
		const char *nm = ui_str(S_PAL0 + (uint32_t)i);

		if (i == sel)
			gfx_rrect(x - 4, y - 4, 56, 38, 10, 0u, C_ACC, 2);
		gfx_grad(x, y, 48, 30, 8, 0, pal_lut[i], C_HAIR);
		gfx_text_c(i == sel ? FONT_F11S : FONT_F11R, cx, y + 30 + 14, i == sel ? C_TEXT : C_TEXT2, nm);
	}
}

static void build_pal(void)
{
	uint32_t h = gfx_h(g_set.palette, ui_lang() | cam.learn_seq << 8);

	gfx_comp(30, 0, 218 - 4, 320, SOFT_Y - 214, h, d_sheet, 0);
	sk_set(ui_str(S_BACK), "", GI_LEFT, ui_str(S_PREV), GI_RIGHT, ui_str(S_NEXT), ui_str(S_DONE), "");
	comp_softkeys();
}

/* ---------------------------------------------------------------- generic list rows (settings, about) */
enum { E_EMIS = 1, E_DIST, E_RANGE, E_COMP, E_UNITS, E_LIMIT, E_BRIGHT, E_SLEEP, E_OFF, E_LANG, E_VOLUME, E_FMT,
       R_ALARM_EN, R_SOUND, R_GALLERY, R_DELALL, R_ABOUT, R_VER, R_BATT, R_CARD, R_DEBUG, R_BTEST, R_TIME, R_USB, R_USBGO, R_CLEARPTS };
enum { RK_LINK, RK_TOGGLE, RK_INFO };
struct lrow { uint8_t id, kind; };
struct lgroup { uint16_t title; uint8_t n; const struct lrow *rows; };

static const struct lrow g_meas[] = { { E_EMIS, RK_LINK }, { E_DIST, RK_LINK }, { E_RANGE, RK_LINK }, { E_COMP, RK_LINK },
                                      { E_UNITS, RK_LINK } };
static const struct lrow g_alarm[] = { { R_ALARM_EN, RK_TOGGLE }, { E_LIMIT, RK_LINK }, { R_SOUND, RK_TOGGLE },
                                       { E_VOLUME, RK_LINK } };
static const struct lrow g_dev[] = { { E_BRIGHT, RK_LINK }, { E_SLEEP, RK_LINK }, { E_OFF, RK_LINK }, { E_LANG, RK_LINK },
                                     { R_USB, RK_TOGGLE }, { R_TIME, RK_LINK }, { R_ABOUT, RK_LINK } };
static const struct lrow g_photo[] = { { R_GALLERY, RK_LINK }, { R_DELALL, RK_LINK }, { E_FMT, RK_LINK } };
static const struct lrow g_usbgo[] = { { R_USBGO, RK_LINK } };
static const struct lrow g_points[] = { { R_CLEARPTS, RK_LINK } };
static const struct lgroup set_groups[] = {
	{ S_G_MEASURE, 5, g_meas }, { S_G_ALARM, 4, g_alarm }, { S_G_DEVICE, 7, g_dev }, { S_G_PHOTOS, 3, g_photo },
};
static const struct lrow g_info[] = { { R_VER, RK_INFO }, { R_BATT, RK_INFO }, { R_CARD, RK_INFO } };
static const struct lrow g_tools[] = { { R_DEBUG, RK_LINK }, { R_BTEST, RK_LINK } };
static const struct lgroup about_groups[] = { { S_G_INFO, 3, g_info }, { S_G_TOOLS, 2, g_tools } };

static struct {
	uint32_t sel;                               /* focus: flat index over all rows */
	int32_t scroll;
	int32_t about_sel, about_scroll;
} L;

static uint32_t secs_text(char *d, uint32_t s)
{
	char *q = d;

	if (!s)
		return (uint32_t)(ui_put_s(d, ui_str(S_NEVER)) - d);
	if (s < 60u) {
		q = ui_put_dec(q, s);
		q = ui_put_s(q, " ");
		q = ui_put_s(q, ui_str(S_SEC));
	} else {
		q = ui_put_dec(q, s / 60u);
		q = ui_put_s(q, " ");
		q = ui_put_s(q, ui_str(S_MIN));
	}
	return (uint32_t)(q - d);
}

static void choice_text(uint32_t id, uint32_t i, char *d)
{
	switch (id) {
	case E_RANGE: (void)ui_put_s(d, range_str(i)); break;
	case E_UNITS: (void)ui_put_s(d, i ? "°F" : "°C"); break;
	case E_FMT: (void)ui_put_s(d, ui_str(i ? S_FMT_BMP : S_FMT_JPG)); break;
	case E_SLEEP: {
		struct settings t = g_set;
		t.sleep_idx = (uint8_t)i;
		(void)secs_text(d, settings_sleep_s(&t));
		break;
	}
	case E_OFF: {
		struct settings t = g_set;
		t.off_idx = (uint8_t)i;
		(void)secs_text(d, settings_off_s(&t));
		break;
	}
	default: (void)ui_put_s(d, i ? "Українська" : "English"); break;
	}
}

static uint32_t choice_n(uint32_t id)
{
	return id == E_RANGE ? 3u : id == E_UNITS ? 2u : id == E_SLEEP ? 5u : id == E_OFF ? 4u : 2u;
}

static uint32_t choice_get(uint32_t id)
{
	switch (id) {
	case E_RANGE: return g_set.range;
	case E_UNITS: return g_set.units;
	case E_FMT: return g_set.photo_fmt;
	case E_SLEEP: return g_set.sleep_idx;
	case E_OFF: return g_set.off_idx;
	default: return g_set.lang == LANG_UA ? 1u : 0u;      /* list order: English, Українська */
	}
}

static void choice_set(uint32_t id, uint32_t v)
{
	switch (id) {
	case E_RANGE: g_set.range = (uint8_t)v; break;
	case E_UNITS: g_set.units = (uint8_t)v; break;
	case E_FMT: g_set.photo_fmt = (uint8_t)v; break;
	case E_SLEEP: g_set.sleep_idx = (uint8_t)v; break;
	case E_OFF: g_set.off_idx = (uint8_t)v; break;
	default: g_set.lang = (uint8_t)(v ? LANG_UA : LANG_EN); break;
	}
	app_settings_changed();
}

static int is_choice(uint32_t id)
{
	return id == E_RANGE || id == E_UNITS || id == E_SLEEP || id == E_OFF || id == E_LANG || id == E_FMT;
}

static int32_t num_get(uint32_t id)
{
	switch (id) {
	case E_EMIS: return g_set.emissivity;
	case E_DIST: return g_set.distance_cm;
	case E_COMP: return g_set.comp_x10;
	case E_BRIGHT: return g_set.brightness;
	case E_VOLUME: return g_set.volume;
	default: return g_set.alarm_c;
	}
}

static void num_set(uint32_t id, int32_t v)
{
	switch (id) {
	case E_EMIS: g_set.emissivity = (uint8_t)v; break;
	case E_DIST: g_set.distance_cm = (uint16_t)v; break;
	case E_COMP: g_set.comp_x10 = (int16_t)v; break;
	case E_BRIGHT: g_set.brightness = (uint8_t)v; break;
	case E_VOLUME: g_set.volume = (uint8_t)v; break;
	default: g_set.alarm_c = (int16_t)v; break;
	}
	app_settings_changed();
	if (id == E_VOLUME)
		snd_play(SND_CLICK);                               /* audible preview */
}

struct nrange { int32_t min, max, step, fast; };
static struct nrange num_range(uint32_t id)
{
	switch (id) {
	case E_EMIS: { struct nrange r = { 10, 99, 1, 5 }; return r; }
	case E_DIST: { struct nrange r = { 1, 1000, 1, 10 }; return r; }
	case E_COMP: { struct nrange r = { -500, 500, 1, 5 }; return r; }
	case E_BRIGHT: { struct nrange r = { 10, 100, 5, 10 }; return r; }
	case E_VOLUME: { struct nrange r = { 10, 100, 10, 10 }; return r; }
	default: { struct nrange r = { 20, 550, 1, 10 }; return r; }
	}
}

/* value text without unit, and the small unit string */
static void num_text(uint32_t id, int32_t v, char *d)
{
	switch (id) {
	case E_EMIS: (void)ui_put_fixed(d, v, 2, 0); break;
	case E_COMP: (void)ui_put_fixed(d, v, 1, 1); break;
	default: (void)ui_put_fixed(d, v, 0, 0); break;
	}
}

static const char *num_unit(uint32_t id)
{
	switch (id) {
	case E_DIST: return ui_str(S_CM);
	case E_COMP: return "°C";
	case E_BRIGHT: return "%";
	case E_VOLUME: return "%";
	case E_LIMIT: return "°C";
	default: return "";
	}
}

static void row_text(uint32_t id, char *label, char *val)
{
	static const uint16_t names[] = { 0, S_EMISSIVITY, S_DISTANCE, S_RANGE, S_COMP, S_UNITS, S_ALARM_LIMIT, S_BRIGHTNESS,
	                                  S_SLEEP_AFTER, S_OFF_AFTER, S_LANGUAGE, S_VOLUME, S_PHOTO_FMT };
	char *q;

	label[0] = val[0] = '\0';
	if (id >= 1u && id <= E_FMT)
		(void)ui_put_s(label, ui_str(names[id]));
	if (id == E_EMIS || id == E_DIST || id == E_COMP || id == E_LIMIT || id == E_BRIGHT || id == E_VOLUME) {
		num_text(id, num_get(id), val);
		q = val + (uint32_t)0;
		while (*q)
			q++;
		if (num_unit(id)[0]) {
			*q++ = ' ';
			(void)ui_put_s(q, num_unit(id));
		}
	} else if (is_choice(id)) {
		choice_text(id, choice_get(id), val);
	}
	switch (id) {
	case R_ALARM_EN:
		q = ui_put_s(label, ui_str(S_ALARM_OVER));
		q = ui_put_s(q, " ");
		q = ui_put_dec(q, (uint32_t)g_set.alarm_c);
		(void)ui_put_s(q, " °C");
		break;
	case R_SOUND: (void)ui_put_s(label, ui_str(S_SOUND)); break;
	case R_USB: (void)ui_put_s(label, ui_str(S_USB_DISK)); break;
	case R_USBGO: (void)ui_put_s(label, ui_str(S_USB_GO)); break;
	case R_CLEARPTS:
		q = ui_put_s(label, ui_str(S_CLEAR_POINTS));
		q = ui_put_s(q, " (");
		q = ui_put_dec(q, U.rec_n);
		(void)ui_put_s(q, ")");
		break;
	case R_GALLERY: (void)ui_put_s(label, ui_str(S_GALLERY)); break;
	case R_DELALL: (void)ui_put_s(label, ui_str(S_DELETE_ALL)); break;
	case R_ABOUT: (void)ui_put_s(label, ui_str(S_ABOUT)); break;
	case R_TIME: {
		uint8_t t[6];

		(void)ui_put_s(label, ui_str(S_TIME_TITLE));
		if (app_clock(t)) {
			q = ui_put_fixed(val, 100 + t[2], 0, 0);
			q = val;
			*q++ = (char)('0' + t[2] / 10u); *q++ = (char)('0' + t[2] % 10u); *q++ = '.';
			*q++ = (char)('0' + t[1] / 10u); *q++ = (char)('0' + t[1] % 10u); *q++ = '.';
			*q++ = '2'; *q++ = '0'; *q++ = (char)('0' + t[0] / 10u); *q++ = (char)('0' + t[0] % 10u); *q++ = ' ';
			*q++ = (char)('0' + t[3] / 10u); *q++ = (char)('0' + t[3] % 10u); *q++ = ':';
			*q++ = (char)('0' + t[4] / 10u); *q++ = (char)('0' + t[4] % 10u); *q = '\0';
		} else {
			(void)ui_put_s(val, ui_str(S_TIME_NOTSET));
		}
		break;
	}
	case R_VER:
		(void)ui_put_s(label, ui_str(S_VERSION));
		(void)ui_put_s(val, "ET15C OS 0.9");
		break;
	case R_BATT: {
		const struct at32_state *a = at32_get_state();

		(void)ui_put_s(label, ui_str(S_BATTERY));
		if (a->batt_valid) {
			q = ui_put_dec(val, (uint32_t)(a->batt_level > 5u ? 5u : a->batt_level) * 20u);
			q = ui_put_s(q, " %");
			if (a->batt_charging) {
				q = ui_put_s(q, " · ");
				(void)ui_put_s(q, ui_str(S_CHARGING));
			}
		} else {
			(void)ui_put_s(val, "—");
		}
		break;
	}
	case R_CARD: {
		int32_t mb = store_free_mb();

		(void)ui_put_s(label, ui_str(S_CARD));
		if (!store_present()) {
			(void)ui_put_s(val, ui_str(S_NO_CARD));
		} else if (mb < 0) {
			(void)ui_put_s(val, ui_str(S_PRESENT));
		} else {
			q = mb >= 1024 ? ui_put_fixed(val, (mb * 10) / 1024, 1, 0) : ui_put_dec(val, (uint32_t)mb);
			q = ui_put_s(q, mb >= 1024 ? " ГБ " : " МБ ");
			(void)ui_put_s(q, ui_str(S_FREE));
		}
		break;
	}
	case R_DEBUG: (void)ui_put_s(label, ui_str(S_DEBUG)); break;
	case R_BTEST: (void)ui_put_s(label, ui_str(S_BTEST)); break;
	default: break;
	}
}

static int row_on(uint32_t id)
{
	return id == R_ALARM_EN ? g_set.alarm_en : id == R_USB ? !g_set.usb_off : g_set.sound;
}

struct rw {
	int y;
	uint8_t first, last, focus, kind, on, chev;
	char label[84], val[48];
};
static struct rw RW[24];
struct glab {
	int y;
	uint16_t str;
};
static struct glab GL[5];

static void d_row(const void *arg)
{
	const struct rw *r = arg;
	int x = 12, w = 296, y = r->y, top = r->first ? y : y - 16, bot = r->last ? y + 40 : y + 56, tx;

	gfx_rrect(x, top, w, bot - top, 14, C_GROUP, 0u, 0);
	if (r->focus) {
		gfx_rrect(x, top, w, bot - top, 14, C_FOCUS, 0u, 0);
		gfx_fill(x, y + (r->first ? 4 : 0), 3, 40 - (r->first ? 4 : 0) - (r->last ? 4 : 0), C_ACC);
	}
	if (!r->first)
		gfx_fill(x, y, w, 1, C_HAIR);
	gfx_text(FONT_F14R, x + 12, y + 25, C_TEXT, r->label);
	if (r->kind == RK_TOGGLE) {
		int tx0 = x + w - 12 - 38;

		gfx_rrect(tx0, y + 9, 38, 22, 11, r->on ? C_OK : 0xFF3A3F47u, 0u, 0);
		gfx_disc(tx0 + (r->on ? 18 + 9 : 2 + 9), y + 20, 9, 0xFFFFFFFFu);
		return;
	}
	tx = x + w - 12;
	if (r->chev) {
		(void)gfx_text(FONT_F14R, tx - 8, y + 25, C_TEXT3, GI_CHEV);
		tx -= 18;
	}
	if (r->val[0])
		gfx_text_r(FONT_F14R, tx, y + 25, r->focus ? C_TEXT : C_TEXT2, r->val);
}

static void d_glabel(const void *arg)
{
	const struct glab *g = arg;

	gfx_text(FONT_F11S, 18, g->y + 14, C_TEXT3, ui_str(g->str));
}

static void d_page(const void *arg)
{
	(void)arg;
	gfx_fill(0, 0, 320, 480, C_BG);
}

static void d_h1(const void *arg)
{
	gfx_fill(0, 0, 320, 44, C_BG);
	gfx_text(FONT_F22S, 16, 38, C_TEXT, (const char *)arg);
}

static void build_list(const struct lgroup *gr, uint32_t ng, uint32_t title, int32_t *sel_p, int32_t *scroll_p)
{
	uint32_t g, k, flat = 0u, nrows = 0u, ngl = 0u, i;
	int y = 44, sel_y = 0;
	int32_t sel = *sel_p, scroll = *scroll_p;
	uint32_t total = 0u;

	for (g = 0u; g < ng; g++)
		for (k = 0u; k < gr[g].n; k++)
			if (gr[g].rows[k].kind != RK_INFO)
				total++;
	if (sel >= (int32_t)total)
		sel = (int32_t)total - 1;
	if (sel < 0)
		sel = 0;
	/* pass 1: positions */
	for (g = 0u; g < ng; g++) {
		if (ngl < 5u) {
			GL[ngl].y = y - scroll;
			GL[ngl].str = gr[g].title;
			ngl++;
		}
		y += 20;
		for (k = 0u; k < gr[g].n; k++) {
			const struct lrow *lr = &gr[g].rows[k];

			if (nrows < 24u) {
				struct rw *r = &RW[nrows];

				r->y = y - scroll;
				r->first = (uint8_t)(k == 0u);
				r->last = (uint8_t)(k + 1u == gr[g].n);
				r->kind = lr->kind;
				r->chev = lr->kind == RK_LINK;
				r->focus = 0;
				if (lr->kind != RK_INFO) {
					if (flat == (uint32_t)sel) {
						r->focus = 1u;
						sel_y = y;
					}
					flat++;
				}
				row_text(lr->id, r->label, r->val);
				r->on = (lr->kind == RK_TOGGLE) ? (uint8_t)row_on(lr->id) : 0u;
				nrows++;
			}
			y += 40;
		}
		y += 10;
	}
	if (sel_y - scroll < 48)
		scroll = sel_y - 48;
	else if (sel_y + 40 - scroll > 424)
		scroll = sel_y + 40 - 424;
	if (scroll < 0)
		scroll = 0;
	if (scroll != *scroll_p) {                  /* positions were computed with the old scroll: shift */
		int d = *scroll_p - scroll;

		for (i = 0u; i < nrows; i++)
			RW[i].y += d;
		for (i = 0u; i < ngl; i++)
			GL[i].y += d;
	}
	*sel_p = sel;
	*scroll_p = scroll;
	gfx_comp(40, 0, 0, 320, 480, 1u, d_page, 0);
	for (i = 0u; i < ngl; i++) {
		if (GL[i].y + 20 > 44 && GL[i].y < SOFT_Y)
			gfx_comp((uint16_t)(60 + i), 12, GL[i].y, 296, (GL[i].y + 20 < SOFT_Y ? 20 : SOFT_Y - GL[i].y), hs(gfx_h(1u, (uint32_t)GL[i].y), ui_str(GL[i].str)), d_glabel, &GL[i]);
	}
	for (i = 0u; i < nrows; i++) {
		struct rw *r = &RW[i];
		uint32_t h;

		if (r->y + 40 <= 44 || r->y >= SOFT_Y)
			continue;
		h = hs(hs(gfx_h(2u, (uint32_t)r->y), r->label), r->val);
		h = gfx_h(h, (uint32_t)r->focus | (uint32_t)r->on << 1 | (uint32_t)r->first << 2 | (uint32_t)r->last << 3 | (uint32_t)r->kind << 4);
		gfx_comp((uint16_t)(100 + i), 12, r->y > 44 ? r->y : 44, 296, (r->y + 40 < SOFT_Y ? r->y + 40 : SOFT_Y) - (r->y > 44 ? r->y : 44),
		         h, d_row, r);
	}
	gfx_comp(41, 0, 0, 320, 44, hs(3u, ui_str(title)), d_h1, ui_str(title));
	(void)flat;
}

static uint32_t list_row_id(const struct lgroup *gr, uint32_t ng, int32_t sel, uint32_t *kind)
{
	uint32_t g, k, flat = 0u;

	for (g = 0u; g < ng; g++)
		for (k = 0u; k < gr[g].n; k++) {
			if (gr[g].rows[k].kind == RK_INFO)
				continue;
			if (flat++ == (uint32_t)sel) {
				*kind = gr[g].rows[k].kind;
				return gr[g].rows[k].id;
			}
		}
	*kind = RK_INFO;
	return 0u;
}

/* the Photos group shows the USB-disk entry only while a host is on the bus */
static const struct lgroup *sgroups(uint32_t *n)
{
	static struct lgroup g[6];
	uint32_t i, o = 0u;

	if (U.rec_n) {                                           /* recorded points: "clear points" on top while there are any */
		g[o].title = S_G_POINTS;
		g[o].n = 1u;
		g[o].rows = g_points;
		o++;
	}
	if (AS.usb_host && !AS.usb_active) {
		g[o].title = S_G_PC;
		g[o].n = 1u;
		g[o].rows = g_usbgo;
		o++;
	}
	for (i = 0u; i < 4u; i++)
		g[o + i] = set_groups[i];
	*n = 4u + o;
	return g;
}

static void build_settings(void)
{
	int32_t sel = (int32_t)L.sel, sc = L.scroll;

	uint32_t ng;
	const struct lgroup *sg = sgroups(&ng);

	build_list(sg, ng, S_SETTINGS, &sel, &sc);
	L.sel = (uint32_t)sel;
	L.scroll = sc;
	sk_set(ui_str(S_BACK), "", GI_UP, ui_str(S_UP), GI_DOWN, ui_str(S_DOWN), ui_str(S_SELECT), "");
	comp_softkeys();
}

static void build_about(void)
{
	build_list(about_groups, 2u, S_ABOUT_TITLE, &L.about_sel, &L.about_scroll);
	sk_set(ui_str(S_BACK), "", GI_UP, ui_str(S_UP), GI_DOWN, ui_str(S_DOWN), ui_str(S_SELECT), "");
	comp_softkeys();
}

/* ---------------------------------------------------------------- value editors */
static struct {
	uint32_t id;
	int32_t psel;                               /* focused preset row (zone 1) */
	uint32_t from;                              /* screen to return to */
	uint32_t zone;                              /* 0: the value (MARK / HOLD = - / +), 1: the preset list (MARK / HOLD = up / down) */
	int32_t entry;                              /* the value when the editor opened: Back restores it */
} E;

struct preset { const char *label; int32_t v; char buf[12]; };
static struct preset PS[5];
static uint32_t PSn;

static void presets_build(void)
{
	static const int32_t emis_v[4] = { 98, 95, 80, 10 };
	static const uint16_t emis_s[4] = { S_M_SKIN, S_M_PAINT, S_M_STEEL, S_M_ALU };
	static const int32_t dist_v[4] = { 30, 100, 300, 1000 };
	uint32_t i;

	PSn = 0u;
	if (E.id == E_EMIS) {
		for (i = 0u; i < 4u; i++) {
			PS[i].label = ui_str(emis_s[i]);
			PS[i].v = emis_v[i];
			(void)ui_put_fixed(PS[i].buf, emis_v[i], 2, 0);
		}
		PSn = 4u;
	} else if (E.id == E_DIST) {
		for (i = 0u; i < 4u; i++) {
			char *q = ui_put_dec(PS[i].buf, (uint32_t)dist_v[i]);

			PS[i].label = PS[i].buf;
			PS[i].v = dist_v[i];
			(void)q;
		}
		PSn = 4u;
	}
}

struct erow { int y; uint8_t first, last, focus, check; char label[84], val[24]; };
static struct erow ER[8];
static struct { char num[16]; const char *unit, *title, *cap, *lo, *hi; char lob[12], hib[12]; int32_t frac256; uint32_t ncol; } EV;

static void d_editor_head(const void *arg)
{
	int x;
	int tx = 20 + (int)(280 * EV.frac256 / 256), w;

	(void)arg;
	gfx_fill(0, 0, 320, 230, C_BG);
	gfx_text(FONT_F22S, 16, 38, C_TEXT, EV.title);
	w = gfx_text_w(FONT_F52S, EV.num) + (EV.unit[0] ? gfx_text_w(FONT_F18R, EV.unit) + 2 : 0);
	x = 160 - w / 2;
	x += gfx_text(FONT_F52S, x, 112, C_TEXT, EV.num);
	if (EV.unit[0])
		(void)gfx_text(FONT_F18R, x + 2, 112, C_TEXT2, EV.unit);
	if (EV.cap[0])
		gfx_text_c(FONT_F12R, 160, 136, C_TEXT3, EV.cap);
	gfx_rrect(20, 158, 280, 6, 3, C_TRACK, 0u, 0);
	if (tx > 20)
		gfx_rrect(20, 158, tx - 20, 6, 3, C_ACC, 0u, 0);
	gfx_disc(tx, 161, 9, 0xFFFFFFFFu);
	gfx_text(FONT_F11R, 20, 186, C_TEXT3, EV.lob);
	gfx_text_r(FONT_F11R, 300, 186, C_TEXT3, EV.hib);
}

static void d_erow(const void *arg)
{
	const struct erow *r = arg;
	int x = 12, w = 296, y = r->y, top = r->first ? y : y - 16, bot = r->last ? y + 40 : y + 56;

	gfx_rrect(x, top, w, bot - top, 14, C_GROUP, 0u, 0);
	if (r->focus) {
		gfx_rrect(x, top, w, bot - top, 14, C_FOCUS, 0u, 0);
		gfx_fill(x, y + (r->first ? 4 : 0), 3, 40 - (r->first ? 4 : 0) - (r->last ? 4 : 0), C_ACC);
	}
	if (!r->first)
		gfx_fill(x, y, w, 1, C_HAIR);
	gfx_text(FONT_F14R, x + 12, y + 25, C_TEXT, r->label);
	if (r->check)
		(void)gfx_text(FONT_F14R, x + w - 12 - 12, y + 25, C_ACC, GI_CHECK);
	else if (r->val[0])
		gfx_text_r(FONT_F14R, x + w - 12, y + 25, r->focus ? C_TEXT : C_TEXT2, r->val);
}

static void d_elabel(const void *arg)
{
	gfx_fill(0, 200, 320, 30, C_BG);
	gfx_text(FONT_F11S, 18, 222, C_TEXT3, (const char *)arg);
}

static void build_edit(void)
{
	uint32_t i;
	int y = 232;
	const char *lbl;
	uint32_t h;

	if (is_choice(E.id)) {
		uint32_t n = choice_n(E.id), cur = choice_get(E.id);
		static const uint16_t tl[] = { 0, 0, 0, S_RANGE, 0, S_UNITS, 0, 0, S_SLEEP_AFTER, S_OFF_AFTER, S_LANGUAGE, 0, S_PHOTO_FMT };

		y = 56;
		gfx_comp(40, 0, 0, 320, 480, 1u, d_page, 0);
		for (i = 0u; i < n; i++) {
			struct erow *r = &ER[i];

			r->y = y + (int)i * 40;
			r->first = (uint8_t)(i == 0u);
			r->last = (uint8_t)(i + 1u == n);
			r->focus = (uint8_t)(i == cur);
			r->check = (uint8_t)(i == cur);
			r->val[0] = '\0';
			choice_text(E.id, i, r->label);
			h = hs(gfx_h(4u, (uint32_t)r->y), r->label);
			h = gfx_h(h, (uint32_t)r->focus | (uint32_t)r->first << 1 | (uint32_t)r->last << 2);
			gfx_comp((uint16_t)(100 + i), 12, r->y, 296, 40, h, d_erow, r);
		}
		gfx_comp(41, 0, 0, 320, 44, hs(5u, ui_str(tl[E.id])), d_h1, ui_str(tl[E.id]));
		sk_set(ui_str(S_BACK), "", GI_UP, ui_str(S_UP), GI_DOWN, ui_str(S_DOWN), ui_str(S_DONE), "");
		comp_softkeys();
		return;
	}
	{
		struct nrange nr = num_range(E.id);
		int32_t v = num_get(E.id);
		char *q;

		presets_build();
		num_text(E.id, v, EV.num);
		EV.unit = E.id == E_EMIS ? "" : num_unit(E.id);
		EV.title = E.id == E_EMIS ? ui_str(S_EMIS_TITLE) : E.id == E_DIST ? ui_str(S_DIST_TITLE) : E.id == E_COMP ? ui_str(S_COMP_TITLE) :
		           E.id == E_BRIGHT ? ui_str(S_BRIGHT_TITLE) : E.id == E_VOLUME ? ui_str(S_VOLUME) : ui_str(S_LIMIT_TITLE);
		EV.cap = E.id == E_EMIS ? ui_str(S_EMIS_CAP) : E.id == E_DIST ? ui_str(S_DIST_CAP) : E.id == E_COMP ? ui_str(S_COMP_CAP) :
		         E.id == E_LIMIT ? ui_str(S_LIMIT_CAP) : "";
		num_text(E.id, nr.min, EV.lob);
		num_text(E.id, nr.max, EV.hib);
		EV.frac256 = (int32_t)(((int64_t)(v - nr.min) * 256) / (nr.max - nr.min));
		q = EV.lob;
		(void)q;
		h = hs(hs(hs(hs(gfx_h(6u, (uint32_t)EV.frac256), EV.num), EV.title), EV.cap), EV.unit);
		gfx_comp(39, 0, 0, 320, 480, 1u, d_page, 0);
		gfx_comp(40, 0, 0, 320, 230, h, d_editor_head, 0);
		if (PSn) {
			lbl = E.id == E_EMIS ? ui_str(S_MATERIALS) : ui_str(S_PRESETS);
			gfx_comp(42, 0, 200, 320, 30, hs(7u, lbl), d_elabel, lbl);
			for (i = 0u; i < PSn; i++) {
				struct erow *r = &ER[i];

				r->y = y + (int)i * 40;
				r->first = (uint8_t)(i == 0u);
				r->last = (uint8_t)(i + 1u == PSn);
				r->focus = (uint8_t)(E.zone == 1u && (int32_t)i == E.psel);
				r->check = (uint8_t)(E.zone == 0u && PS[i].v == v);
				(void)ui_put_s(r->label, PS[i].label);
				if (E.id == E_DIST) {
					char *e = r->label;
					while (*e)
						e++;
					*e++ = ' ';
					(void)ui_put_s(e, ui_str(S_CM));
					r->val[0] = '\0';
				} else {
					(void)ui_put_s(r->val, PS[i].buf);
				}
				h = hs(hs(gfx_h(8u, (uint32_t)r->y), r->label), r->val);
				h = gfx_h(h, (uint32_t)r->focus | (uint32_t)r->first << 1 | (uint32_t)r->last << 2 | (uint32_t)r->check << 3);
				gfx_comp((uint16_t)(100 + i), 12, r->y, 296, 40, h, d_erow, r);
			}
		}
		{
			static char s1[14], s2[14], st[8];
			char *p = ui_put_s(s1, "−");
			(void)p;
			st[0] = '\0';
			if (E.id == E_EMIS)
				(void)ui_put_s(st, "0.01");
			else if (E.id == E_COMP)
				(void)ui_put_s(st, "0.1");
			else
				(void)ui_put_dec(st, (uint32_t)nr.step);
			if (PSn && E.zone)                              /* the preset list has the focus: up / down, MENU chooses it */
				sk_set(ui_str(S_BACK), "", GI_UP, ui_str(S_UP), GI_DOWN, ui_str(S_DOWN), ui_str(S_SELECT), ui_str(S_LONG_VALUE));
			else
				sk_set(ui_str(S_BACK), "", "−", st, "+", st, ui_str(S_DONE), PSn ? ui_str(S_LONG_PRESETS) : "");
			(void)s2;
		}
		comp_softkeys();
	}
}

/* ---- date / time editor: six fields, soft keys - / + / next ---- */
static struct { uint8_t v[6]; uint32_t field; } TE;                 /* v = YY MM DD hh mm ss */
static const uint8_t te_order[6] = { 2, 1, 0, 3, 4, 5 };            /* shown as DD.MM.20YY hh:mm:ss */

static uint32_t te_dim(uint32_t y, uint32_t m)
{
	static const uint8_t d[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };

	return (m == 2u && (y & 3u) == 0u) ? 29u : d[m - 1u];
}

static void te_str(uint32_t idx, char *b)
{
	uint32_t v = TE.v[idx];

	if (idx == 0u) {                                        /* year: 20YY */
		b[0] = '2'; b[1] = '0'; b[2] = (char)('0' + v / 10u); b[3] = (char)('0' + v % 10u); b[4] = '\0';
	} else {
		b[0] = (char)('0' + v / 10u); b[1] = (char)('0' + v % 10u); b[2] = '\0';
	}
}

static void d_time(const void *arg)
{
	uint32_t i, row, k;

	(void)arg;
	gfx_fill(0, 0, 320, 480, C_BG);
	gfx_text(FONT_F22S, 16, 38, C_TEXT, ui_str(S_TIME_TITLE));
	for (row = 0u; row < 2u; row++) {
		const char *sep = row == 0u ? "." : ":";
		int sw = gfx_text_w(FONT_F40S, sep), total = 2 * sw, x, y = row == 0u ? 120 : 190;
		char b[6];

		for (k = 0u; k < 3u; k++) {
			te_str(te_order[row * 3u + k], b);
			total += gfx_text_w(FONT_F40S, b);
		}
		x = 160 - total / 2;
		for (k = 0u; k < 3u; k++) {
			int w;

			i = row * 3u + k;
			te_str(te_order[i], b);
			w = gfx_text_w(FONT_F40S, b);
			gfx_text(FONT_F40S, x, y, i == TE.field ? C_ACC : C_TEXT, b);
			if (i == TE.field)
				gfx_rrect(x, y + 8, w, 3, 1, C_ACC, 0u, 0);
			x += w;
			if (k < 2u) {
				gfx_text(FONT_F40S, x, y, C_TEXT3, sep);
				x += sw;
			}
		}
	}
	gfx_text_c(FONT_F12R, 160, 250, C_TEXT3, ui_str(S_TIME_HINT));
}

static void build_time(void)
{
	uint32_t i, h = gfx_h(7u, TE.field);

	for (i = 0u; i < 6u; i++)
		h = gfx_h(h, TE.v[i]);
	gfx_comp(40, 0, 0, 320, 480, h, d_time, 0);
	sk_set(ui_str(S_BACK), "", "−", "", "+", "", TE.field == 5u ? ui_str(S_DONE) : ui_str(S_NEXT_FIELD), "");
	comp_softkeys();
}

static void time_open(void)
{
	uint32_t i;

	if (!app_clock(TE.v)) {
		static const uint8_t def[6] = { 26, 1, 1, 12, 0, 0 };

		for (i = 0u; i < 6u; i++)
			TE.v[i] = def[i];
	}
	TE.field = 0u;
	U.scr = SC_TIME;
	gfx_invalidate();
}

static void time_key(uint32_t cell, uint32_t kind)
{
	uint32_t idx = te_order[TE.field];
	int32_t v = TE.v[idx], lo, hi;

	if (cell == 0u && kind == UK_SHORT) {
		U.scr = SC_SET;
		gfx_invalidate();
		return;
	}
	if (cell == 3u && kind == UK_SHORT) {
		if (TE.field < 5u) {
			TE.field++;
		} else {
			app_set_clock(TE.v);
			U.scr = SC_SET;
			gfx_invalidate();
		}
		return;
	}
	if ((cell != 1u && cell != 2u) || (kind != UK_SHORT && kind != UK_REPEAT))
		return;
	lo = idx == 0u ? 20 : (idx == 1u || idx == 2u) ? 1 : 0;
	hi = idx == 0u ? 99 : idx == 1u ? 12 : idx == 2u ? (int32_t)te_dim(TE.v[0], TE.v[1]) : idx == 3u ? 23 : 59;
	v += cell == 2u ? 1 : -1;
	if (v > hi)
		v = lo;
	if (v < lo)
		v = hi;
	TE.v[idx] = (uint8_t)v;
	if (TE.v[2] > te_dim(TE.v[0], TE.v[1]))
		TE.v[2] = (uint8_t)te_dim(TE.v[0], TE.v[1]);
}

static int edit_presets(void)
{
	if (is_choice(E.id))
		return 0;
	presets_build();
	return PSn != 0u;
}

static void edit_open(uint32_t id, uint32_t from)
{
	E.id = id;
	E.from = from;
	E.psel = 0;
	E.zone = 0u;
	E.entry = is_choice(id) ? (int32_t)choice_get(id) : num_get(id);
	U.scr = SC_EDIT;
	gfx_invalidate();
}

/* value editors (UI_KEYS.md): SAVE = back = cancel (the value of the entry comes back), MENU = done (keep) - or, in the preset list,
 * choose the focused preset (and done); MENU long switches between the value and the preset list; MARK / HOLD (and the side
 * buttons) = - / + with accelerating auto-repeat, or up / down in the preset list; never a long press on MARK / HOLD */
static void edit_key(uint32_t cell, uint32_t kind)
{
	int psets = edit_presets();

	if (cell == 0u) {
		if (kind != UK_SHORT)
			return;
		if (is_choice(E.id)) {
			if ((int32_t)choice_get(E.id) != E.entry)
				choice_set(E.id, (uint32_t)E.entry);
		} else if (num_get(E.id) != E.entry) {
			num_set(E.id, E.entry);
		}
		U.scr = E.from;
		gfx_invalidate();
		return;
	}
	if (cell == 3u) {
		if (kind == UK_LONG && psets) {
			int32_t v = num_get(E.id);
			uint32_t i;

			E.zone = !E.zone;
			if (E.zone) {
				int32_t best = 0x7FFFFFFF;

				E.psel = 0;
				for (i = 0u; i < PSn; i++) {                 /* start at the preset nearest to the value */
					int32_t d = PS[i].v > v ? PS[i].v - v : v - PS[i].v;

					if (d < best) {
						best = d;
						E.psel = (int32_t)i;
					}
				}
			}
			return;
		}
		if (kind != UK_SHORT)
			return;
		if (psets && E.zone)
			num_set(E.id, PS[E.psel].v);
		U.scr = E.from;
		gfx_invalidate();
		return;
	}
	if ((cell != 1u && cell != 2u) || (kind != UK_SHORT && kind != UK_REPEAT))
		return;
	if (is_choice(E.id)) {
		uint32_t n = choice_n(E.id), cur = choice_get(E.id);

		if (cell == 1u)
			choice_set(E.id, cur ? cur - 1u : n - 1u);
		else
			choice_set(E.id, cur + 1u < n ? cur + 1u : 0u);
		return;
	}
	if (psets && E.zone) {
		if (cell == 1u && E.psel > 0)
			E.psel--;
		else if (cell == 2u && E.psel + 1 < (int32_t)PSn)
			E.psel++;
		return;
	}
	{
		struct nrange nr = num_range(E.id);
		int32_t v = num_get(E.id), dir = cell == 2u ? 1 : -1;

		v += dir * (kind == UK_REPEAT && U.rep_lvl >= 2u ? nr.fast : nr.step);
		if (v < nr.min)
			v = nr.min;
		if (v > nr.max)
			v = nr.max;
		num_set(E.id, v);
	}
}

/* ---------------------------------------------------------------- GALLERY grid + photo viewer */
#define GAL_MAX 200u
#define TH_W 94
#define TH_H 125
#define TH_BYTES (TH_W * TH_H)

static struct {
	uint32_t n, total, sel, top_row, opened;
	uint32_t nums[GAL_MAX];                     /* ascending file numbers; display order is newest first */
	uint8_t tstate[GAL_MAX];                    /* 0 not loaded, 1 ready, 2 unreadable */
	uint8_t tpal[GAL_MAX];
	uint8_t video[GAL_MAX];                     /* the entry (display order) is a screen recording VID_<NNNN>.avi */
	int32_t tmax[GAL_MAX];                      /* photos: max temperature; videos: duration in ms */
} G;

static struct shot SH;                          /* the photo being processed / viewed */
static uint8_t *const NORM = (uint8_t *)(uintptr_t)GAL_NORM_ADDR;       /* 192x256 index image of SH */
static struct { int32_t ctr, mx, mn; int16_t mxx, mxy, mnx, mny; uint32_t pal, num, ok, video, vms, vframes, prev; } VW;
static uint16_t *const VPREV = (uint16_t *)(uintptr_t)GAL_VPREV_ADDR;     /* the viewed video's first frame */

static uint32_t gal_num(uint32_t disp)
{
	return G.nums[G.n - 1u - disp];
}

static uint8_t *thumb_px(uint32_t slot)
{
	return (uint8_t *)(uintptr_t)(GAL_THUMB_ADDR + slot * TH_BYTES);
}

static uint16_t *vthumb_px(uint32_t slot)
{
	return (uint16_t *)(uintptr_t)(GAL_VTHUMB_ADDR + slot * TH_BYTES * 2u);
}

/* the kinds of the listed entries (after store_photo_list) */
static void gal_kinds(void)
{
	uint32_t i;

	for (i = 0u; i < G.n; i++)
		G.video[i] = (uint8_t)store_is_video(G.nums[G.n - 1u - i]);
}

/* "m:ss" */
static char *put_dur(char *q, uint32_t ms)
{
	uint32_t s = ms / 1000u;

	q = ui_put_dec(q, s / 60u);
	*q++ = ':';
	*q++ = (char)('0' + (s % 60u) / 10u);
	*q++ = (char)('0' + s % 10u);
	*q = '\0';
	return q;
}

/* plane (1/64 K style counts, 0 = invalid) -> 0..255 with min/max stretch; also finds extreme positions */
static void norm_plane(const struct shot *s, uint8_t *out, int16_t *mxx, int16_t *mxy, int16_t *mnx, int16_t *mny,
                       int32_t *tmax, int32_t *tmin, int32_t *tctr)
{
	uint32_t i, lo = 0xFFFFu, hi = 0u, span, imx = 0u, imn = 0u;

	for (i = 0u; i < RAW_W * RAW_H; i++) {
		uint32_t v = s->plane[i];

		if (!v)
			continue;
		if (v < lo) { lo = v; imn = i; }
		if (v > hi) { hi = v; imx = i; }
	}
	if (lo > hi) {
		lo = hi = 0u;
	}
	span = hi > lo ? hi - lo : 1u;
	for (i = 0u; i < RAW_W * RAW_H; i++) {
		uint32_t v = s->plane[i];

		out[i] = v <= lo ? 0u : (v >= hi ? 255u : (uint8_t)(((v - lo) * 255u) / span));
	}
	if (mxx) {
		*mxx = (int16_t)(((imx % RAW_W) * 320u) / RAW_W + 1u);
		*mxy = (int16_t)(((imx / RAW_W) * IMG_H) / RAW_H);
		*mnx = (int16_t)(((imn % RAW_W) * 320u) / RAW_W + 1u);
		*mny = (int16_t)(((imn / RAW_W) * IMG_H) / RAW_H);
	}
	if (tmax) {
		*tmax = (int32_t)(hi * 10u) / 64 - 500;
		*tmin = (int32_t)(lo * 10u) / 64 - 500;
		*tctr = (int32_t)((uint32_t)s->plane[(RAW_H / 2u) * RAW_W + RAW_W / 2u] * 10u) / 64 - 500;
	}
}

static void thumb_make(uint32_t slot, uint32_t disp)
{
	uint32_t x, y;
	uint8_t *t = thumb_px(slot);

	if (G.video[disp]) {                                  /* a recording: its stored first frame, 2 x 2 averaged down to the slot */
		struct rec_info vi;
		uint16_t *o = vthumb_px(slot);

		if (rec_info(gal_num(disp), &vi) != 0 || !vi.has_preview || rec_preview(gal_num(disp), VPREV, REC_W * REC_H) != 0) {
			G.tstate[slot] = 2u;
			return;
		}
		for (y = 0u; y < TH_H; y++) {
			uint32_t sy = (y * (REC_H - 1u)) / TH_H;

			for (x = 0u; x < TH_W; x++) {
				uint32_t sx = (x * (REC_W - 1u)) / TH_W, k, r = 0, g = 0, b = 0;
				uint16_t px[4];

				px[0] = VPREV[sy * REC_W + sx]; px[1] = VPREV[sy * REC_W + sx + 1u];
				px[2] = VPREV[(sy + 1u) * REC_W + sx]; px[3] = VPREV[(sy + 1u) * REC_W + sx + 1u];
				for (k = 0; k < 4u; k++) {
					r += px[k] >> 11; g += (px[k] >> 5) & 63u; b += px[k] & 31u;
				}
				o[y * TH_W + x] = (uint16_t)(((r >> 2) << 11) | ((g >> 2) << 5) | (b >> 2));
			}
		}
		G.tmax[slot] = (int32_t)vi.ms;
		G.tstate[slot] = 1u;
		return;
	}
	if (store_photo_load(gal_num(disp), &SH) != 0) {
		G.tstate[slot] = 2u;
		return;
	}
	norm_plane(&SH, NORM, 0, 0, 0, 0, 0, 0, 0);
	for (y = 0u; y < TH_H; y++) {
		uint32_t sy = (y * RAW_H) / TH_H;

		for (x = 0u; x < TH_W; x++) {
			uint32_t sx = (x * RAW_W) / TH_W;
			uint32_t a = NORM[sy * RAW_W + sx], b = NORM[sy * RAW_W + (sx + 1u < RAW_W ? sx + 1u : sx)];
			uint32_t c = NORM[(sy + 1u < RAW_H ? sy + 1u : sy) * RAW_W + sx];
			uint32_t d = NORM[(sy + 1u < RAW_H ? sy + 1u : sy) * RAW_W + (sx + 1u < RAW_W ? sx + 1u : sx)];

			t[y * TH_W + x] = (uint8_t)((a + b + c + d) >> 2);
		}
	}
	G.tpal[slot] = SH.meta_ok && SH.palette < 15u ? SH.palette : (uint8_t)g_set.palette;
	G.tmax[slot] = SH.meta_ok ? SH.max_x10 : 0;
	G.tstate[slot] = 1u;
}

static void gal_open(void)
{
	uint32_t i;
	int n = store_photo_list(G.nums, GAL_MAX, &G.total);

	G.n = n > 0 ? (uint32_t)n : 0u;
	gal_kinds();
	G.sel = 0u;
	G.top_row = 0u;
	G.opened = 1u;
	for (i = 0u; i < GAL_MAX; i++)
		G.tstate[i] = 0u;
	U.scr = SC_GAL;
	U.confirm = 0u;
	gfx_invalidate();
}

static void gal_fix_scroll(void)
{
	uint32_t row = G.sel / 3u;

	if (row < G.top_row)
		G.top_row = row;
	if (row > G.top_row + 1u)
		G.top_row = row - 1u;
}

static const char *photo_word(uint32_t n)
{
	if (ui_lang() == LANG_UA) {
		uint32_t m10 = n % 10u, m100 = n % 100u;

		if (m10 == 1u && m100 != 11u)
			return ui_str(S_PHOTO_WORD1);
		if (m10 >= 2u && m10 <= 4u && (m100 < 12u || m100 > 14u))
			return ui_str(S_PHOTO_WORD2);
		return ui_str(S_PHOTO_WORD5);
	}
	return n == 1u ? ui_str(S_PHOTO_WORD1) : ui_str(S_PHOTO_WORD2);
}

struct th { int x, y; uint32_t disp, slot; uint8_t state, focus, pal, video; char txt[20]; };
static struct th TH[9];                          /* the 3 x 3 grid: nine thumbnails (L11: the ninth was never drawn with 8) */
static char gal_meta_l[56], gal_meta_r[40];

static void d_gal_meta(const void *arg)
{
	(void)arg;
	gfx_fill(0, 44, 320, 24, C_BG);
	gfx_text(FONT_F12R, 16, 62, C_TEXT2, gal_meta_l);
	gfx_text_r(FONT_F12R, 304, 62, C_TEXT2, gal_meta_r);
}

static void d_thumb(const void *arg)
{
	const struct th *t = arg;

	if (t->state == 1u && t->video)
		gfx_rgb565(t->x, t->y, TH_W, TH_H, 8, vthumb_px(t->slot), TH_W, TH_H);
	else if (t->state == 1u)
		gfx_idx(t->x, t->y, TH_W, TH_H, 8, thumb_px(t->slot), TH_W, TH_H, pal_lut[t->pal], 0);
	else
		gfx_rrect(t->x, t->y, TH_W, TH_H, 8, 0xFF1D2026u, 0u, 0);
	if (t->video) {                                       /* play badge */
		int cx = t->x + TH_W / 2, cy = t->y + TH_H / 2 - 6;

		gfx_disc(cx, cy, 16, 0x99000000u);
		gfx_tri(cx - 5, cy - 8, cx - 5, cy + 8, cx + 9, cy, 0xF2FFFFFFu);
	}
	gfx_rrect(t->x, t->y, TH_W, TH_H, 8, 0u, C_HAIR, 1);
	if (t->state == 1u && t->txt[0]) {
		int w = gfx_text_w(FONT_F11S, t->txt) + 10;

		gfx_rrect(t->x + 4, t->y + TH_H - 4 - 17, w, 17, 6, C_GLASS2, 0u, 0);
		gfx_text(FONT_F11S, t->x + 9, t->y + TH_H - 4 - 5, C_TEXT, t->txt);
	} else if (t->state == 2u) {
		gfx_text_c(FONT_F15S, t->x + TH_W / 2, t->y + TH_H / 2 + 5, C_TEXT3, "!");
	}
	if (t->focus)
		gfx_rrect(t->x - 4, t->y - 4, TH_W + 8, TH_H + 8, 12, 0u, C_ACC, 2);
}

static void d_noph(const void *arg);

static void confirm_comp(void)
{
	static struct plate CF;

	if (!U.confirm)
		return;
	CF.title = U.confirm == 2u ? ui_str(S_DEL_ALL_CONFIRM) : (G.n && G.video[G.sel] ? ui_str(S_DEL_VID_CONFIRM) : ui_str(S_DEL_CONFIRM));
	CF.sub = ui_str(S_DEL_SUB);
	CF.kind = 2u;
	plate_layout(&CF, 190);
	gfx_comp(90, CF.x, CF.y, CF.w, CF.h, hs(hs(21u, CF.title), CF.sub), d_plate, &CF);
	sk_set(ui_str(S_CANCEL), "", "", "", "", "", ui_str(S_YES), "");
}

static void build_gal(void)
{
	uint32_t r, c, vis_first, nth = 0u;
	char *q;

	gfx_comp(40, 0, 0, 320, 480, 1u, d_page, 0);
	if (!G.n)
		gfx_comp(44, 0, 190, 320, 60, hs(5u, ui_str(S_NO_PHOTOS)), d_noph, 0);
	q = ui_put_dec(gal_meta_l, G.total);
	q = ui_put_s(q, " ");
	(void)ui_put_s(q, photo_word(G.total));
	{
		int32_t mb = store_free_mb();

		gal_meta_r[0] = '\0';
		if (mb >= 0) {
			q = mb >= 1024 ? ui_put_fixed(gal_meta_r, (mb * 10) / 1024, 1, 0) : ui_put_dec(gal_meta_r, (uint32_t)mb);
			q = ui_put_s(q, mb >= 1024 ? " ГБ " : " МБ ");
			(void)ui_put_s(q, ui_str(S_FREE));
		}
	}
	gfx_comp(41, 0, 0, 320, 44, hs(3u, ui_str(S_GALLERY)), d_h1, ui_str(S_GALLERY));
	gfx_comp(45, 0, 44, 320, 24, hs(hs(9u, gal_meta_l), gal_meta_r), d_gal_meta, 0);
	vis_first = G.top_row * 3u;
	for (r = 0u; r < 3u; r++) {
		for (c = 0u; c < 3u; c++) {
			uint32_t disp = vis_first + r * 3u + c;
			struct th *t = &TH[nth];
			int y = 76 + (int)r * 131, x = 12 + (int)c * 101;

			if (disp >= G.n || nth >= 9u)
				continue;
			t->x = x; t->y = y; t->disp = disp; t->slot = disp;
			t->state = G.tstate[disp];
			t->focus = (uint8_t)(disp == G.sel);
			t->pal = G.tpal[disp];
			t->video = G.video[disp];
			t->txt[0] = '\0';
			if (t->state == 1u && t->video) {
				(void)put_dur(t->txt, (uint32_t)G.tmax[disp]);
			} else if (t->state == 1u) {
				q = ui_put_t10(t->txt, G.tmax[disp], g_set.units, 1);
				(void)ui_put_s(q, "°");
			}
			if (y >= SOFT_Y)
				continue;
			gfx_comp((uint16_t)(200 + nth), x - 5, y - 5, TH_W + 10, (y + TH_H + 5 < SOFT_Y ? TH_H + 10 : SOFT_Y - y + 5),
			         hs(gfx_h(gfx_h(11u, t->state | (uint32_t)t->focus << 4 | (uint32_t)t->pal << 8 | cam.learn_seq << 16 | (uint32_t)t->video << 3), disp), t->txt), d_thumb, t);
			nth++;
		}
	}
	if (G.n)
		sk_set(ui_str(S_BACK), "", GI_LEFT, "", GI_RIGHT, "", ui_str(S_OPEN), ui_str(S_LONG_DELETE));
	else
		sk_set(ui_str(S_BACK), "", "", "", "", "", "", "");
	confirm_comp();
	comp_softkeys();
}

/* photo viewer */
static void d_noph(const void *arg)
{
	(void)arg;
	gfx_text_c(FONT_F15S, 160, 214, C_TEXT, ui_str(S_NO_PHOTOS));
	gfx_text_c(FONT_F12R, 160, 236, C_TEXT3, ui_str(S_NO_PHOTOS_SUB));
}

static void d_vimg(const void *arg)
{
	(void)arg;
	gfx_fill(0, 0, 320, IMG_H + 3, 0xFF000000u);
	gfx_idx(0, (int)THERM_Y, 320, IMG_H, 0, NORM, (int)RAW_W, (int)RAW_H, pal_lut[VW.pal], 1);
}

/* the player's controls: a play badge while paused, the time and a progress bar at the bottom of the picture */
static void d_vbadge(const void *arg)
{
	(void)arg;
	gfx_disc(160, 214, 30, 0x99000000u);
	gfx_tri(150, 198, 150, 230, 178, 214, 0xF2FFFFFFu);
}

static void d_vbar(const void *arg)
{
	char b[40], *q;
	uint32_t pos = vplay_pos_ms(), dur = vplay_dur_ms();
	int w = 296, fill = dur ? (int)(((uint64_t)pos * (uint32_t)w) / dur) : 0;

	(void)arg;
	gfx_rrect(8, 396, 304, 30, 15, 0xB30E1014u, C_HAIR, 1);
	q = put_dur(b, pos);
	q = ui_put_s(q, " / ");
	(void)put_dur(q, dur);
	gfx_text(FONT_F12S, 20, 415, C_TEXT, b);
	if (!vplay_playing())
		gfx_text_r(FONT_F12R, 300, 415, C_TEXT2, ui_str(S_PAUSED));
	gfx_fill(12, 424, w, 2, 0x40FFFFFFu);
	if (fill > 0)
		gfx_fill(12, 424, fill, 2, C_ACC);
}

static void d_vvideo(const void *arg)
{
	char b[48], *q;
	int w;

	(void)arg;
	gfx_fill(0, 0, 320, IMG_H + 3, 0xFF000000u);
	if (VW.prev)
		gfx_rgb565(0, 0, 320, (int)REC_H, 0, VPREV, (int)REC_W, (int)REC_H);       /* the first frame, as recorded */
	q = ui_put_s(b, ui_str(S_VIDEO));
	q = ui_put_s(q, " · ");
	q = put_dur(q, VW.vms);
	if (VW.vms) {
		q = ui_put_s(q, " · ");
		q = ui_put_fixed(q, (int32_t)(((uint64_t)VW.vframes * 10000u) / VW.vms), 1, 0);
		q = ui_put_s(q, " ");
		(void)ui_put_s(q, ui_str(S_FPS));
	}
	w = gfx_text_w(FONT_F13S, b) + 24;
	gfx_rrect(160 - w / 2, 258, w, 26, 13, 0xE60E1014u, C_HAIR, 1);
	gfx_text_c(FONT_F13S, 160, 276, C_TEXT, b);
}

static void d_vstatus(const void *arg)
{
	char b[40];
	char *q;
	int x = 18;

	(void)arg;
	gfx_rrect(8, 8, 304, 30, 15, VW.video ? 0xFF0E1014u : C_GLASS, C_HAIR, 1);   /* opaque over a video: its own recorded pill is under it */
	if (VW.video) {
		char d[12];
		uint32_t n, pad;

		q = ui_put_s(b, "VID_");
		(void)ui_put_dec(d, VW.num);
		for (n = 0; d[n]; n++)
			;
		for (pad = n; pad < 4u; pad++)
			*q++ = '0';
		q = ui_put_s(q, d);
		(void)ui_put_s(q, ".avi");
		x += gfx_text(FONT_F12S, x, 27, C_TEXT, b) + 8;
	} else {
		q = ui_put_s(b, "ir");
		q = ui_put_dec(q, VW.num);
		q = ui_put_s(q, ".bmp");
		x += gfx_text(FONT_F12S, x, 27, C_TEXT, b) + 8;
		x += gfx_text(FONT_F12R, x, 27, C_TEXT2, ui_str(S_PAL0 + VW.pal)) + 8;
	}
	q = ui_put_dec(b, G.sel + 1u);
	q = ui_put_s(q, " / ");
	(void)ui_put_dec(q, G.n);
	gfx_text_r(FONT_F12R, 302, 27, C_TEXT2, b);
}

static struct live_view VV;

static void viewer_load(void)
{
	int32_t t0, t1, t2;

	VW.ok = 0u;
	VW.num = gal_num(G.sel);
	VW.video = G.video[G.sel];
	if (VW.video) {                                       /* the player: frame 0 on the thermal layer, paused */
		struct rec_info vi;
		int have = rec_info(VW.num, &vi) == 0;

		VW.vms = VW.vframes = 0u;
		if (have) {
			VW.vms = vi.ms;
			VW.vframes = vi.frames;
		}
		VW.ok = vplay_open(VW.num) == 0;
		if (VW.ok && vplay_dur_ms())
			VW.vms = vplay_dur_ms();
		VW.prev = !VW.ok && have && vi.has_preview && rec_preview(VW.num, VPREV, REC_W * REC_H) == 0;   /* not playable: the stored first frame */
		U.vkey_ms = U.now;
		return;
	}
	vplay_close();
	if (store_photo_load(VW.num, &SH) != 0)
		return;
	norm_plane(&SH, NORM, &VW.mxx, &VW.mxy, &VW.mnx, &VW.mny, &t0, &t1, &t2);
	if (SH.meta_ok) {
		VW.mx = SH.max_x10; VW.mn = SH.min_x10; VW.ctr = SH.ctr_x10;
		VW.pal = SH.palette < 15u ? SH.palette : g_set.palette;
	} else {
		VW.mx = t0; VW.mn = t1; VW.ctr = t2;
		VW.pal = g_set.palette;
	}
	VW.ok = 1u;
}

static void build_view(void)
{
	char *q;
	uint32_t h;

	if (VW.video) {                                       /* a recording: played on the thermal layer, the UI layer only carries the controls */
		uint32_t pos = vplay_pos_ms() / 1000u, playing = (uint32_t)vplay_playing();

		if (!VW.ok) {
			gfx_comp(40, 0, 0, 320, IMG_H + 3, gfx_h(33u, VW.num), d_vvideo, 0);            /* unreadable: the stored first frame if any */
		} else {
			if (!playing || U.now - U.vkey_ms < 3000u)
				gfx_comp(41, 0, 0, 320, 44, gfx_h(gfx_h(34u, VW.num), G.sel << 8 | ui_lang() << 20), d_vstatus, 0);
			if (!playing)
				gfx_comp(42, 130, 184, 60, 60, 35u, d_vbadge, 0);
			uint32_t fill = vplay_dur_ms() ? (uint32_t)(((uint64_t)vplay_pos_ms() * 296u) / vplay_dur_ms()) : 0u;

			gfx_comp(43, 8, 396, 304, 32, gfx_h(gfx_h(gfx_h(36u, pos | playing << 24 | ui_lang() << 28), vplay_dur_ms()), fill), d_vbar, 0);
		}
		sk_set(ui_str(S_BACK), "", ui_str(S_M5S), "", ui_str(S_P5S), "", playing ? ui_str(S_PAUSE_V) : ui_str(S_PLAY), ui_str(S_LONG_DELETE));
		confirm_comp();
		comp_softkeys();
		return;
	}
	if (!VW.ok) {
		gfx_comp(40, 0, 0, 320, 480, 1u, d_page, 0);
		gfx_comp(44, 0, 190, 320, 60, 77u, d_noph, 0);
		VV.have = 0;
		sk_set(ui_str(S_BACK), "", GI_LEFT, "", GI_RIGHT, "", "", G.n ? ui_str(S_LONG_DELETE) : "");     /* an unreadable file can still be deleted */
		comp_softkeys();
		return;
	}
	VV.have = 1u; VV.cal = 0u; VV.pal = VW.pal; VV.alarm = 0u; VV.frozen = 0u;
	q = put_t(VV.big, VW.ctr, 1);
	(void)q;
	q = put_t(VV.hot, VW.mx, 1);
	(void)ui_put_s(q, "°");
	q = put_t(VV.cold, VW.mn, 1);
	(void)ui_put_s(q, "°");
	q = put_t(VV.smax, VW.mx, 0);
	(void)ui_put_s(q, "°");
	q = put_t(VV.smin, VW.mn, 0);
	(void)ui_put_s(q, "°");
	(void)ui_put_s(VV.cap, ui_str(S_CENTER));
	MH.x = VW.mxx; MH.y = VW.mxy + (int)THERM_Y; MH.col = C_HOT; MH.tcol = 0xFFFFD0CAu; (void)ui_put_s(MH.txt, VV.hot);
	MC.x = VW.mnx; MC.y = VW.mny + (int)THERM_Y; MC.col = C_COLD; MC.tcol = 0xFFCFEEFFu; (void)ui_put_s(MC.txt, VV.cold);
	marker_place(&MH);
	marker_place(&MC);
	gfx_comp(40, 0, 0, 320, IMG_H + 3, gfx_h(gfx_h(31u, VW.num), VW.pal | cam.learn_seq << 8), d_vimg, 0);
	gfx_comp(41, 0, 0, 320, 44, gfx_h(gfx_h(32u, VW.num), VW.pal | G.sel << 8 | ui_lang() << 20), d_vstatus, 0);
	h = hs(gfx_h(2u, (uint32_t)MC.x << 16 | (uint32_t)MC.y), MC.txt);
	gfx_comp(15, MC.bx, MC.by, MC.bw, MC.bh, gfx_h(h, VW.num | (uint32_t)MC.chx << 12), d_marker, &MC);
	h = hs(gfx_h(3u, (uint32_t)MH.x << 16 | (uint32_t)MH.y), MH.txt);
	gfx_comp(16, MH.bx, MH.by, MH.bw, MH.bh, gfx_h(h, VW.num | (uint32_t)MH.chx << 12), d_marker, &MH);
	h = hs(hs(gfx_h(5u, VV.pal | cam.learn_seq << 8), VV.smax), VV.smin);
	gfx_comp(17, 276, 92, 34, 250, h, d_scale, &VV);
	h = hs(hs(hs(gfx_h(9u, 1u), VV.big), VV.hot), VV.cold);
	gfx_comp(18, 10, 346, 300, 72, gfx_h(h, VW.num), d_readout, &VV);
	sk_set(ui_str(S_BACK), "", GI_LEFT, "", GI_RIGHT, "", ui_str(S_PALETTE), ui_str(S_LONG_DELETE));
	confirm_comp();
	comp_softkeys();
}

/* ---------------------------------------------------------------- DEBUG + BUTTON TEST */
#define DL_MAX 46
static char DL[DL_MAX][64];
static uint32_t dln, dbg_ms;

static void dl_add(const char *s)
{
	if (dln < DL_MAX)
		(void)ui_put_s(DL[dln++], s);
}

static void dl_kv(const char *k, uint32_t a, const char *k2, uint32_t b)
{
	char buf[44];
	char *p = ui_put_s(buf, k);

	p = ui_put_dec(p, a);
	if (k2) {
		p = ui_put_s(p, k2);
		(void)ui_put_dec(p, b);
	}
	dl_add(buf);
}

static void dl_ms(const char *k, uint32_t v)
{
	char buf[64];
	char *p = ui_put_s(ui_put_s(buf, k), ": ");

	if (v == 0xFFFFFFFFu) {
		(void)ui_put_s(p, "—");
	} else {
		p = ui_put_dec(p, v / 1000u);
		*p++ = '.';
		*p++ = (char)('0' + (v % 1000u) / 100u);
		*p++ = (char)('0' + (v % 100u) / 10u);
		*p++ = (char)('0' + v % 10u);
		*p++ = ' ';
		*p++ = 's';
		*p = '\0';
	}
	dl_add(buf);
}

static void debug_collect(void)
{
	static const char *const mname[MK_COUNT] = { "app start", "AT32 ready", "cam armed", "LCD ready", "1st strobe", "1st capture",
	                                             "1st frame", "script start", "script done", "SD ready", "settings" };
	char b[80];
	char *p;
	uint32_t i;
	const struct at32_state *a = at32_get_state();

	dln = 0u;
	if (AS.spl_ok) {
		p = ui_put_s(b, "SPL handshake ");
		p = ui_put_dec(p, AS.spl_hs_us / 1000u);
		p = ui_put_s(p, " ms, jump ");
		p = ui_put_dec(p, AS.spl_jump_us / 1000u);
		(void)ui_put_s(p, " ms");
		dl_add(b);
	} else {
		dl_add("SPL: FEL start");
	}
	for (i = 0u; i < MK_COUNT; i++)
		dl_ms(mname[i], cam.marks[i]);
	if (AS.spl_ok && cam.marks[MK_FIRST_FRAME] != 0xFFFFFFFFu)
		dl_ms("POWER-ON > IMAGE", cam.marks[MK_FIRST_FRAME] + AS.spl_jump_us / 1000u);
	for (i = 0u; i < cam.cmd_n && i < 24u; i++)
		b[i] = cam.cmd_result[i] == 1u ? 'o' : cam.cmd_result[i] == 2u ? 'n' : cam.cmd_result[i] == 3u ? 'X' : '.';
	b[i] = '\0';
	p = ui_put_s(DL[dln], "script ");
	(void)ui_put_s(p, b);
	dln++;
	dl_kv("boot state:", cam.boot_state, " attempt:", cam.boot_attempt);
	dl_kv("cmds ok:", cam.cmds_done, " fail:", cam.cmds_fail);
	dl_kv("gap ms:", cam.gap_ms, " recov:", cam.i2c_recov);
	dl_kv("fps:", cam.fps, " strobe Hz:", cam.strobe_hz);
	dl_kv("strobes:", cam.strobes, " captured:", cam.captured);
	dl_kv("shown:", cam.frames, " skipped:", cam.skipped);
	dl_kv("dma err:", cam.dma_err, " bad:", cam.bad_frames);
	dl_kv("capture us:", udiv32(cam.cap_ticks_last, 24u), " max:", udiv32(cam.cap_ticks_max, 24u));
	dl_kv("pe5 isr us:", udiv32(cam.pe5_isr_max, 24u), " vbl:", udiv32(cam.vbl_isr_max, 24u));
	dl_kv("strobe gap ms min:", cam.strobe_gap_min_ms, " max:", cam.strobe_gap_max_ms);
	dl_kv("defe runs:", cam.defe_runs, " err:", cam.defe_err);
	dl_kv("calib count:", cam.calib_count, " last ms:", cam.calib_stall_last_ms);
	dl_kv("stall max ms:", cam.calib_stall_max_ms, " since boot s:", cam.calib_last_ms / 1000u);
	dl_kv("interval ms:", cam.calib_interval_last_ms, " avg10:", cam.calib_avg10_ms);
	dl_kv("hdr diff words:", cam.hdr_diff_words, " at stall:", cam.hdr_stall_diff_n);
	{
		uint32_t irq, ovr, drp, err, pol, now = U.now;

		uart0_stats(&irq, &ovr, &drp, &err, &pol);
		dl_kv("uart irq:", irq, " overrun:", ovr);
		dl_kv("ring drops:", drp, " errors:", err);
		dl_kv("polled bytes:", pol, " frames:", a->rx_frames);
		dl_kv("bad checksum:", a->bad_checksums, " keys:", a->key_events);
		{
			uint32_t k, cnt = a->pwr_log_n < 8u ? a->pwr_log_n : 8u, line = 0u;
			char *q = b;

			q = ui_put_s(q, "pwr:");
			for (k = 0u; k < cnt; k++) {
				uint32_t idx = (a->pwr_log_n - cnt + k) & 7u, d = k ? a->pwr_log_ms[idx] - a->pwr_log_ms[(idx + 7u) & 7u] : 0u;

				if (d > 999u)
					d = 999u;
				*q++ = ' ';
				q = ui_put_hex(q, a->pwr_log_code[idx], 4);
				if (a->pwr_log_cnt[idx] > 1u) {
					*q++ = 'x';
					q = ui_put_dec(q, a->pwr_log_cnt[idx] > 999u ? 999u : a->pwr_log_cnt[idx]);
				}
				*q++ = '+';
				q = ui_put_dec(q, d);
				if (++line == 4u && k + 1u < cnt) {
					dl_add(b);
					q = ui_put_s(b, "    ");
					line = 0u;
				}
			}
			dl_add(b);
		}
		p = ui_put_s(b, "pwr hold ms:");
		p = ui_put_dec(p, a->pwr_since_ms && a->pwr_last_ms ? now - a->pwr_since_ms : 0u);
		p = ui_put_s(p, " last:0x");
		p = ui_put_hex(p, a->pwr_event, 4);
		p = ui_put_s(p, a->pwr_exempt ? " boot-hold" : "");
		dl_add(b);
	}
	p = ui_put_s(b, "AT32 S=");
	p = ui_put_hex(p, a->batt_raw, 2);
	p = ui_put_s(p, " BR=");
	if (a->boot_reason_valid)
		p = ui_put_hex(p, a->boot_reason, 4);
	else
		p = ui_put_s(p, "none");
	p = ui_put_s(p, " v=");
	(void)ui_put_hex(p, a->fw_version, 4);
	dl_add(b);
	p = ui_put_s(b, "ui frame us:");
	p = ui_put_dec(p, AS.ui_us);
	p = ui_put_s(p, " max:");
	(void)ui_put_dec(p, AS.ui_us_max);
	dl_add(b);
	{
		static const char *const path[3] = { "normal", "charge", "off" };
		static const char *const why[7] = { "?", "0x1998", "key", "no reason", "reason 0", "charger", "Power late" };
		const struct boot_info *bi = &AS_boot;

		p = ui_put_s(b, "Boot ");
		p = ui_put_hex(p, bi->first, 4);
		p = ui_put_s(p, "/");
		p = ui_put_hex(p, bi->pre, 4);
		p = ui_put_s(p, "/");
		p = ui_put_hex(p, bi->post, 4);
		p = ui_put_s(p, " n");
		p = ui_put_dec(p, bi->count);
		p = ui_put_s(p, " keys ");
		p = ui_put_dec(p, bi->keys);
		dl_add(b);
		p = ui_put_s(b, "  last key 0x");
		p = ui_put_hex(p, bi->last_key, 4);
		p = ui_put_s(p, " -> ");
		p = ui_put_s(p, path[bi->path < 3u ? bi->path : 0u]);
		p = ui_put_s(p, " (");
		p = ui_put_s(p, why[bi->why < 7u ? bi->why : 0u]);
		(void)ui_put_s(p, ")");
		dl_add(b);
	}
	{
		static const char *const ord[4] = { "UYVY", "YUYV", "VYUY", "YVYU" };
		uint32_t k;

		p = ui_put_s(b, "YUV vs DEFE: ");
		p = ui_put_s(p, cam.yuv_order < 4u ? ord[cam.yuv_order] : "-");
		for (k = 0; k < 4u; k++) {
			p = ui_put_s(p, k ? "/" : " err ");
			p = ui_put_dec(p, cam.yuv_err[k]);
		}
		p = ui_put_s(p, " learned 0x");
		(void)ui_put_hex(p, cam.learn_mask, 4);
		dl_add(b);
	}
	{
		uint32_t m = sd_mode();

		p = ui_put_s(b, "SD: ");
		p = ui_put_s(p, m & 1u ? "4-bit " : "1-bit ");
		p = ui_put_s(p, m & 2u ? "50 MHz " : "12 MHz ");
		p = ui_put_s(p, m & 4u ? "DMA" : "PIO");
		p = ui_put_s(p, " fallbacks:");
		(void)ui_put_dec(p, m >> 8);
		dl_add(b);
	}
}

static void d_lines(const void *arg)
{
	uint32_t i;

	(void)arg;
	gfx_fill(0, 0, 320, 480, C_BG);
	gfx_text(FONT_F15S, 12, 24, C_ACC, ui_str(S_DEBUG));
	for (i = 0u; i < dln; i++)
		gfx_text(FONT_F11R, 12, 40 + (int)i * 9, i < 13u ? C_TEXT : C_TEXT2, DL[i]);
}

static void build_debug(void)
{
	uint32_t i, h = 3u;

	if (U.now - dbg_ms >= 250u || !dln) {
		debug_collect();
		dbg_ms = U.now;
	}
	for (i = 0u; i < dln; i++)
		h = hs(h, DL[i]);
	gfx_comp(40, 0, 0, 320, 480, h, d_lines, 0);
	if (U.now < U.toast_until) {                             /* the dump's result */
		PT.title = U.toast_text;
		PT.sub = U.toast_kind == 1u ? U.toast_sub : ui_str(U.toast_sub_id);
		PT.kind = U.toast_kind == 1u ? 1u : 2u;
		plate_layout(&PT, 300);
		gfx_comp(20, PT.x, PT.y, PT.w, PT.h, hs(hs(13u, PT.title), PT.sub), d_toast, &PT);
	}
	sk_set(ui_str(S_BACK), "", "", "", "", "", ui_str(S_DUMP), "");
	comp_softkeys();
}

#define BT_N 9
/* the last key frames, runs of the same code collapsed: count, time of the first frame, gap to the entry before (the AT32's own
 * long / repeat timing can be read off here on the device: UI_KEYS.md) */
static struct { uint16_t code[BT_N]; uint16_t cnt[BT_N]; uint32_t t0[BT_N], t1[BT_N]; uint32_t n; } BT;

static const char *mask_name(uint32_t m)
{
	switch (m) {
	case 0x01u: return "UP";
	case 0x02u: return "DOWN";
	case 0x04u: return "OK";
	case 0x08u: return "BACK";
	case 0x10u: return "LEFT";
	case 0x20u: return "RIGHT";
	case 0x40u: return "POWER";
	default: return "?";
	}
}

static const char *ev_name(uint32_t e)
{
	switch (e) {
	case 0x01u: return "short";
	case 0x04u: return "long";
	case 0x06u: return "hold";
	case 0x10u: return "release";
	default: return "?";
	}
}

void ui_raw_key(uint16_t code)
{
	uint32_t i, now = timer_ms();

	if (BT.n && BT.code[0] == code && BT.cnt[0] < 9999u && ((code >> 8) == 0x06u || now - BT.t1[0] < 150u)) {   /* a run of hold frames */
		BT.cnt[0]++;
		BT.t1[0] = now;
		BT.n++;
		return;
	}
	for (i = BT_N - 1u; i > 0u; i--) {
		BT.code[i] = BT.code[i - 1u];
		BT.cnt[i] = BT.cnt[i - 1u];
		BT.t0[i] = BT.t0[i - 1u];
		BT.t1[i] = BT.t1[i - 1u];
	}
	BT.code[0] = code;
	BT.cnt[0] = 1u;
	BT.t0[0] = BT.t1[0] = now;
	BT.n++;
}

static void d_btest(const void *arg)
{
	char b[48];
	char *p;
	uint32_t i;

	(void)arg;
	gfx_fill(0, 0, 320, 480, C_BG);
	gfx_text(FONT_F22S, 16, 38, C_TEXT, ui_str(S_BTEST));
	gfx_text(FONT_F12R, 16, 62, C_TEXT3, "AT32 key frames (code = event<<8 | mask)");
	for (i = 0u; i < BT_N && i < BT.n; i++) {
		uint32_t c = BT.code[i];

		p = ui_put_s(b, "0x");
		p = ui_put_hex(p, c, 4);
		p = ui_put_s(p, "  ");
		p = ui_put_s(p, mask_name(c & 0xFFu));
		p = ui_put_s(p, " ");
		p = ui_put_s(p, ev_name(c >> 8));
		if (BT.cnt[i] > 1u) {                                 /* a run of frames: how many, over how long */
			p = ui_put_s(p, " x");
			p = ui_put_dec(p, BT.cnt[i]);
			p = ui_put_s(p, "/");
			p = ui_put_dec(p, BT.t1[i] - BT.t0[i]);
			p = ui_put_s(p, "ms");
		}
		gfx_text(FONT_F14R, 16, 90 + (int)i * 22, i ? C_TEXT2 : C_ACC, b);
		if (i + 1u < BT_N && i + 1u < BT.n) {                 /* gap since the end of the entry before */
			p = ui_put_s(b, "+");
			p = ui_put_dec(p, BT.t0[i] - BT.t1[i + 1u]);
			(void)ui_put_s(p, " ms");
			gfx_text_r(FONT_F12R, 304, 90 + (int)i * 22, C_TEXT3, b);
		}
	}
	gfx_text(FONT_F12S, 16, 310, C_TEXT, "keymap (ui_keymap)");
	for (i = 0u; i < 4u; i++) {
		p = ui_put_s(b, "cell ");
		p = ui_put_dec(p, i + 1u);
		p = ui_put_s(p, " = 0x");
		p = ui_put_hex(p, ui_keymap[i], 2);
		p = ui_put_s(p, " ");
		(void)ui_put_s(p, mask_name(ui_keymap[i]));
		gfx_text(FONT_F12R, 16, 330 + (int)i * 18, C_TEXT2, b);
	}
}

static void build_btest(void)
{
	uint32_t h = gfx_h(gfx_h(5u, BT.n), BT.t1[0]);

	gfx_comp(40, 0, 0, 320, 480, h, d_btest, 0);
	sk_set(ui_str(S_BACK), "", "", "", "", "", "", "");
	comp_softkeys();
}

/* ---------------------------------------------------------------- input */
static void viewer_open(void)
{
	U.scr = SC_VIEW;
	U.confirm = 0u;
	viewer_load();
	gfx_invalidate();
}

static void gal_reload(void)
{
	uint32_t i, keep = G.sel;
	int n = store_photo_list(G.nums, GAL_MAX, &G.total);

	G.n = n > 0 ? (uint32_t)n : 0u;
	gal_kinds();
	for (i = 0u; i < GAL_MAX; i++)
		G.tstate[i] = 0u;
	G.sel = keep < G.n ? keep : (G.n ? G.n - 1u : 0u);
	gal_fix_scroll();
}

static void confirm_key(uint32_t cell, uint32_t kind)
{
	if (kind != UK_SHORT)
		return;
	if (cell == 0u) {
		U.confirm = 0u;
	} else if (cell == 3u) {
		uint32_t which = U.confirm;

		U.confirm = 0u;
		if (which == 2u) {
			if (U.scr != SC_GAL && U.scr != SC_VIEW)
				cam_video_pause(1);
			if (!AS.batt_crit)
				(void)store_photo_delete_all();
			if (U.scr != SC_GAL && U.scr != SC_VIEW)
				cam_video_pause(0);
			if (U.scr == SC_GAL || U.scr == SC_VIEW) {
				U.scr = SC_GAL;
				gal_reload();
			}
		} else if (which == 1u && G.n) {
			vplay_close();                                         /* a video being viewed is open */
			if (!AS.batt_crit)
				(void)store_photo_delete(gal_num(G.sel));
			gal_reload();
			if (U.scr == SC_VIEW) {
				if (G.n)
					viewer_load();
				else
					U.scr = SC_GAL;
			}
		}
	}
	gfx_invalidate();
}

static uint32_t torch_ms;

static void live_key(uint32_t cell, uint32_t kind)
{
	switch (cell) {
	case 0u:
		if (kind == UK_SHORT) {
			if ((AS.usb_host && !AS.usb_active) || U.rec_n) {
				L.sel = 0u;                                           /* the first row is then "clear points" / "USB disk - open on the PC" */
				L.scroll = 0;
			}
			U.scr = SC_SET;
			gfx_invalidate();
		} else if (kind == UK_LONG && LV.have && U.rec_n < 4u) {      /* MENU long: record the centre temperature */
			U.rec[U.rec_n++] = LV.ctr;
		}
		break;
	case 1u:
		if (kind == UK_SHORT) {
			uint32_t n = 0u;

			if (U.now < U.toast_until && U.toast_kind == 1u) {
				U.toast_until = 0u;
				gal_open();
			} else if (!store_present()) {
				ui_toast_error(S_NO_CARD, S_SAVE_FAIL_SUB);
			} else {
				int sr = app_save_photo(&n);

				if (sr == 0)
					ui_toast_saved(n, g_set.photo_fmt);
				else if (sr == -3)
					ui_toast_error(S_LOW_BATT, S_LOW_BATT_SUB);
				else if (sr == -7)
					ui_toast_error(S_CARD_FAIL, S_CARD_FAIL_SUB);        /* E3: the volume is locked after a failed first-boot expand */
				else
					ui_toast_error(S_SAVE_FAIL, S_SAVE_FAIL_SUB);
			}
		} else if (kind == UK_LONG) {                                 /* MARK long: screen recording on / off (the points: Settings) */
			int r = app_rec_toggle();

			if (r == -1)
				ui_toast_error(S_NO_CARD, S_SAVE_FAIL_SUB);
			else if (r == -3)
				ui_toast_error(S_LOW_BATT, S_LOW_BATT_SUB);
			else if (r == -7)
				ui_toast_error(S_CARD_FAIL, S_CARD_FAIL_SUB);
			else if (r < 0)
				ui_toast_error(S_REC_FAIL, S_REC_FAIL_SUB);
		}
		break;
	case 2u:
		if (kind == UK_SHORT) {
			if (LV.alarm)
				AS.alarm_muted = 1u;
			else if (AS.usb_host && AS.usb_offer) {
				AS.usb_start_req = 1u;                                 /* the offered "USB disk" soft key */
				AS.usb_offer = 0u;
			}
			else
				cam_freeze(!cam.frozen);
		} else if (kind == UK_LONG && (U.now - torch_ms) >= 600u) {   /* HOLD long: the torch (the button carries a torch icon) */
			torch_ms = U.now;
			app_set_torch(!AS.torch);
		}
		break;
	default:
		if (kind == UK_SHORT) {
			U.pal_entry = g_set.palette;
			U.scr = SC_PAL;
			gfx_invalidate();
		} else if (kind == UK_LONG) {                                 /* SAVE long: next range */
			g_set.range = (uint8_t)((g_set.range + 1u) % 3u);
			app_settings_changed();
		}
		break;
	}
}

static void pal_key(uint32_t cell, uint32_t kind)
{
	if (cell == 0u && kind == UK_SHORT) {
		g_set.palette = (uint8_t)U.pal_entry;
		app_settings_changed();
		U.scr = SC_LIVE;
		gfx_invalidate();
	} else if (cell == 3u && kind == UK_SHORT) {
		U.scr = SC_LIVE;
		gfx_invalidate();
	} else if (cell == 1u) {
		g_set.palette = (uint8_t)(g_set.palette ? g_set.palette - 1u : 14u);
		app_settings_changed();
	} else if (cell == 2u) {
		g_set.palette = (uint8_t)((g_set.palette + 1u) % 15u);
		app_settings_changed();
	}
}

static void time_open(void);

static void set_activate(void)
{
	uint32_t ng, kind, id;
	const struct lgroup *sg = sgroups(&ng);

	id = list_row_id(sg, ng, (int32_t)L.sel, &kind);

	if (kind == RK_TOGGLE) {
		if (id == R_ALARM_EN)
			g_set.alarm_en = (uint8_t)!g_set.alarm_en;
		else if (id == R_USB)
			g_set.usb_off = (uint8_t)!g_set.usb_off;
		else
			g_set.sound = (uint8_t)!g_set.sound;
		app_settings_changed();
	} else if (id >= 1u && id <= E_FMT) {
		edit_open(id, SC_SET);
	} else if (id == R_GALLERY) {
		gal_open();
	} else if (id == R_DELALL) {
		U.confirm = 2u;
	} else if (id == R_USBGO) {
		AS.usb_start_req = 1u;                                         /* the USB screen replaces this one once the session starts */
		AS.usb_offer = 0u;
	} else if (id == R_CLEARPTS) {
		U.rec_n = 0u;                                                  /* the points are gone: back to the picture */
		L.sel = 0u;
		U.scr = SC_LIVE;
		gfx_invalidate();
	} else if (id == R_TIME) {
		time_open();
	} else if (id == R_ABOUT) {
		U.scr = SC_ABOUT;
		L.about_sel = 0;
		L.about_scroll = 0;
		gfx_invalidate();
	}
}

static void set_key(uint32_t cell, uint32_t kind)
{
	if (kind == UK_LONG) {
		if (cell == 0u)
			ui_open_debug();                                       /* hidden: long SAVE (back) on the settings list */
		return;
	}
	if (cell == 0u && kind == UK_SHORT) {
		app_save_settings_now();
		U.scr = SC_LIVE;
		gfx_invalidate();
	} else if (cell == 1u) {
		if (L.sel)
			L.sel--;
	} else if (cell == 2u) {
		L.sel++;
	} else if (cell == 3u && kind == UK_SHORT) {
		set_activate();
	}
}

static uint32_t dbg_from = SC_LIVE;

static void about_key(uint32_t cell, uint32_t kind)
{
	if (kind == UK_LONG)
		return;
	if (cell == 0u && kind == UK_SHORT) {
		U.scr = SC_SET;
		gfx_invalidate();
	} else if (cell == 1u) {
		if (L.about_sel)
			L.about_sel--;
	} else if (cell == 2u) {
		L.about_sel++;
	} else if (cell == 3u && kind == UK_SHORT) {
		uint32_t k, id = list_row_id(about_groups, 2u, L.about_sel, &k);

		dbg_from = SC_ABOUT;
		if (id == R_DEBUG) {
			U.scr = SC_DEBUG;
			gfx_invalidate();
		} else if (id == R_BTEST) {
			U.scr = SC_BTEST;
			gfx_invalidate();
		}
	}
}

static void gal_key(uint32_t cell, uint32_t kind)
{
	if (cell == 0u && kind == UK_SHORT) {
		U.scr = SC_SET;
		gfx_invalidate();
	} else if (cell == 1u && kind != UK_LONG) {
		if (G.sel) {
			G.sel--;
			gal_fix_scroll();
		}
	} else if (cell == 2u && kind != UK_LONG) {
		if (G.sel + 1u < G.n) {
			G.sel++;
			gal_fix_scroll();
		}
	} else if (cell == 3u && G.n) {
		if (kind == UK_SHORT)
			viewer_open();
		else if (kind == UK_LONG)
			U.confirm = 1u;
	}
}

static void view_key(uint32_t cell, uint32_t kind)
{
	if (VW.video && VW.ok && cell != 0u && kind != UK_LONG) {    /* the player: MENU play / pause, MARK / HOLD -/+ 5 s, side keys one frame */
		U.vkey_ms = U.now;
		if (cell == 3u && kind == UK_SHORT)
			vplay_toggle();
		else if ((cell == 1u || cell == 2u) && U.side)
			vplay_step(cell == 1u ? -1 : 1);
		else if (cell == 1u || cell == 2u)
			vplay_seek_ms(cell == 1u ? -5000 : 5000);
		return;
	}
	if (cell == 0u && kind == UK_SHORT) {
		vplay_close();
		U.scr = SC_GAL;
		gal_fix_scroll();
		gfx_invalidate();
	} else if (cell == 1u && kind != UK_LONG) {
		if (G.sel) {
			G.sel--;
			viewer_load();
		}
	} else if (cell == 2u && kind != UK_LONG) {
		if (G.sel + 1u < G.n) {
			G.sel++;
			viewer_load();
		}
	} else if (cell == 3u) {
		if (kind == UK_SHORT && VW.ok && !VW.video)
			VW.pal = (VW.pal + 1u) % 15u;
		else if (kind == UK_LONG)
			U.confirm = 1u;
	}
}

/* ---------------------------------------------------------------- USB disk screen */
static char usb_stat[40];

static void d_usb(const void *arg)
{
	(void)arg;
	gfx_fill(0, 0, 320, 480, C_BG);
	/* a memory card icon with a notched corner and data arrows */
	gfx_rrect(112, 80, 96, 124, 12, 0xFF1E2430u, C_BORDER_A, 2);
	gfx_tri(176, 80, 208, 112, 208, 80, C_BG);
	gfx_text_c(FONT_F22S, 152, 156, C_ACC, "SD");
	gfx_tri(60, 130, 90, 114, 90, 146, C_COLD);
	gfx_tri(260, 130, 230, 114, 230, 146, C_OK);
	gfx_text_c(FONT_F22S, 160, 262, C_TEXT, ui_str(S_USB_DISK));
	gfx_text_c(FONT_F14R, 160, 292, C_TEXT2, ui_str(S_USB_SUB));
	gfx_text_c(FONT_F12R, 160, 318, C_TEXT3, usb_stat);
	gfx_text_c(FONT_F12R, 160, 410, C_TEXT3, ui_str(S_USB_HINT));
}

static void build_usb(void)
{
	char *q = ui_put_s(usb_stat, GI_UP " ");

	q = ui_put_dec(q, AS.usb_blocks_r / 2u);
	q = ui_put_s(q, " KB     " GI_DOWN " ");
	q = ui_put_dec(q, AS.usb_blocks_w / 2u);
	(void)ui_put_s(q, " KB");
	gfx_comp(40, 0, 0, 320, 480, hs(gfx_h(9u, ui_lang()), usb_stat), d_usb, 0);
	sk_set(ui_str(S_USB_EXIT), "", "", "", "", "", "", "");
	comp_softkeys();
}

void ui_usb_enter(void)
{
	U.scr = SC_USB;
	U.confirm = 0u;
	gfx_invalidate();
}

void ui_usb_leave(void)
{
	U.scr = SC_LIVE;
	gfx_invalidate();
}

/* the two side buttons (stock palette - / +): palette on the live screen, otherwise exactly what MARK / HOLD do there
 * (- / + in editors and the palette sheet, previous / next in the gallery, up / down in lists) */
static void side_key(int dir, uint32_t kind)
{
	uint32_t c = dir < 0 ? 1u : 2u;

	U.side = 1u;
	switch (U.scr) {
	case SC_LIVE:
		g_set.palette = (uint8_t)(dir < 0 ? (g_set.palette ? g_set.palette - 1u : 14u) : (g_set.palette + 1u) % 15u);
		app_settings_changed();
		break;
	case SC_PAL: pal_key(c, kind); break;
	case SC_EDIT: edit_key(c, kind); break;
	case SC_TIME: time_key(c, kind); break;
	case SC_GAL: gal_key(c, kind); break;
	case SC_VIEW: view_key(c, kind); break;
	case SC_SET: set_key(c, kind); break;
	case SC_ABOUT: about_key(c, kind); break;
	default: break;
	}
	U.side = 0u;
}

/* ---------------------------------------------------------------- keys: ONE policy for every screen (UI_KEYS.md)
 * The AT32 reports per button 0x01 short, 0x04 long (once), 0x06 hold (repeated while the button is down) and 0x10 release. A button
 * on a screen is exactly one of: KM_TAP (short only), KM_LONG (short + one long action), KM_REP (short + accelerating auto-repeat) -
 * never long and repeat together, so holding a -/+ button can never also pick a preset and a long press never scrolls. The long
 * action / the first repeat fire on the AT32's 0x04 or after K_LONG_MS / K_REP_MS of hold frames, whatever comes first; a short
 * report that arrives after a long action or a repeat of the same press is dropped (nothing fires on the release of a long press). */
enum { KM_NONE = 0, KM_TAP, KM_LONG, KM_REP };
#define K_LONG_MS 600u
#define K_REP_MS  400u
#define K_GAP_MS  350u                                  /* no hold frame for this long: the button is up (a lost release frame) */

struct kst { uint8_t down, fired, mode, pad; uint32_t t0, last, next; };
static struct kst KS[6];
uint32_t ui_key_stats[4];                               /* actions handed to the screens: [UK_SHORT], [UK_LONG], [UK_REPEAT] (tests read it) */
uint32_t ui_probe[8];                                   /* tests/emu_keys.py: screen, confirm, editor zone, editor id, key modes, recorded points */

/* physical cell (0 MENU, 1 MARK, 2 HOLD, 3 SAVE, 4 side left, 5 side right) -> its kind on the current screen */
static uint32_t key_mode(uint32_t cell)
{
	if (cell > 5u)
		return KM_NONE;
	if (U.confirm)                                      /* MENU = yes, SAVE = cancel */
		return cell == 0u || cell == 3u ? KM_TAP : KM_NONE;
	switch (U.scr) {
	case SC_LIVE:                                       /* menu / points, photo / clear, pause / torch, palette / range; side: palette -/+ */
		return cell < 4u ? KM_LONG : KM_TAP;
	case SC_SET:                                        /* SAVE long = diagnostics (developer gesture, documented) */
		return cell == 3u ? KM_LONG : cell == 0u ? KM_TAP : KM_REP;
	case SC_PAL:
	case SC_ABOUT:
	case SC_TIME:
		return cell == 0u || cell == 3u ? KM_TAP : KM_REP;
	case SC_EDIT:                                       /* MENU long = value <-> preset list (only where there are presets) */
		return cell == 3u ? KM_TAP : cell == 0u ? (edit_presets() ? KM_LONG : KM_TAP) : KM_REP;
	case SC_GAL:
	case SC_VIEW:                                       /* MENU long = delete (asks first) */
		return cell == 0u ? KM_LONG : cell == 3u ? KM_TAP : KM_REP;
	case SC_DEBUG:                                      /* MENU: save the debug frame (app_debug_dump) */
		return cell == 3u || cell == 0u ? KM_TAP : KM_NONE;
	case SC_USB:
	case SC_BTEST:
		return cell == 3u ? KM_TAP : KM_NONE;
	default:
		return KM_NONE;
	}
}

static void key_action(uint32_t cell, uint32_t kind);

static void key_hold_step(uint32_t c, uint32_t now, int at32_long)
{
	struct kst *k = &KS[c];
	uint32_t held = now - k->t0;

	if (!k->fired) {
		if (k->mode == KM_REP) {
			if (at32_long || held >= K_REP_MS) {
				k->fired = 1u;
				k->next = now + 250u;
				U.rep_lvl = 0u;
				key_action(c, UK_REPEAT);
			}
		} else if (at32_long || held >= K_LONG_MS) {
			k->fired = 1u;                              /* KM_TAP / KM_NONE: the press is spent, its release does nothing */
			if (k->mode == KM_LONG)
				key_action(c, UK_LONG);
		}
	} else if (k->mode == KM_REP && (int32_t)(now - k->next) >= 0) {
		U.rep_lvl = held >= 3000u ? 2u : held >= 1500u ? 1u : 0u;      /* accelerating: 140 ms steps, after 1.5 s 60 ms, after 3 s big steps */
		k->next = now + (held >= 1500u ? 60u : 140u);
		key_action(c, UK_REPEAT);
	}
}

/* every AT32 key frame of a front / side button (app.c), ev = the high byte */
void ui_key_event(uint32_t cell, uint32_t ev, uint32_t now)
{
	struct kst *k;

	if (cell > 5u)
		return;
	k = &KS[cell];
	if (ev == 0x01u) {
		if (k->fired && (k->down || now - k->last < K_GAP_MS))
			return;                                     /* the short report of a press that already acted long / repeated */
		k->down = 0u;
		k->fired = 0u;
		if (key_mode(cell) != KM_NONE)
			key_action(cell, UK_SHORT);
		return;
	}
	if (ev == 0x10u) {
		if (k->down) {
			k->down = 0u;
			k->last = now;
		}
		return;
	}
	if (ev != 0x04u && ev != 0x06u)
		return;
	if (!k->down) {                                     /* a new press: its kind is fixed by the screen it started on */
		k->down = 1u;
		k->fired = 0u;
		k->t0 = now;
		k->mode = (uint8_t)key_mode(cell);
	}
	k->last = now;
	key_hold_step(cell, now, ev == 0x04u);
}

/* main loop: auto-repeat steps and the long threshold run on time, not on the AT32's frame rate */
void ui_key_tick(uint32_t now)
{
	uint32_t c;

	for (c = 0u; c < 6u; c++) {
		struct kst *k = &KS[c];

		if (!k->down)
			continue;
		if (now - k->last > K_GAP_MS) {
			k->down = 0u;                               /* no frames any more: released (a lost 0x10) */
			continue;
		}
		key_hold_step(c, now, 0);
	}
}

/* the first key after the screen was dark only wakes it: whatever that press does later is ignored */
void ui_key_swallow(uint32_t now)
{
	uint32_t c;

	for (c = 0u; c < 6u; c++) {
		KS[c].down = 1u;
		KS[c].fired = 1u;
		KS[c].mode = KM_NONE;
		KS[c].t0 = KS[c].last = now;
	}
}

static void key_action(uint32_t cell, uint32_t kind)
{
	if (cell > 5u)
		return;
	ui_key_stats[kind & 3u]++;
	if (kind != UK_REPEAT || U.rep_lvl == 0u)
		snd_play(SND_CLICK);
	U.latch_ms = 0u;                                    /* show the effect at once */
	U.last_ms = 0u;
	if (AS.usb_offer && !(U.scr == SC_LIVE && cell == 2u && kind == UK_SHORT))
		AS.usb_offer = 0u;                              /* any other key dismisses the "connected to a computer" plate */
	if (cell >= 4u) {                                   /* side buttons: 4 = left (-), 5 = right (+) */
		if (!U.confirm)
			side_key(cell == 5u ? 1 : -1, kind);
		return;
	}
	if (U.scr != SC_LIVE && cell != 1u && cell != 2u)
		cell = 3u - cell;                               /* MENU / SAVE are mirrored against the handlers' (back ... select) order */
	if (U.confirm) {
		confirm_key(cell, kind);
		return;
	}
	switch (U.scr) {
	case SC_LIVE: live_key(cell, kind); break;
	case SC_PAL: pal_key(cell, kind); break;
	case SC_SET: set_key(cell, kind); break;
	case SC_ABOUT: about_key(cell, kind); break;
	case SC_EDIT: edit_key(cell, kind); break;
	case SC_TIME: time_key(cell, kind); break;
	case SC_USB:
		if (cell == 0u && kind == UK_SHORT)
			AS.usb_exit_req = 1u;
		break;
	case SC_GAL: gal_key(cell, kind); break;
	case SC_VIEW: view_key(cell, kind); break;
	default:
		if (cell == 0u && kind == UK_SHORT) {
			U.scr = dbg_from == SC_ABOUT ? SC_ABOUT : SC_LIVE;
			gfx_invalidate();
		} else if (cell == 3u && kind == UK_SHORT && U.scr == SC_DEBUG) {
			uint32_t n = 0u;

			if (app_debug_dump(&n) == 0) {                     /* the toast names the file */
				char *q = ui_put_s(U.toast_text, "DBG_");

				*q++ = (char)('0' + n / 1000u); *q++ = (char)('0' + (n / 100u) % 10u);
				*q++ = (char)('0' + (n / 10u) % 10u); *q++ = (char)('0' + n % 10u);
				(void)ui_put_s(q, ".BIN");
				U.toast_sub[0] = '\0';
				(void)ui_put_s(U.toast_sub, ui_str(S_DUMP_SUB));
				U.toast_kind = 1u;
				U.toast_until = timer_ms() + 3000u;
			} else {
				ui_toast_error(S_SAVE_FAIL, S_SAVE_FAIL_SUB);
			}
			gfx_invalidate();
		}
		break;
	}
}

void ui_open_debug(void)
{
	dbg_from = U.scr == SC_ABOUT ? SC_ABOUT : SC_LIVE;
	U.scr = SC_DEBUG;
	U.confirm = 0u;
	dln = 0u;
	gfx_invalidate();
}

void ui_open_btest(void)
{
	dbg_from = U.scr == SC_ABOUT ? SC_ABOUT : SC_LIVE;
	U.scr = SC_BTEST;
	U.confirm = 0u;
	gfx_invalidate();
}

void ui_toast_saved(uint32_t num, uint32_t fmt)
{
	char t[96], d[12];
	char *q = ui_put_sn(t, sizeof(t), ui_str(S_SAVED));
	uint32_t n, pad;

	q = ui_put_sn(q, (uint32_t)(sizeof(t) - (uint32_t)(q - t)), fmt ? " ir" : " IR_");
	if ((uint32_t)(q - t) + 24u < sizeof(t)) {
		(void)ui_put_dec(d, num);
		for (n = 0; d[n]; n++)
			;
		if (!fmt)
			for (pad = n; pad < 4u; pad++)
				*q++ = '0';
		q = ui_put_s(q, d);
		(void)ui_put_s(q, fmt ? ".bmp" : ".jpg");
	}
	(void)ui_put_sn(U.toast_text, sizeof(U.toast_text), t);
	U.toast_sub[0] = '\0';
	U.toast_kind = 1u;
	U.toast_until = timer_ms() + 2000u;
}

/* a recording ended (why = enum rec_stop; 0 = repaired at start-up after a power loss): what happened, file name, duration, rate */
void ui_rec_ended(uint32_t why)
{
	const struct rec_status *st = rec_status();
	char d[12], *q;
	uint32_t n, pad, s = st->last_ms / 1000u, fps10;

	if (why == RS_BATTERY || why == RS_CARD_FULL || why == RS_CARD_ERROR) {
		ui_toast_error(why == RS_BATTERY ? S_REC_STOP_BATT : why == RS_CARD_FULL ? S_REC_STOP_FULL : S_REC_STOP_ERR, S_VID_SAVED);
		return;
	}
	if (why && !st->last_frames)
		return;                                                    /* stopped before the first frame: nothing was kept */
	(void)ui_put_sn(U.toast_text, sizeof(U.toast_text), ui_str(why ? S_VID_SAVED : S_VID_RECOVERED));
	q = ui_put_s(U.toast_sub, "VID_");
	(void)ui_put_dec(d, st->last_num);
	for (n = 0; d[n]; n++)
		;
	for (pad = n; pad < 4u; pad++)
		*q++ = '0';
	q = ui_put_s(q, d);
	q = ui_put_s(q, ".avi · ");
	q = ui_put_dec(q, s / 60u);
	*q++ = ':';
	*q++ = (char)('0' + (s % 60u) / 10u);
	*q++ = (char)('0' + s % 10u);
	if (st->last_ms) {
		fps10 = (uint32_t)(((uint64_t)st->last_frames * 10000u) / st->last_ms);
		q = ui_put_s(q, " · ");
		q = ui_put_fixed(q, (int32_t)fps10, 1, 0);
		q = ui_put_s(q, " ");
		(void)ui_put_s(q, ui_str(S_FPS));
	}
	if (!why)
		(void)ui_put_sn(U.toast_sub, sizeof(U.toast_sub), ui_str(S_VID_RECOVERED_SUB));
	U.toast_kind = 1u;
	U.toast_until = timer_ms() + 3000u;
}

void ui_toast_error(uint32_t title_id, uint32_t sub_id)
{
	(void)ui_put_sn(U.toast_text, sizeof(U.toast_text), ui_str(title_id));
	U.toast_kind = 2u;
	U.toast_sub_id = sub_id;
	U.toast_until = timer_ms() + 2500u;
}

int ui_pauses_video(void)
{
	return U.scr == SC_GAL || U.scr == SC_VIEW;
}

void ui_wake(void)
{
	U.last_ms = 0u;
}

/* the charge-only start: a big battery (level in fifths; while charging the segments above the level fill one after the other),
 * the level in %, the start hint. Redrawn every 500 ms by app.c (phase = the animation step) */
static struct { uint32_t level, charging, phase; char title[64]; } CH;

static void d_charge(const void *arg)
{
	int i, x = 110, y = 120, w = 100, h = 170, seg = (h - 16) / 5, lit;

	(void)arg;
	gfx_fill(0, 0, 320, 480, C_BG);
	gfx_rrect(x + w / 2 - 18, y - 12, 36, 14, 4, C_TEXT2, 0u, 0);                  /* the battery's cap */
	gfx_rrect(x, y, w, h, 14, 0u, C_TEXT2, 3);
	lit = (int)CH.level;
	if (CH.charging && lit < 5)
		lit += (int)(CH.phase % (uint32_t)(6 - lit));                            /* the animation: fill up to full, then again */
	for (i = 0; i < 5; i++) {
		uint32_t col = i < (int)CH.level ? (CH.charging ? C_COLD : (CH.level <= 1u ? C_HOT : C_OK)) : (i < lit ? 0x8058C4FFu : 0xFF1D2026u);

		gfx_rrect(x + 8, y + h - 8 - (i + 1) * seg + 3, w - 16, seg - 6, 6, col, 0u, 0);
	}
	gfx_text_c(FONT_F22S, 160, 340, C_TEXT, CH.title);
	gfx_text_c(FONT_F14R, 160, 372, C_TEXT2, ui_str(S_CHARGE_HINT));
}

void ui_charge_screen(uint32_t level, int charging, uint32_t phase)
{
	char *q;

	CH.level = level > 5u ? 5u : level;
	CH.charging = (uint32_t)charging;
	CH.phase = phase;
	q = ui_put_sn(CH.title, sizeof(CH.title), ui_str(charging ? S_CHARGING_T : S_BATTERY));
	if ((uint32_t)(q - CH.title) + 12u < sizeof(CH.title)) {
		q = ui_put_s(q, " · ");
		q = ui_put_dec(q, CH.level * 20u);
		(void)ui_put_s(q, " %");
	}
	gfx_begin();
	gfx_comp(1, 0, 0, 320, 480, gfx_h(gfx_h(hs(1u, CH.title), CH.level | CH.charging << 4), charging ? phase : 0u), d_charge, 0);
	gfx_flush();
}

void ui_card_prep_screen(uint32_t secs)
{
	static struct plate P;
	static char sub[64];
	char *q = ui_put_sn(sub, sizeof(sub), ui_str(S_PREP_WARN));

	if ((uint32_t)(q - sub) + 16u < sizeof(sub)) {
		q = ui_put_s(q, " · ");
		q = ui_put_dec(q, secs);
		q = ui_put_s(q, " ");
		(void)ui_put_s(q, ui_str(S_SEC));
	}
	P.title = ui_str(S_PREPCARD);
	P.sub = sub;
	P.kind = 3u;
	plate_layout(&P, 214);
	gfx_begin();
	gfx_comp(1, 0, 0, 320, 480, 1u, d_page, 0);
	gfx_comp(2, P.x, P.y, P.w, P.h, 2u, d_plate, &P);
	gfx_flush();
}

void ui_power_off_screen(void)
{
	static struct plate P;

	P.title = ui_str(S_POWEROFF);
	P.sub = 0;
	P.kind = 3u;
	plate_layout(&P, 214);
	gfx_begin();
	gfx_comp(1, 0, 0, 320, 480, 1u, d_page, 0);
	gfx_comp(2, P.x, P.y, P.w, P.h, 2u, d_plate, &P);
	gfx_flush();
}

void ui_init(void)
{
	uint32_t i;

	pal_build();
	gfx_init(fb_ui_front_addr());
	U.scr = SC_LIVE;
	for (i = 0u; i < sizeof(LV); i++)
		((uint8_t *)&LV)[i] = 0u;
}

static void gal_service(void)
{
	uint32_t r, c, vis = G.top_row * 3u;

	for (r = 0u; r < 3u; r++) {
		for (c = 0u; c < 3u; c++) {
			uint32_t d = vis + r * 3u + c;

			if (d < G.n && !G.tstate[d] && (76 + (int)r * 131) < SOFT_Y) {
				thumb_make(d, d);                  /* one per frame: bounded */
				return;
			}
		}
	}
}

int ui_frame(uint32_t now)
{
	if (now - U.last_ms < 40u)
		return 0;
	if (cam.learn_seq != pal_seq_seen) {                /* a palette ramp was learned / loaded: rebuild the LUTs, redraw everything that shows colours */
		pal_seq_seen = cam.learn_seq;
		pal_build();
		gfx_invalidate();
	}
	U.last_ms = now;
	U.now = now;
	ui_probe[0] = U.scr;
	ui_probe[1] = U.confirm;
	ui_probe[2] = E.zone;
	ui_probe[3] = E.id;
	ui_probe[5] = U.rec_n;
	ui_probe[6] = rec_status()->on;
	ui_probe[4] = key_mode(0u) | key_mode(1u) << 4 | key_mode(2u) << 8 | key_mode(3u) << 12 | key_mode(4u) << 16 | key_mode(5u) << 20;
	gfx_begin();
	switch (U.scr) {
	case SC_LIVE:
		if (now - U.latch_ms >= 120u) {
			U.latch_ms = now;
			live_latch();
		}
		build_live();
		break;
	case SC_PAL:
		if (now - U.latch_ms >= 120u) {
			U.latch_ms = now;
			live_latch();
		}
		build_pal();
		break;
	case SC_SET: build_settings(); break;
	case SC_ABOUT: build_about(); break;
	case SC_EDIT: build_edit(); break;
	case SC_TIME: build_time(); break;
	case SC_USB: build_usb(); break;
	case SC_GAL: build_gal(); break;
	case SC_VIEW: build_view(); break;
	case SC_DEBUG: build_debug(); break;
	default: build_btest(); break;
	}
	gfx_flush();
	if (U.scr == SC_GAL)
		gal_service();
	return 1;
}
