/* Screen recording -> 0:/DCIM/ET15C/VID_<NNNN>.avi (MJPEG in RIFF AVI 1.0, idx1 index, no OpenDML).
 *
 * Frames. What the screen shows, rows 0..427 (the thermal layer at rows 1..427 under the alpha-blended UI layer: status pill, spots,
 * scale, readout, toasts; the soft-key bar below is left out), composed straight into YCbCr 4:2:0 planes in one pass right after a
 * new thermal frame (so a frame is one thermal picture), then JPEG-encoded (mjpeg.c, quality REC_QUALITY) two MCU rows at a time
 * with ~3 ms of CPU per main-loop pass: the live picture comes from the VBlank interrupt and is never held up, the UI keeps
 * drawing; a capture slot that finds the encoder busy is dropped (rec_status().dropped), never a live frame. The capture rate
 * adapts to the encoder (interval = 1.2 x the measured CPU time per frame, 25 fps at most), slots are on a fixed grid, and the
 * header carries the achieved average rate: frames / (time of the last frame - time of the first + one interval).
 *
 * File layout (offsets fixed):
 *   0      RIFF <size> AVI
 *   12     LIST <192> hdrl: avih (56), LIST strl: strh (56, vids / MJPG), strf (BITMAPINFOHEADER 320 x 428, MJPG)
 *   212    JUNK: "ET15PREV" w h 565 0, the first frame as RGB565 (gallery / viewer), padding
 *   MOVI_LIST = MOVI_DATA - 12: LIST <size> movi, then 00dc chunks from MOVI_DATA (512-aligned)
 *   after the last chunk: idx1 (00dc, AVIIF_KEYFRAME, offset from the "movi" fourcc, size) - written when the recording ends
 * avih dwReserved holds "ET15", 1 while open / 0 when finalised, MOVI_DATA, the duration in ms.
 *
 * Power loss. The byte stream is buffered (REC_WB) and goes to the card in 512-byte aligned pieces (DMA, 64 KiB at a time). Every
 * 2 s the recording is made consistent on the card: everything buffered is written, the header (frame count, rate, RIFF and movi
 * sizes, without AVIF_HASINDEX) is patched, the new index entries are appended to the journal VID_<NNNN>.TMP and both files are
 * f_sync'ed. The settings block remembers the open number (settings.rec_open). So after a power loss the card holds a valid AVI
 * WITHOUT idx1 up to the last sync (at most ~2 s lost): ffmpeg / ffprobe read it as is, VLC offers to build the index (or plays it
 * when the AVI index option is "fix when necessary"), Windows players may refuse it. The next start repairs it (rec_recover): the
 * journal (or, without one, a scan of the chunks) gives the index, chunks past the synced size are cut off, idx1 and the final
 * header are written, the journal is removed.
 *
 * Limits: a file ends at 1 GiB (or 131072 frames) and the recording continues in the next file; it stops when the card is nearly
 * full (8 MiB left), on a write error, low battery, a USB session, power-off, screen off and the gallery (app.c). */
#include "rec.h"
#include "soc.h"
#include "fb.h"
#include "mmu.h"
#include "timer.h"
#include "wdt.h"
#include "cam.h"
#include "store.h"
#include "settings.h"
#include "mjpeg.h"
#include "gfx.h"
#include "ff.h"

#define REC_QUALITY 75u
#define REC_HP 432u                                       /* MCU-padded rows */
#define PREV_OFF 236u
#define PREV_BYTES (REC_W * REC_H * 2u)
#define MOVI_DATA ((PREV_OFF + PREV_BYTES + 12u + 511u) & ~511u)
#define MOVI_LIST (MOVI_DATA - 12u)
#define AVIH 32u                                          /* data of the avih chunk */
#define STRH 108u
#define STRF 172u
volatile uint32_t rec_split_bytes = 0x40000000u;          /* 1 GiB per file (a variable: the tests shrink it) */
#define IDX_MAX (REC_IDX_CAP / 16u)
#define SYNC_MS 2000u
#define FLUSH_BYTES 0x10000u
#define SLICE_US 3000u
#define MAX_FPS 25u                                       /* the thermal module's rate; the encoder speed decides below that */
#define FREE_MARGIN_MB 8u

static uint8_t *const WB = (uint8_t *)(uintptr_t)REC_WB_ADDR;
static uint8_t *const JB = (uint8_t *)(uintptr_t)REC_JPG_ADDR;
static uint32_t *const IX = (uint32_t *)(uintptr_t)REC_IDX_ADDR;
static uint8_t *const PY = (uint8_t *)(uintptr_t)REC_Y_ADDR;
static uint8_t *const PCB = (uint8_t *)(uintptr_t)REC_CB_ADDR;
static uint8_t *const PCR = (uint8_t *)(uintptr_t)REC_CR_ADDR;

