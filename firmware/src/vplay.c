/* The gallery's video player: see vplay.h.
 *
 * Opening reads the AVI header (frame count, rate), the idx1 index into DRAM (REC_IDX: the recorder is never running while the
 * gallery is open) - or, without one, walks the 00dc chunks - and decodes frame 0. Playing: the frame due at the current time is
 * decoded (slices of <= 4 ms of CPU per main-loop pass), flipped onto the thermal layer at the next VBlank; when the decoder is
 * slower than the recording, the frames in between are skipped. The camera is paused while the gallery is open (ui_pauses_video),
 * so nothing else uses the thermal layer; closing puts the camera's buffer back. */
#include "vplay.h"
#include "mjdec.h"
#include "soc.h"
#include "fb.h"
#include "lcd.h"
#include "mmu.h"
#include "timer.h"
#include "wdt.h"
#include "store.h"
#include "ff.h"

#define NONE 0xFFFFFFFFu
#define SLICE_US 4000u
#define IDX_MAX (REC_IDX_CAP / 8u)                         /* entries of (offset, size) */

static uint32_t *const IX = (uint32_t *)(uintptr_t)REC_IDX_ADDR;      /* [2k] = file offset of the JPEG data, [2k + 1] = size */
static uint8_t *const JB = (uint8_t *)(uintptr_t)REC_JPG_ADDR;

struct vplay_state {                                               /* (tests/emu_rec.py reads the words up to `back`) */
	uint32_t open, frames, period_us, dur_ms;
	uint32_t cur, target, decoding, playing, t0_ms, f0, shown;
	uint32_t fb[2], back;
	struct mjd d;
	FIL f;
};
struct vplay_state VP;

static uint32_t r32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int rd_at(uint32_t pos, void *p, uint32_t n)
{
	UINT br;

	return f_lseek(&VP.f, pos) == FR_OK && f_read(&VP.f, p, n, &br) == FR_OK && br == n ? 0 : -1;
}

/* RIFF walk: avih (frames, us per frame), strh (rate / scale), LIST movi, idx1 -> the index; 0 ok */
static int load_index(void)
{
	uint8_t h[64] __attribute__((aligned(4)));
	uint32_t size = f_size(&VP.f), pos = 12u, movi = 0u, movi_end = 0u, idx = 0u, idx_n = 0u, rate = 0u, scale = 0u, us = 0u, n = 0u;

	if (rd_at(0u, h, 12u) != 0 || r32(h) != 0x46464952u || r32(h + 8) != 0x20495641u)
		return -1;
	while (pos + 8u <= size) {
		uint32_t id, len;

		if (rd_at(pos, h, 12u) != 0)
			break;
		id = r32(h);
		len = r32(h + 4);
		if (id == 0x5453494Cu && r32(h + 8) == 0x6C726468u) {     /* LIST hdrl: avih + strh */
			uint8_t hd[200] __attribute__((aligned(4)));

			if (len >= 192u && rd_at(pos + 12u, hd, 192u) == 0) {
				us = r32(hd + 8);                                    /* avih dwMicroSecPerFrame */
				if (r32(hd + 76) == 0x68727473u) {                   /* strh */
					scale = r32(hd + 84 + 20);
					rate = r32(hd + 84 + 24);
				}
			}
		} else if (id == 0x5453494Cu && r32(h + 8) == 0x69766F6Du) {     /* LIST movi */
			movi = pos + 8u;                                         /* the "movi" fourcc */
			movi_end = pos + 8u + len;
		} else if (id == 0x31786469u) {                              /* idx1 */
			idx = pos + 8u;
			idx_n = len / 16u;
		}
		if (len > size)
			break;
		pos += 8u + len + (len & 1u);
	}
	if (!movi)
		return -2;
	if (idx && idx_n) {                                              /* the index, read in pieces of 256 entries */
		uint32_t k = 0u, abs = 0u;
		uint8_t *buf = JB;

		while (k < idx_n && n < IDX_MAX) {
			uint32_t m = idx_n - k > 256u ? 256u : idx_n - k, i;

			if (rd_at(idx + k * 16u, buf, m * 16u) != 0)
				break;
			for (i = 0; i < m && n < IDX_MAX; i++) {
				const uint8_t *e = buf + i * 16u;
				uint32_t off = r32(e + 8), len = r32(e + 12);

				if (r32(e) != 0x63643030u && r32(e) != 0x62643030u)  /* 00dc / 00db */
					continue;
				if (k == 0u && i == 0u && off >= movi)
					abs = 1u;                                        /* some writers store file offsets */
				IX[n * 2u] = (abs ? off : movi + off) + 8u;
				IX[n * 2u + 1u] = len;
				n++;
			}
			k += m;
			wdt_feed();
		}
	} else {                                                         /* no index (cut by a power loss on another camera): walk the chunks */
		pos = movi + 4u;
		while (pos + 8u <= movi_end && pos + 8u <= size && n < IDX_MAX) {
			uint32_t len;

			if (rd_at(pos, h, 8u) != 0)
				break;
			len = r32(h + 4);
			if (pos + 8u + len > size)
				break;
			if (r32(h) == 0x63643030u || r32(h) == 0x62643030u) {
				IX[n * 2u] = pos + 8u;
				IX[n * 2u + 1u] = len;
				n++;
			}
			pos += 8u + len + (len & 1u);
			if ((n & 63u) == 0u)
				wdt_feed();
		}
	}
	if (!n)
		return -3;
	VP.frames = n;
	if (rate && scale)
		VP.period_us = (uint32_t)(((uint64_t)scale * 1000000u) / rate);
	else
		VP.period_us = us ? us : 66666u;
	if (VP.period_us < 10000u)
		VP.period_us = 10000u;
	VP.dur_ms = (uint32_t)(((uint64_t)VP.period_us * n) / 1000u);
	return 0;
}