enum { ST_WAIT, ST_ENC };

static struct {
	FIL f, j;
	uint32_t jok, st;
	uint32_t wb_base, wb_n;                               /* WB[0] is file offset wb_base */
	uint32_t hdr_on_card;                                 /* the header sectors were written: patch the copies below */
	uint32_t t_first, t_last, interval, next_due, cap_ms, seen_frames, enc_us;
	uint32_t t_session, session_frames;                    /* the whole recording, across split files (the REC timer) */
	uint32_t idx_n, idx_synced, max_chunk, sync_ms, free_left;
	struct mj mj;
	struct rec_status s;
} R;
static uint8_t hdr0[512] __attribute__((aligned(32)));    /* sector 0 of the file (RIFF, avih, strh, strf, start of the preview) */
static uint8_t hdrm[512] __attribute__((aligned(32)));    /* the sector that ends with "LIST <size> movi" */

static void w32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static void w16(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}

static uint32_t r32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void fourcc(uint8_t *p, const char *s)
{
	p[0] = (uint8_t)s[0]; p[1] = (uint8_t)s[1]; p[2] = (uint8_t)s[2]; p[3] = (uint8_t)s[3];
}

static void zero(uint8_t *p, uint32_t n)
{
	uint32_t i;

	for (i = 0; i < n; i++)
		p[i] = 0u;
}

static void copy(uint8_t *d, const uint8_t *s, uint32_t n)
{
	uint32_t i;

	if (!(((uint32_t)(uintptr_t)d | (uint32_t)(uintptr_t)s | n) & 3u)) {
		uint32_t *dw = (uint32_t *)(void *)d;
		const uint32_t *sw = (const uint32_t *)(const void *)s;

		for (i = 0; i < n / 4u; i++)
			dw[i] = sw[i];
		return;
	}
	for (i = 0; i < n; i++)
		d[i] = s[i];
}

static void move_down(uint8_t *d, const uint8_t *s, uint32_t n)                 /* d < s */
{
	uint32_t i;

	for (i = 0; i < n; i++)
		d[i] = s[i];
}

/* ---------------------------------------------------------------- header */
static void hdr_static(uint8_t *h)
{
	zero(h, MOVI_DATA);
	fourcc(h, "RIFF"); fourcc(h + 8, "AVI ");
	fourcc(h + 12, "LIST"); w32(h + 16, 192u); fourcc(h + 20, "hdrl");
	fourcc(h + 24, "avih"); w32(h + 28, 56u);
	w32(h + AVIH + 24, 1u);                                /* streams */
	w32(h + AVIH + 32, REC_W);
	w32(h + AVIH + 36, REC_H);
	fourcc(h + AVIH + 40, "ET15");
	w32(h + AVIH + 48, MOVI_DATA);
	fourcc(h + 88, "LIST"); w32(h + 92, 116u); fourcc(h + 96, "strl");
	fourcc(h + 100, "strh"); w32(h + 104, 56u);
	fourcc(h + STRH, "vids"); fourcc(h + STRH + 4, "MJPG");
	w32(h + STRH + 40, 0xFFFFFFFFu);                       /* quality: default */
	w16(h + STRH + 52, REC_W); w16(h + STRH + 54, REC_H);  /* rcFrame right / bottom */
	fourcc(h + 164, "strf"); w32(h + 168, 40u);
	w32(h + STRF, 40u); w32(h + STRF + 4, REC_W); w32(h + STRF + 8, REC_H);
	w16(h + STRF + 12, 1u); w16(h + STRF + 14, 24u);
	fourcc(h + STRF + 16, "MJPG"); w32(h + STRF + 20, REC_W * REC_H * 3u);
	fourcc(h + 212, "JUNK"); w32(h + 216, MOVI_LIST - 220u);
	h[220] = 'E'; h[221] = 'T'; h[222] = '1'; h[223] = '5'; h[224] = 'P'; h[225] = 'R'; h[226] = 'E'; h[227] = 'V';
	w16(h + 228, REC_W); w16(h + 230, REC_H); w16(h + 232, 565u);
	fourcc(h + MOVI_LIST, "LIST"); fourcc(h + MOVI_LIST + 8, "movi");
}

/* the fields that change: s0 = file sector 0, sm = the sector MOVI_DATA - 512 */
static void hdr_fill(uint8_t *s0, uint8_t *sm, uint32_t movi_end, uint32_t file_size, uint32_t frames, uint32_t ms, int final)
{
	uint32_t us = frames ? (uint32_t)(((uint64_t)ms * 1000u) / frames) : 66666u;

	w32(s0 + 4, file_size - 8u);
	w32(s0 + AVIH + 0, us);
	w32(s0 + AVIH + 4, ms ? (uint32_t)(((uint64_t)(movi_end - MOVI_DATA) * 1000u) / ms) : 0u);
	w32(s0 + AVIH + 12, final ? 0x10u : 0u);                /* AVIF_HASINDEX once idx1 exists */
	w32(s0 + AVIH + 16, frames);
	w32(s0 + AVIH + 28, R.max_chunk + 8u);
	w32(s0 + AVIH + 44, final ? 0u : 1u);
	w32(s0 + AVIH + 52, ms);
	w32(s0 + STRH + 20, ms ? ms : 1u);                     /* dwScale / dwRate = frames per ms * 1000 */
	w32(s0 + STRH + 24, frames ? frames * 1000u : 15u);
	w32(s0 + STRH + 32, frames);
	w32(s0 + STRH + 36, R.max_chunk + 8u);
	w32(sm + 512u - 12u + 4u, movi_end - MOVI_LIST - 8u);
}

/* ---------------------------------------------------------------- writing */
static int file_at(uint32_t pos)
{
	return f_tell(&R.f) == pos || f_lseek(&R.f, pos) == FR_OK ? 0 : -1;
}

static int fwr(const uint8_t *p, uint32_t n)
{
	UINT bw;

	if (f_write(&R.f, p, n, &bw) != FR_OK)
		return -1;
	return bw == n ? 0 : -2;                                    /* short write: the volume is full */
}

/* the buffered stream to the card: all = also the partial last sector (which stays buffered and is rewritten whole next time) */
static int wb_flush(int all)
{
	uint32_t k = all ? R.wb_n : (R.wb_n & ~511u), tail;
	int r;

	if (!k)
		return 0;
	if (R.wb_base == 0u && !R.hdr_on_card) {
		copy(hdr0, WB, 512u);
		copy(hdrm, WB + MOVI_DATA - 512u, 512u);
		R.hdr_on_card = 1u;
	}
	if (file_at(R.wb_base) != 0)
		return -1;
	r = fwr(WB, k);
	if (r)
		return r;
	tail = all ? (R.wb_n & 511u) : 0u;
	k -= tail;                                                  /* (all) the partial sector stays at the front */
	move_down(WB, WB + k, R.wb_n - k);
	R.wb_base += k;
	R.wb_n -= k;
	return 0;
}

static uint32_t rec_ms(void)
{
	return R.s.frames ? R.t_last - R.t_first + R.interval : 0u;
}

/* make the card consistent: stream, header (no index yet), journal; then f_sync both files */
static int sync_now(void)
{
	uint32_t end = R.wb_base + R.wb_n;
	int r = wb_flush(1);
	UINT bw;

	if (r)
		return r;
	hdr_fill(hdr0, hdrm, end, end, R.s.frames, rec_ms(), 0);
	if (file_at(0u) != 0 || fwr(hdr0, 512u) != 0 || file_at(MOVI_DATA - 512u) != 0 || fwr(hdrm, 512u) != 0)
		return -1;
	if (R.jok && R.idx_n > R.idx_synced) {
		uint32_t n = (R.idx_n - R.idx_synced) * 16u;

		if (f_write(&R.j, (const uint8_t *)(IX + R.idx_synced * 4u), n, &bw) != FR_OK || bw != n)
			R.jok = 0u;                                         /* without a journal the repair scans the chunks */
		else
			R.idx_synced = R.idx_n;
		if (R.jok)
			(void)f_sync(&R.j);
	}
	if (f_sync(&R.f) != FR_OK)
		return -1;
	R.s.bytes = end;
	return 0;
}

static void set_open(uint32_t num)
{
	g_set.rec_open[0] = (uint8_t)num; g_set.rec_open[1] = (uint8_t)(num >> 8);
	g_set.rec_open[2] = (uint8_t)(num >> 16); g_set.rec_open[3] = (uint8_t)(num >> 24);
	(void)store_settings_save(&g_set);
}