static int start_decode(uint32_t k)
{
	uint32_t off = IX[k * 2u], len = IX[k * 2u + 1u];

	if (len < 4u || len > REC_JPG_CAP || rd_at(off, JB, len) != 0)
		return -1;
	if (mjd_begin(&VP.d, JB, len) != 0 || VP.d.w > 320u)
		return -2;
	VP.decoding = k;
	return 0;
}

int vplay_open(uint32_t num)
{
	vplay_close();
	if (store_video_open(&VP.f, num, 0, FA_READ) != 0)
		return -1;
	VP.open = 1u;
	if (load_index() != 0) {
		vplay_close();
		return -2;
	}
	VP.fb[0] = VPLAY_FB0_ADDR;
	VP.fb[1] = VPLAY_FB1_ADDR;
	VP.back = 0u;
	VP.cur = NONE;
	VP.decoding = NONE;
	VP.target = 0u;
	VP.playing = 0u;
	VP.shown = 0u;
	{
		uint32_t i, *p = (uint32_t *)(uintptr_t)VP.fb[0];             /* black until the first frame is decoded */

		for (i = 0; i < THERM_W * THERM_H; i++)
			p[i] = 0xFF000000u;
		dcache_clean_range(VP.fb[0], FB_THERM_SIZE);
		lcd_show_therm(VP.fb[0]);
		VP.back = 1u;
	}
	return 0;
}

void vplay_close(void)
{
	if (!VP.open)
		return;
	(void)f_close(&VP.f);
	VP.open = 0u;
	VP.playing = 0u;
	lcd_show_therm(fb_therm_front_addr());                          /* the camera's picture (it resumes when the gallery closes) */
}

int vplay_active(void)
{
	return (int)VP.open;
}

static uint32_t now_frame(uint32_t now)
{
	uint32_t k = VP.f0 + (uint32_t)(((uint64_t)(now - VP.t0_ms) * 1000u) / VP.period_us);

	return k;
}

void vplay_toggle(void)
{
	if (!VP.open)
		return;
	if (VP.playing) {
		VP.playing = 0u;
		VP.target = VP.cur == NONE ? 0u : VP.cur;
		return;
	}
	VP.f0 = (VP.cur == NONE || VP.cur + 1u >= VP.frames) ? 0u : VP.cur;     /* at the end: again from the start */
	VP.t0_ms = timer_ms();
	VP.target = VP.f0;
	VP.playing = 1u;
}

void vplay_seek_ms(int32_t delta)
{
	int32_t k, base;

	if (!VP.open)
		return;
	base = (int32_t)(VP.playing ? now_frame(timer_ms()) : (VP.target == NONE ? 0u : VP.target));
	k = base + (int32_t)(((int64_t)delta * 1000) / (int32_t)VP.period_us);
	if (k < 0)
		k = 0;
	if (k >= (int32_t)VP.frames)
		k = (int32_t)VP.frames - 1;
	VP.target = (uint32_t)k;
	VP.decoding = NONE;                                              /* the seek wins over a frame in work */
	if (VP.playing) {
		VP.f0 = (uint32_t)k;
		VP.t0_ms = timer_ms();
	}
}

void vplay_step(int32_t n)
{
	int32_t k;

	if (!VP.open)
		return;
	VP.playing = 0u;
	k = (int32_t)(VP.cur == NONE ? 0u : VP.cur) + n;
	if (k < 0)
		k = 0;
	if (k >= (int32_t)VP.frames)
		k = (int32_t)VP.frames - 1;
	VP.target = (uint32_t)k;
	VP.decoding = NONE;
}

void vplay_service(uint32_t now)
{
	if (!VP.open)
		return;
	if (VP.playing) {
		uint32_t k = now_frame(now);

		if (k >= VP.frames) {                                        /* the end: stop on the last frame */
			k = VP.frames - 1u;
			if (VP.cur == k)
				VP.playing = 0u;
		}
		VP.target = k;
	}
	if (VP.decoding == NONE) {
		if (VP.target == VP.cur || VP.target >= VP.frames)
			return;
		if (start_decode(VP.target) != 0) {
			VP.cur = VP.target;                                      /* an unreadable frame: skip it */
			return;
		}
	}
	{
		uint32_t t0 = timer_us(), fb = VP.fb[VP.back];
		int r;

		do
			r = mjd_rows(&VP.d, (uint32_t *)(uintptr_t)fb, THERM_W, THERM_Y, THERM_H, 1u);
		while (r == 0 && timer_us() - t0 < SLICE_US);
		if (r == 0)
			return;
		if (r > 0) {
			dcache_clean_range(fb, FB_THERM_SIZE);                 /* the DEBE reads it by DMA */
			lcd_show_therm(fb);
			VP.back ^= 1u;
			VP.shown++;
		}
		VP.cur = VP.decoding;
		VP.decoding = NONE;
	}
}

uint32_t vplay_pos_ms(void)
{
	return VP.cur == NONE ? 0u : (uint32_t)(((uint64_t)VP.cur * VP.period_us) / 1000u);
}

uint32_t vplay_dur_ms(void)
{
	return VP.dur_ms;
}

int vplay_playing(void)
{
	return (int)VP.playing;
}

uint32_t vplay_shown(void)
{
	return VP.shown;
}

uint32_t vplay_frame(void)
{
	return VP.cur;
}