/* idx1 after the last chunk, the final header; closes the files */
static int finalize(void)
{
	uint32_t end = R.wb_base + R.wb_n, ib = R.idx_n * 16u, size;
	uint8_t h[8] __attribute__((aligned(4)));
	int r;

	r = wb_flush(1);
	if (!r && file_at(end) != 0)
		r = -1;
	fourcc(h, "idx1");
	w32(h + 4, ib);
	if (!r)
		r = fwr(h, 8u);
	if (!r && ib)
		r = fwr((const uint8_t *)IX, ib);
	size = end + 8u + ib;
	if (!r) {
		hdr_fill(hdr0, hdrm, end, size, R.s.frames, rec_ms(), 1);
		if (file_at(0u) != 0 || fwr(hdr0, 512u) != 0 || file_at(MOVI_DATA - 512u) != 0 || fwr(hdrm, 512u) != 0)
			r = -1;
	}
	if (f_close(&R.f) != FR_OK && !r)
		r = -1;
	if (R.jok || R.idx_synced)
		(void)f_close(&R.j);
	if (!r)
		store_video_tmp_remove(R.s.num);
	R.s.bytes = size;
	return r;
}

/* ---------------------------------------------------------------- the frame: compose + convert in one pass */
static inline uint32_t blend(uint32_t u, uint32_t t)
{
	uint32_t a = u >> 24, rb, g;

	if (!a)
		return t;
	if (a == 255u)
		return u;
	a += a >> 7;                                                /* 0..256 */
	rb = (((u & 0xFF00FFu) * a + (t & 0xFF00FFu) * (256u - a)) >> 8) & 0xFF00FFu;
	g = (((u & 0xFF00u) * a + (t & 0xFF00u) * (256u - a)) >> 8) & 0xFF00u;
	return rb | g;
}

static inline uint16_t rgb565(uint32_t p)
{
	return (uint16_t)(((p >> 8) & 0xF800u) | ((p >> 5) & 0x07E0u) | ((p >> 3) & 0x001Fu));
}

static const uint32_t zero_row[THERM_W];                 /* "no thermal layer" (screen row 0): black under the UI */

/* MCUs (16 x 16) that a UI component touches (gfx_rects): only there the UI layer is read and blended; bit mx of ovl[my] */
static uint32_t ovl[REC_HP / 16u];
static struct rect ovr[GFX_MAXC];

static void overlay_mask(void)
{
	int n = gfx_rects(ovr, GFX_MAXC), i;
	uint32_t my;

	for (my = 0; my < REC_HP / 16u; my++)
		ovl[my] = n < 0 ? 0xFFFFFu : 0u;                         /* more components than expected: blend everywhere */
	for (i = 0; i < n; i++) {
		int x0 = ovr[i].x, y0 = ovr[i].y, x1 = x0 + ovr[i].w, y1 = y0 + ovr[i].h;
		uint32_t bits;

		if (x0 < 0)
			x0 = 0;
		if (y0 < 0)
			y0 = 0;
		if (x1 > (int)REC_W)
			x1 = (int)REC_W;
		if (y1 > (int)REC_H)
			y1 = (int)REC_H;                                     /* the soft-key bar is not recorded */
		if (x1 <= x0 || y1 <= y0)
			continue;
		bits = (0xFFFFFFFFu >> (31u - (uint32_t)(x1 - 1) / 16u)) & ~((1u << ((uint32_t)x0 / 16u)) - 1u);
		for (my = (uint32_t)y0 / 16u; my <= (uint32_t)(y1 - 1) / 16u; my++)
			ovl[my] |= bits;
	}
}

/* Y = 0.299 R + 0.587 G + 0.114 B with 9-bit weights, R and B in one multiply: (R << 16 | B) * (58 << 16 | 153) has R * 153 + B * 58 in
 * its upper half (B * 153 < 2^16 never carries). Chroma of a 2 x 2 group from its sums (JFIF full range, the luma just computed):
 * Cb = 128 + 0.5643 (B - Y), Cr = 128 + 0.7133 (R - Y); R and B of four pixels add up in one word (16 bits apart, no carries). */
#define YK ((58u << 16) | 153u)
#define PIX(p, yo, srb, sy) do {                                                     \
		uint32_t rb_ = (p) & 0xFF00FFu, y_;                                  \
		y_ = ((((p) << 16) >> 24) * c301 + 256u + ((rb_ * YK) >> 16)) >> 9; \
		(yo) = (uint8_t)y_;                                                  \
		srb += rb_;                                                          \
		sy += y_;                                                            \
	} while (0)

/* RGB in gamut keeps both >= 0; the rounding of Y can push pure blue / red to 256 */
static inline uint8_t cclamp(int32_t v)
{
	return (uint8_t)(v > 255 ? 255 : v);
}

#define CHROMA(srb, sy, cb, cr) do {                                                                                \
		*(cb) = cclamp((((int32_t)((srb) & 0x3FFu) - (int32_t)(sy)) * c2311 + (128 << 14) + 8192) >> 14);   \
		*(cr) = cclamp((((int32_t)((srb) >> 16) - (int32_t)(sy)) * c2922 + (128 << 14) + 8192) >> 14);      \
	} while (0)

/* n pixels (even) of two rows, thermal picture only; Y rows yo and yo + REC_W */
__attribute__((optimize("O3"))) static void run_th(const uint32_t *t0, const uint32_t *t1, uint8_t *yo, uint8_t *cb, uint8_t *cr, uint32_t n)
{
	const uint32_t *e = t0 + n;
	uint32_t c301 = 301u;
	int32_t c2311 = 2311, c2922 = 2922;

	__asm__("" : "+r"(c301), "+r"(c2311), "+r"(c2922));                  /* multiplies, not chains of shift-adds */
	while (t0 < e) {
		uint32_t srb = 0u, sy = 0u, p;

		p = t0[0]; PIX(p, yo[0], srb, sy);
		p = t0[1]; PIX(p, yo[1], srb, sy);
		p = t1[0]; PIX(p, yo[REC_W], srb, sy);
		p = t1[1]; PIX(p, yo[REC_W + 1u], srb, sy);
		CHROMA(srb, sy, cb, cr);
		cb++;
		cr++;
		t0 += 2;
		t1 += 2;
		yo += 2;
	}
}

/* the same with the UI layer blended over the picture (straight alpha; most UI pixels are 0 or 255) */
__attribute__((optimize("O3"))) static void run_ui(const uint32_t *u0, const uint32_t *u1, const uint32_t *t0, const uint32_t *t1, uint8_t *yo,
                                                   uint8_t *cb, uint8_t *cr, uint32_t n)
{
	const uint32_t *e = t0 + n;
	uint32_t c301 = 301u;
	int32_t c2311 = 2311, c2922 = 2922;

	__asm__("" : "+r"(c301), "+r"(c2311), "+r"(c2922));
	while (t0 < e) {
		uint32_t srb = 0u, sy = 0u, p;

		p = blend(u0[0], t0[0]); PIX(p, yo[0], srb, sy);
		p = blend(u0[1], t0[1]); PIX(p, yo[1], srb, sy);
		p = blend(u1[0], t1[0]); PIX(p, yo[REC_W], srb, sy);
		p = blend(u1[1], t1[1]); PIX(p, yo[REC_W + 1u], srb, sy);
		CHROMA(srb, sy, cb, cr);
		cb++;
		cr++;
		u0 += 2;
		u1 += 2;
		t0 += 2;
		t1 += 2;
		yo += 2;
	}
}

/* the screen (rows 0..427, MCU-padded to 432 by repeating row 427) -> Y / Cb / Cr planes, in pairs of rows; per MCU row the UI layer is
 * only read in the MCU columns a component touches */
__attribute__((noinline)) static void compose(void)
{
	const uint32_t *ui = (const uint32_t *)(uintptr_t)fb_ui_front_addr();
	const uint32_t *th = (const uint32_t *)(uintptr_t)fb_therm_front_addr();
	uint32_t y;

	overlay_mask();
	dcache_flush_all();                                          /* the thermal buffer was written by the DEFE (DMA): no stale lines */
	for (y = 0; y < REC_HP; y += 2u) {
		uint32_t r0 = y < REC_H ? y : REC_H - 1u, r1 = y + 1u < REC_H ? y + 1u : REC_H - 1u, m = ovl[y >> 4], x = 0u;
		const uint32_t *t0 = r0 >= THERM_Y ? th + (r0 - THERM_Y) * THERM_W : zero_row, *t1 = r1 >= THERM_Y ? th + (r1 - THERM_Y) * THERM_W : zero_row;
		const uint32_t *u0 = ui + r0 * LCD_W, *u1 = ui + r1 * LCD_W;
		uint8_t *y0 = PY + y * REC_W, *cb = PCB + (y >> 1) * (REC_W / 2u), *cr = PCR + (y >> 1) * (REC_W / 2u);

		while (x < REC_W) {                                        /* runs of MCU columns with / without UI */
			uint32_t on = (m >> (x >> 4)) & 1u, e = x + 16u;

			while (e < REC_W && ((m >> (e >> 4)) & 1u) == on)
				e += 16u;
			if (on)
				run_ui(u0 + x, u1 + x, t0 + x, t1 + x, y0 + x, cb + (x >> 1), cr + (x >> 1), e - x);
			else
				run_th(t0 + x, t1 + x, y0 + x, cb + (x >> 1), cr + (x >> 1), e - x);
			x = e;
		}
	}
}

/* the first frame as RGB565 for the gallery (once per file) */
static void preview(uint16_t *pv)
{
	const uint32_t *ui = (const uint32_t *)(uintptr_t)fb_ui_front_addr();
	const uint32_t *th = (const uint32_t *)(uintptr_t)fb_therm_front_addr();
	uint32_t y, x;

	for (y = 0; y < REC_H; y++) {
		const uint32_t *u = ui + y * LCD_W, *t = (y >= THERM_Y && y < THERM_Y + THERM_H) ? th + (y - THERM_Y) * THERM_W : zero_row;

		for (x = 0; x < REC_W; x++)
			pv[y * REC_W + x] = rgb565(blend(u[x], t[x]));
	}
}

/* ---------------------------------------------------------------- start / stop */
static int open_file(void)
{
	uint32_t num;
	int32_t mb = store_free_mb();

	if (store_video_create(&R.f, &num) != 0)
		return -5;
	R.s.num = num;
	R.jok = store_video_open(&R.j, num, 1, FA_CREATE_ALWAYS | FA_WRITE) == 0;
	R.idx_n = R.idx_synced = 0u;
	R.max_chunk = 0u;
	R.wb_base = 0u;
	R.hdr_on_card = 0u;
	hdr_static(WB);
	R.wb_n = MOVI_DATA;
	R.s.frames = R.s.dropped = 0u;
	R.s.bytes = 0u;
	R.free_left = mb < 0 ? 0xFFFFFFFFu : ((uint32_t)mb > FREE_MARGIN_MB ? ((uint32_t)mb - FREE_MARGIN_MB) : 0u);
	set_open(num);
	return 0;
}

int rec_start(void)
{
	int32_t mb;

	if (R.s.on)
		return 0;
	if (!store_writable())
		return -1;
	mb = store_free_mb();
	if (mb >= 0 && (uint32_t)mb < FREE_MARGIN_MB + 2u)
		return -4;
	mj_setup(&R.mj, REC_QUALITY);
	if (open_file() != 0)
		return -5;
	R.s.on = 1u;
	R.st = ST_WAIT;
	R.interval = 1000u / MAX_FPS;
	R.next_due = timer_ms();
	R.sync_ms = timer_ms();
	R.seen_frames = cam.frames - 1u;                              /* the current picture is the first frame */
	R.session_frames = 0u;
	R.s.enc_us_max = 0u;
	return 0;
}

static void end_file(uint32_t why)
{
	int r;

	if (!R.s.frames) {                                          /* stopped before the first frame was complete: no empty file */
		(void)f_close(&R.f);
		if (R.jok)
			(void)f_close(&R.j);
		(void)store_photo_delete(R.s.num);
		set_open(0u);
		if (why)
			R.s.last_stop = why;
		R.s.last_frames = 0u;
		return;
	}
	r = finalize();

	R.s.last_num = R.s.num;
	R.s.last_ms = rec_ms();
	R.s.last_frames = R.s.frames;
	R.s.last_err = r ? 1u : 0u;
	if (why)
		R.s.last_stop = why;
	set_open(0u);
}

void rec_stop(uint32_t why)
{
	if (!R.s.on)
		return;
	R.s.on = 0u;
	end_file(why);
}

/* ---------------------------------------------------------------- the main-loop part */
static void fail(uint32_t why)
{
	R.s.on = 0u;
	end_file(why);
}

static void frame_done(uint32_t n)
{
	uint32_t pad = n & 1u, need = 8u + n + pad, pos;

	if (n > R.max_chunk)
		R.max_chunk = n;
	if ((R.wb_base + R.wb_n) - MOVI_LIST + need + R.idx_n * 16u + 64u > rec_split_bytes || R.idx_n >= IDX_MAX) {
		end_file(0u);                                              /* the size limit: this file ends, the next one goes on */
		if (open_file() != 0) {
			R.s.on = 0u;
			R.s.last_stop = RS_CARD_ERROR;
			return;
		}
		preview((uint16_t *)(void *)(WB + PREV_OFF));            /* the new file's first frame preview: the current screen */
	}
	if (R.wb_n + need > REC_WB_CAP && wb_flush(0) != 0) {
		fail(RS_CARD_ERROR);
		return;
	}
	pos = R.wb_base + R.wb_n;
	fourcc(WB + R.wb_n, "00dc");
	w32(WB + R.wb_n + 4u, n);
	copy(WB + R.wb_n + 8u, JB, n);
	if (pad)
		WB[R.wb_n + 8u + n] = 0u;
	R.wb_n += need;
	IX[R.idx_n * 4u + 0u] = 0x63643030u;                          /* "00dc" */
	IX[R.idx_n * 4u + 1u] = 0x10u;                                /* AVIIF_KEYFRAME */
	IX[R.idx_n * 4u + 2u] = pos - (MOVI_LIST + 8u);               /* from the "movi" fourcc */
	IX[R.idx_n * 4u + 3u] = n;
	R.idx_n++;
	if (!R.s.frames)
		R.t_first = R.cap_ms;
	if (!R.session_frames)
		R.t_session = R.cap_ms;
	R.t_last = R.cap_ms;
	R.s.frames++;
	R.session_frames++;
}

void rec_service(uint32_t now)
{
	if (!R.s.on)
		return;
	R.s.ms = R.session_frames ? now - R.t_session : 0u;
	if (R.st == ST_ENC) {
		uint32_t t0 = timer_us();
		int r;

		do
			r = mj_rows(&R.mj, PY, REC_W, PCB, PCR, REC_W / 2u, 2u);
		while (r == 0 && timer_us() - t0 < SLICE_US);
		R.enc_us += timer_us() - t0;
		if (r == 0)
			return;
		R.st = ST_WAIT;
		if (r > 0) {
			uint32_t n = mj_end(&R.mj);

			R.s.enc_us_last = R.enc_us;
			if (R.enc_us > R.s.enc_us_max)
				R.s.enc_us_max = R.enc_us;
			/* the rate follows the encoder: 1.2 x its CPU time per frame (the rest of the main loop needs its share), 25 fps at most */
			R.interval = (R.interval * 3u + (R.enc_us * 12u / 10000u < 1000u / MAX_FPS ? 1000u / MAX_FPS : R.enc_us * 12u / 10000u)) / 4u;
			if (n)
				frame_done(n);
			else
				R.s.dropped++;                                     /* bigger than the frame buffer: never seen in practice */
		}
		return;
	}
	/* waiting for the next slot: a new thermal frame (or 40 ms past the slot when the picture stands still) */
	if ((int32_t)(now - R.next_due) >= 0 && (cam.frames != R.seen_frames || (int32_t)(now - R.next_due) >= 40)) {
		uint32_t t0 = timer_us();

		while ((int32_t)(now - R.next_due) >= (int32_t)R.interval) {     /* slots the encoder could not serve */
			R.next_due += R.interval;
			R.s.dropped++;
		}
		R.next_due += R.interval;
		R.seen_frames = cam.frames;
		R.cap_ms = now;
		compose();
		if (!R.s.frames)
			preview((uint16_t *)(void *)(WB + PREV_OFF));
		if (mj_begin(&R.mj, JB, REC_JPG_CAP, REC_W, REC_H) == 0) {
			R.st = ST_ENC;
			R.enc_us = timer_us() - t0;
		}
		return;
	}
	if (R.s.frames && (now - R.sync_ms) >= SYNC_MS) {
		R.sync_ms = now;
		if (sync_now() != 0)
			fail(RS_CARD_ERROR);
		else if (R.s.bytes / 1048576u >= R.free_left)
			fail(RS_CARD_FULL);
		return;
	}
	if (R.s.frames && R.wb_n >= FLUSH_BYTES + 512u && wb_flush(0) != 0)
		fail(RS_CARD_ERROR);
}

const struct rec_status *rec_status(void)
{
	return &R.s;
}

/* ---------------------------------------------------------------- after a power loss */
static uint8_t sec[512] __attribute__((aligned(32)));

static int rd_at(FIL *f, uint32_t pos, void *p, uint32_t n)
{
	UINT br;

	return f_lseek(f, pos) == FR_OK && f_read(f, p, n, &br) == FR_OK && br == n ? 0 : -1;
}

int rec_recover(void)
{
	uint32_t num = r32(g_set.rec_open), size, n = 0u, pos, end, frames_before, ms;
	FIL *f = &R.f;
	int r = 0;

	if (!num || R.s.on)
		return 0;
	if (store_video_open(f, num, 0, FA_READ | FA_WRITE) != 0) {
		set_open(0u);                                               /* nothing to repair (never created / deleted) */
		return 0;
	}
	size = f_size(f);
	if (size < MOVI_DATA || rd_at(f, 0u, hdr0, 512u) != 0 || r32(hdr0 + AVIH + 40u) != 0x35315445u || r32(hdr0 + AVIH + 48u) != MOVI_DATA) {
		(void)f_close(f);
		set_open(0u);                                               /* not ours / no header: leave the file as it is */
		return 0;
	}
	frames_before = r32(hdr0 + AVIH + 16u);
	ms = r32(hdr0 + AVIH + 52u);
	/* the journal's entries, checked against the file; without a journal: walk the chunks */
	pos = MOVI_DATA;
	if (store_video_open(&R.j, num, 1, FA_READ) == 0) {
		UINT br;

		while (n < IDX_MAX && f_read(&R.j, (uint8_t *)(IX + n * 4u), 16u, &br) == FR_OK && br == 16u) {
			uint32_t off = IX[n * 4u + 2u] + MOVI_LIST + 8u, len = IX[n * 4u + 3u];

			if (IX[n * 4u] != 0x63643030u || off != pos || off + 8u + len > size)
				break;
			pos = off + 8u + len + (len & 1u);
			n++;
		}
		(void)f_close(&R.j);
	}
	while (n < IDX_MAX && pos + 8u <= size) {                        /* chunks after the journal's end (or all of them) */
		uint8_t ch[12];
		uint32_t len;

		if (rd_at(f, pos, ch, 12u) != 0)
			break;
		len = r32(ch + 4);
		if (r32(ch) != 0x63643030u || len < 4u || len > REC_JPG_CAP || pos + 8u + len > size || ch[8] != 0xFFu || ch[9] != 0xD8u)
			break;
		IX[n * 4u + 0u] = 0x63643030u;
		IX[n * 4u + 1u] = 0x10u;
		IX[n * 4u + 2u] = pos - (MOVI_LIST + 8u);
		IX[n * 4u + 3u] = len;
		pos += 8u + len + (len & 1u);
		n++;
		if ((n & 255u) == 0u)
			wdt_feed();
	}
	end = pos;
	R.max_chunk = 0u;
	{
		uint32_t i;

		for (i = 0; i < n; i++)
			if (IX[i * 4u + 3u] > R.max_chunk)
				R.max_chunk = IX[i * 4u + 3u];
	}
	/* the duration of the synced frames scales to the frames found */
	if (frames_before && n != frames_before)
		ms = (uint32_t)(((uint64_t)ms * n) / frames_before);
	if (!ms)
		ms = n * (1000u / MAX_FPS);
	R.s.num = num;
	R.s.frames = n;
	R.t_first = 0u;
	R.t_last = ms;
	R.interval = 0u;
	if (rd_at(f, MOVI_DATA - 512u, hdrm, 512u) != 0 || f_lseek(f, end) != FR_OK || f_truncate(f) != FR_OK)
		r = -1;
	R.wb_base = end;
	R.wb_n = 0u;
	R.hdr_on_card = 1u;
	R.idx_n = n;
	R.jok = 0u;
	R.idx_synced = 0u;
	if (!r)
		r = finalize();
	else
		(void)f_close(f);
	set_open(0u);
	return r ? -1 : 1;
}

/* ---------------------------------------------------------------- gallery */
int rec_info(uint32_t num, struct rec_info *o)
{
	FIL f;
	int r = -1;

	o->ok = 0u;
	if (store_video_open(&f, num, 0, FA_READ) != 0)
		return -1;
	if (rd_at(&f, 0u, sec, 512u) == 0 && r32(sec) == 0x46464952u && r32(sec + 8) == 0x20495641u) {
		o->frames = r32(sec + AVIH + 16u);
		o->w = r32(sec + AVIH + 32u);
		o->h = r32(sec + AVIH + 36u);
		o->ms = r32(sec + AVIH + 40u) == 0x35315445u ? r32(sec + AVIH + 52u) : (uint32_t)(((uint64_t)r32(sec + AVIH) * o->frames) / 1000u);
		o->has_preview = sec[220] == 'E' && sec[227] == 'V' && sec[228] == (uint8_t)REC_W && sec[230] == (uint8_t)REC_H;
		o->ok = 1u;
		r = 0;
	}
	(void)f_close(&f);
	return r;
}

int rec_preview(uint32_t num, uint16_t *px, uint32_t max_px)
{
	FIL f;
	int r = -1;

	if (max_px < REC_W * REC_H || store_video_open(&f, num, 0, FA_READ) != 0)
		return -1;
	if (rd_at(&f, 0u, sec, 512u) == 0 && sec[220] == 'E' && sec[227] == 'V' && sec[228] == (uint8_t)REC_W && sec[230] == (uint8_t)REC_H)
		r = rd_at(&f, PREV_OFF, px, PREV_BYTES);
	(void)f_close(&f);
	return r;
}
