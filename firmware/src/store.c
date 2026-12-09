/* SD card services: settings in two reserved blocks, photos as stock-compatible radiometric BMP on the FAT partition.
 *
 * Settings: LBA 2044 and 2046 (one block each, free area below the first partition at LBA 2048; the application
 * image ends at LBA 2039, see spl/mkapp.py). Layout of a block: magic "ES01", sequence number, length, struct
 * settings, CRC32 over everything before it. Every save goes to the copy with the lower sequence number (or an invalid
 * one), so a power loss during the write always leaves the other, complete copy.
 *
 * Photos (analysis/hwspec/sec_lcd_sd_cfg_boot.md 5.2), file 0:/PicS61234/ir<N>.bmp:
 *   0x00 BITMAPFILEHEADER "BM", bfSize = pixel bytes + 0x42 (stock does not count the tail), bfOffBits 0x42
 *   0x0E BITMAPINFOHEADER 320 x 480 (positive height = bottom-up), 16 bpp, BI_BITFIELDS, masks F800 07E0 001F (0x36)
 *   0x42 pixels RGB565, 320*480*2 bytes: the screen as shown (thermal layer + alpha-blended UI layer)
 *   0x4B042 60-byte metadata ("FR03E"...), 0x4B07E raw temperature plane 192 x 256 u16 (1/64 K, zero at -50 C)
 * The stock bug "accumulator not reset between shots" is not reproduced: checksum = sum of bytes 0..0x3A.
 * N = highest ir<N>.bmp on the card + 1, and a file is only ever created with FA_CREATE_NEW: nothing is overwritten.
 */
#include "store.h"
#include "sd.h"
#include "fb.h"
#include "mmu.h"
#include "soc.h"
#include "timer.h"
#include "ff.h"
#include "rjpg.h"
#include <string.h>

#define SET_MAGIC 0x31305345u            /* "ES01" */
#define BMP_PIX_OFF 0x42u
#define BMP_META_OFF 0x4B042u
#define BMP_PLANE_OFF 0x4B07Eu
#define BMP_FILE_SIZE (BMP_PLANE_OFF + RAW_W * RAW_H * 2u)

PARTITION VolToPart[FF_VOLUMES] = { { 0, 1 } };           /* FatFs volume 0 = partition 1 of the card (see ffconf.h) */
void (*store_idle_hook)(void);                           /* called between SD transfers during the long first-boot expand */

static uint8_t exp_locked;                              /* a first-boot expand state block exists: no writes to the volume this session (E3) */
static FATFS fs;
static uint8_t mounted, card, raw_ok;      /* raw_ok: no partition overlaps LBA 16..2047, so the raw-area blocks may be written */
static uint8_t blk[512] __attribute__((aligned(32)));      /* 32-byte aligned: the SD driver moves it by DMA */
static uint8_t iobuf[4096] __attribute__((aligned(32)));

static uint32_t crc32(const uint8_t *p, uint32_t n)
{
	uint32_t crc = 0xFFFFFFFFu, i, k;

	for (i = 0; i < n; i++) {
		crc ^= p[i];
		for (k = 0; k < 8u; k++)
			crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
	}
	return ~crc;
}

int store_open(void)
{
	card = 0u;
	mounted = 0u;
	if (sd_attach() != 0)
		return -1;
	card = 1u;
	raw_ok = 0u;
	if (sd_read(0u, 1u, blk) == 0 && blk[510] == 0x55u && blk[511] == 0xAAu) {          /* L4: only write below LBA 2048 when no partition is there */
		uint32_t i, ok = 1u;

		for (i = 0u; i < 4u; i++) {
			const uint8_t *e = blk + 0x1BEu + i * 16u;
			uint32_t st = (uint32_t)e[8] | ((uint32_t)e[9] << 8) | ((uint32_t)e[10] << 16) | ((uint32_t)e[11] << 24);

			if (e[4] && st < 2048u)
				ok = 0u;
		}
		raw_ok = (uint8_t)ok;
	}
	(void)sd_speed_up();                                    /* 4-bit, 50 MHz, DMA - each verified, 1-bit PIO otherwise */
	if (f_mount(&fs, "0:", 1) == FR_OK)
		mounted = 1u;
	return 0;
}

int store_present(void)
{
	return card;
}

/* ---------------------------------------------------------------- settings */
static int set_read(uint32_t lba, struct settings *s, uint32_t *seq)
{
	uint32_t *w = (uint32_t *)(void *)blk, n;

	if (sd_read(lba, 1u, blk) != 0)
		return -1;
	if (w[0] != SET_MAGIC)
		return -1;
	n = w[2];
	if (n != sizeof(struct settings) || 12u + n + 4u > 512u)
		return -1;
	if (crc32(blk, 12u + n) != *(uint32_t *)(void *)(blk + 12u + n))
		return -1;
	*seq = w[1];
	{
		uint32_t i;
		for (i = 0; i < n; i++)
			((uint8_t *)s)[i] = blk[12u + i];
	}
	return 0;
}

int store_settings_load(struct settings *s)
{
	struct settings a, b;
	uint32_t sa = 0, sb = 0;
	int ra = set_read(SET_LBA_A, &a, &sa), rb = set_read(SET_LBA_B, &b, &sb);

	if (ra != 0 && rb != 0)
		return -1;
	if (ra == 0 && (rb != 0 || (int32_t)(sa - sb) > 0))
		*s = a;
	else
		*s = b;
	return 0;
}

int store_settings_save(const struct settings *s)
{
	struct settings tmp;
	uint32_t sa = 0, sb = 0, i, n = sizeof(struct settings);
	int ra = set_read(SET_LBA_A, &tmp, &sa), rb = set_read(SET_LBA_B, &tmp, &sb);
	uint32_t lba, seq;
	uint32_t *w = (uint32_t *)(void *)blk;

	if (!card || !raw_ok)
		return -1;
	/* overwrite the older (or invalid) copy */
	if (ra != 0) {
		lba = SET_LBA_A;
		seq = (rb == 0) ? sb + 1u : 1u;
	} else if (rb != 0) {
		lba = SET_LBA_B;
		seq = sa + 1u;
	} else if ((int32_t)(sa - sb) > 0) {
		lba = SET_LBA_B;
		seq = sa + 1u;
	} else {
		lba = SET_LBA_A;
		seq = sb + 1u;
	}
	for (i = 0; i < 512u; i++)
		blk[i] = 0u;
	w[0] = SET_MAGIC;
	w[1] = seq;
	w[2] = n;
	for (i = 0; i < n; i++)
		blk[12u + i] = ((const uint8_t *)s)[i];
	*(uint32_t *)(void *)(blk + 12u + n) = crc32(blk, 12u + n);
	if (sd_write(lba, 1u, blk) != 0)
		return -1;
	return 0;
}

/* ---------------------------------------------------------------- photos */
static uint32_t mul255(uint32_t x, uint32_t a)
{
	uint32_t v = x * a + 128u;

	return (v + (v >> 8)) >> 8;
}

/* one screen row (0 = top) as RGB565: thermal layer 0 at y = 1.. (427 rows) under the UI layer 1 (alpha) */
static void compose_row(uint32_t y, uint16_t *out)
{
	const uint32_t *ui = (const uint32_t *)(uintptr_t)(fb_ui_front_addr() + y * LCD_W * 4u);
	const uint32_t *th = 0;
	uint32_t x;

	if (y >= THERM_Y && y < THERM_Y + THERM_H)
		th = (const uint32_t *)(uintptr_t)(fb_therm_front_addr() + (y - THERM_Y) * THERM_W * 4u);
	for (x = 0; x < LCD_W; x++) {
		uint32_t u = ui[x], t = th ? th[x] : 0u, a = u >> 24;
		uint32_t r, g, b;

		r = mul255((t >> 16) & 0xFFu, 255u - a) + mul255((u >> 16) & 0xFFu, a);
		g = mul255((t >> 8) & 0xFFu, 255u - a) + mul255((u >> 8) & 0xFFu, a);
		b = mul255(t & 0xFFu, 255u - a) + mul255(u & 0xFFu, a);
		if (r > 255u) r = 255u;
		if (g > 255u) g = 255u;
		if (b > 255u) b = 255u;
		out[x] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
	}
}

static void put16(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
	put16(p, v);
	put16(p + 2, v >> 16);
}

static int parse_num(const char *name, uint32_t *num)
{
	uint32_t v = 0, n = 0;

	if ((name[0] | 0x20) != 'i' || (name[1] | 0x20) != 'r')
		return 0;
	name += 2;
	while (*name >= '0' && *name <= '9' && n < 9u) {
		v = v * 10u + (uint32_t)(*name - '0');
		name++;
		n++;
	}
	if (!n || name[0] != '.' || (name[1] | 0x20) != 'b' || (name[2] | 0x20) != 'm' || (name[3] | 0x20) != 'p' || name[4])
		return 0;
	*num = v;
	return 1;
}

static void path_of(char *p, uint32_t num)
{
	static const char dir[] = PHOTO_DIR "/ir";
	uint32_t i = 0, d = 1000000000u, started = 0;

	while (dir[i]) {
		p[i] = dir[i];
		i++;
	}
	while (d) {
		uint32_t q = num / d;
		num -= q * d;
		if (q || started || d == 1u) {
			p[i++] = (char)('0' + q);
			started = 1u;
		}
		d /= 10u;
	}
	p[i++] = '.'; p[i++] = 'b'; p[i++] = 'm'; p[i++] = 'p'; p[i] = '\0';
}

/* radiometric JPEG: 0:/DCIM/ET15C/IR_<NNNN>.jpg */
static int parse_jpg(const char *name, uint32_t *num)
{
	uint32_t v = 0, n = 0;

	if ((name[0] | 0x20) != 'i' || (name[1] | 0x20) != 'r' || name[2] != '_')
		return 0;
	name += 3;
	while (*name >= '0' && *name <= '9' && n < 9u) {
		v = v * 10u + (uint32_t)(*name - '0');
		name++;
		n++;
	}
	if (!n || name[0] != '.' || (name[1] | 0x20) != 'j' || (name[2] | 0x20) != 'p' || (name[3] | 0x20) != 'g' || name[4])
		return 0;
	*num = v;
	return 1;
}

static void path_jpg(char *p, uint32_t num)
{
	static const char dir[] = JPG_DIR "/IR_";
	uint32_t i = 0, d = 1000000000u, started = 0;

	while (dir[i]) {
		p[i] = dir[i];
		i++;
	}
	while (d) {
		uint32_t q = num / d;
		num -= q * d;
		if (q || started || d <= 1000u) {                     /* at least four digits */
			p[i++] = (char)('0' + q);
			started = 1u;
		}
		d /= 10u;
	}
	p[i++] = '.'; p[i++] = 'j'; p[i++] = 'p'; p[i++] = 'g'; p[i] = '\0';
}

/* screen recordings: 0:/DCIM/ET15C/VID_<NNNN>.avi (rec.c), the recorder's index journal VID_<NNNN>.TMP while one is open */
static int parse_vid(const char *name, uint32_t *num, int tmp)
{
	uint32_t v = 0, n = 0;

	if ((name[0] | 0x20) != 'v' || (name[1] | 0x20) != 'i' || (name[2] | 0x20) != 'd' || name[3] != '_')
		return 0;
	name += 4;
	while (*name >= '0' && *name <= '9' && n < 9u) {
		v = v * 10u + (uint32_t)(*name - '0');
		name++;
		n++;
	}
	if (!n || name[0] != '.' || name[4])
		return 0;
	if (tmp ? ((name[1] | 0x20) != 't' || (name[2] | 0x20) != 'm' || (name[3] | 0x20) != 'p')
	        : ((name[1] | 0x20) != 'a' || (name[2] | 0x20) != 'v' || (name[3] | 0x20) != 'i'))
		return 0;
	*num = v;
	return 1;
}

static void path_vid(char *p, uint32_t num, int tmp)
{
	static const char dir[] = JPG_DIR "/VID_";
	uint32_t i = 0, d = 1000000000u, started = 0;

	while (dir[i]) {
		p[i] = dir[i];
		i++;
	}
	while (d) {
		uint32_t q = num / d;
		num -= q * d;
		if (q || started || d <= 1000u) {
			p[i++] = (char)('0' + q);
			started = 1u;
		}
		d /= 10u;
	}
	p[i++] = '.';
	if (tmp) {
		p[i++] = 'T'; p[i++] = 'M'; p[i++] = 'P';
	} else {
		p[i++] = 'a'; p[i++] = 'v'; p[i++] = 'i';
	}
	p[i] = '\0';
}

static uint32_t next_number(void);

#define VID_LIST 256u
static uint32_t vid_nums[VID_LIST], vid_n;                    /* video numbers seen by the last scan (gallery) */

struct scan {
	uint32_t *nums, max, n, cnt, best;
};

static void scan_add(struct scan *sc, uint32_t v)
{
	uint32_t i;

	if (v > sc->best)
		sc->best = v;
	for (i = 0; i < sc->n; i++)
		if (sc->nums[i] == v)                               /* the same number in both formats counts once */
			return;
	sc->cnt++;
	if (!sc->max)
		return;
	if (sc->n < sc->max) {
		i = sc->n++;
	} else if (v < sc->nums[0]) {
		return;                                         /* older than everything kept */
	} else {
		for (i = 0; i + 1u < sc->n; i++)                /* drop the oldest kept entry */
			sc->nums[i] = sc->nums[i + 1u];
		i = sc->n - 1u;
	}
	while (i > 0 && sc->nums[i - 1u] > v) {
		sc->nums[i] = sc->nums[i - 1u];
		i--;
	}
	sc->nums[i] = v;
}

static void scan_dir(struct scan *sc, const char *dir, const char *pat, int kind)          /* 0 BMP, 1 JPEG, 2 video */
{
	DIR dj;
	FILINFO fno;
	uint32_t v;
	FRESULT fr;

	for (fr = f_findfirst(&dj, &fno, dir, pat); fr == FR_OK && fno.fname[0]; fr = f_findnext(&dj, &fno))
		if (kind == 2 ? parse_vid(fno.fname, &v, 0) : kind ? parse_jpg(fno.fname, &v) : parse_num(fno.fname, &v)) {
			scan_add(sc, v);
			if (kind == 2 && vid_n < VID_LIST)
				vid_nums[vid_n++] = v;
		}
	f_closedir(&dj);
}

static void scan_all(struct scan *sc)
{
	vid_n = 0u;
	scan_dir(sc, PHOTO_DIR, "ir*.bmp", 0);
	scan_dir(sc, JPG_DIR, "IR_*.jpg", 1);
	scan_dir(sc, JPG_DIR, "VID_*.avi", 2);
}

/* the entry `num` of the last listing is a video (VID_<NNNN>.avi) */
int store_is_video(uint32_t num)
{
	uint32_t i;

	for (i = 0; i < vid_n; i++)
		if (vid_nums[i] == num)
			return 1;
	return 0;
}

int store_writable(void)
{
	return mounted && !exp_locked;
}

/* a new recording: the next free number of all photos and videos, created with FA_CREATE_NEW (never overwrites); 0 ok */
int store_video_create(void *fil, uint32_t *num)
{
	char path[44];
	uint32_t n, k;
	FRESULT fr;

	if (!mounted || exp_locked)
		return -1;
	fr = f_mkdir(JPG_DIR0);
	if (fr != FR_OK && fr != FR_EXIST)
		return -2;
	fr = f_mkdir(JPG_DIR);
	if (fr != FR_OK && fr != FR_EXIST)
		return -2;
	n = next_number();
	for (k = 0; k < 8u; k++, n++) {
		path_vid(path, n, 0);
		fr = f_open((FIL *)fil, path, FA_CREATE_NEW | FA_WRITE | FA_READ);
		if (fr == FR_OK) {
			*num = n;
			return 0;
		}
		if (fr != FR_EXIST)
			return -3;
	}
	return -4;
}

/* an existing recording (tmp: its index journal); mode: FatFs FA_ flags; 0 ok */
int store_video_open(void *fil, uint32_t num, int tmp, uint32_t mode)
{
	char path[44];

	if (!mounted || ((mode & FA_WRITE) && exp_locked))
		return -1;
	path_vid(path, num, tmp);
	return f_open((FIL *)fil, path, (BYTE)mode) == FR_OK ? 0 : -2;
}

/* the diagnostics dump: 0:/ET15C/DBG_<NNNN>.BIN = the parts one after the other (app_debug_dump); 0 ok */
int store_debug_save(const uint8_t *const *part, const uint32_t *len, uint32_t nparts, uint32_t *num)
{
	FIL f;
	char path[40];
	uint32_t n, i, k;
	UINT bw;
	FRESULT fr = FR_DENIED;

	if (!mounted || exp_locked)
		return -1;
	(void)f_mkdir("0:/ET15C");
	for (n = 1u; n < 10000u; n++) {
		static const char pre[] = "0:/ET15C/DBG_";

		for (i = 0; pre[i]; i++)
			path[i] = pre[i];
		path[i++] = (char)('0' + n / 1000u); path[i++] = (char)('0' + (n / 100u) % 10u);
		path[i++] = (char)('0' + (n / 10u) % 10u); path[i++] = (char)('0' + n % 10u);
		path[i++] = '.'; path[i++] = 'B'; path[i++] = 'I'; path[i++] = 'N'; path[i] = '\0';
		fr = f_open(&f, path, FA_CREATE_NEW | FA_WRITE);
		if (fr != FR_EXIST)
			break;
	}
	if (fr != FR_OK)
		return -2;
	for (k = 0; k < nparts; k++)
		if (f_write(&f, part[k], len[k], &bw) != FR_OK || bw != len[k]) {
			(void)f_close(&f);
			(void)f_unlink(path);
			return -3;
		}
	if (f_close(&f) != FR_OK)
		return -4;
	*num = n;
	return 0;
}

void store_video_tmp_remove(uint32_t num)
{
	char path[44];

	if (!mounted)
		return;
	path_vid(path, num, 1);
	(void)f_unlink(path);
}

/* the `max` newest (highest-numbered) photos of both formats in ascending order, *total = how many exist in all */
int store_photo_list(uint32_t *nums, uint32_t max, uint32_t *total)
{
	struct scan sc;

	*total = 0u;
	if (!mounted)
		return -1;
	sc.nums = nums;
	sc.max = max;
	sc.n = sc.cnt = sc.best = 0u;
	scan_all(&sc);
	*total = sc.cnt;
	return (int)sc.n;
}

static uint32_t next_number(void)
{
	struct scan sc;
	uint32_t dummy[1];

	sc.nums = dummy;
	sc.max = 0u;
	sc.n = sc.cnt = sc.best = 0u;
	scan_all(&sc);
	return sc.best + 1u;
}

static int save_bmp(const struct shot_in *in, uint32_t *num)
{
	FIL f;
	char path[40];
	uint32_t n, y, k, got = 0;
	UINT bw;
	uint8_t hdr[0x42u];
	uint8_t meta[60];
	FRESULT fr;

	fr = f_mkdir(PHOTO_DIR);
	if (fr != FR_OK && fr != FR_EXIST)
		return -2;
	n = next_number();
	for (k = 0; k < 8u; k++, n++) {                         /* FA_CREATE_NEW: never overwrite, retry the next number */
		path_of(path, n);
		fr = f_open(&f, path, FA_CREATE_NEW | FA_WRITE);
		if (fr == FR_OK)
			break;
		if (fr != FR_EXIST)
			return -3;
	}
	if (fr != FR_OK)
		return -4;

	for (k = 0; k < sizeof(hdr); k++)
		hdr[k] = 0u;
	hdr[0] = 'B';
	hdr[1] = 'M';
	put32(hdr + 2, 320u * 480u * 2u + 0x42u);
	put32(hdr + 10, 0x42u);
	put32(hdr + 14, 40u);
	put32(hdr + 18, 320u);
	put32(hdr + 22, 480u);
	put16(hdr + 26, 1u);
	put16(hdr + 28, 16u);
	put32(hdr + 30, 3u);
	put32(hdr + 34, 320u * 480u * 2u);
	put32(hdr + 0x36, 0xF800u);
	put32(hdr + 0x3A, 0x07E0u);
	put32(hdr + 0x3E, 0x001Fu);
	if (f_write(&f, hdr, sizeof(hdr), &bw) != FR_OK || bw != sizeof(hdr))
		goto bad;
	for (y = 480u; y > 0u;) {                               /* bottom-up, 6 rows (3840 B) per write */
		uint32_t rows = 0;
		while (rows < 6u && y > 0u) {
			y--;
			compose_row(y, (uint16_t *)(void *)(iobuf + rows * 640u));
			rows++;
		}
		if (f_write(&f, iobuf, rows * 640u, &bw) != FR_OK || bw != rows * 640u)
			goto bad;
		got += rows;
	}
	rjpg_meta_build(meta, in);
	if (f_write(&f, meta, 60u, &bw) != FR_OK || bw != 60u)
		goto bad;
	for (k = 0; k < RAW_W * RAW_H * 2u; k += 4096u) {
		uint32_t chunk = RAW_W * RAW_H * 2u - k, i;
		if (chunk > 4096u)
			chunk = 4096u;
		for (i = 0; i < chunk; i++)
			iobuf[i] = in->plane[k + i];
		if (f_write(&f, iobuf, chunk, &bw) != FR_OK || bw != chunk)
			goto bad;
	}
	if (f_close(&f) != FR_OK)
		return -5;
	*num = n;
	return 0;
bad:
	f_close(&f);
	(void)f_unlink(path);                                   /* no half-written file left behind */
	return -6;
}

static int jpg_sink(void *ctx, const uint8_t *p, uint32_t n)
{
	UINT bw;

	return (f_write((FIL *)ctx, p, n, &bw) == FR_OK && bw == n) ? 0 : -1;
}

static int save_jpg(const struct shot_in *in, uint32_t *num)
{
	FIL f;
	char path[44];
	uint32_t n, k;
	FRESULT fr;

	fr = f_mkdir(JPG_DIR0);
	if (fr != FR_OK && fr != FR_EXIST)
		return -2;
	fr = f_mkdir(JPG_DIR);
	if (fr != FR_OK && fr != FR_EXIST)
		return -2;
	n = next_number();
	for (k = 0; k < 8u; k++, n++) {                         /* FA_CREATE_NEW: never overwrite, retry the next number */
		path_jpg(path, n);
		fr = f_open(&f, path, FA_CREATE_NEW | FA_WRITE);
		if (fr == FR_OK)
			break;
		if (fr != FR_EXIST)
			return -3;
	}
	if (fr != FR_OK)
		return -4;
	if (rjpg_write(in, (const uint32_t *)(uintptr_t)fb_therm_front_addr(), THERM_W, THERM_H, THERM_W, (uint8_t *)(uintptr_t)RJ_WORK_ADDR,
	               jpg_sink, &f) != 0) {
		f_close(&f);
		(void)f_unlink(path);                                   /* no half-written file left behind */
		return -6;
	}
	if (f_close(&f) != FR_OK)
		return -5;
	*num = n;
	return 0;
}

int store_photo_save(const struct shot_in *in, uint32_t *num)
{
	if (!mounted)
		return -1;
	if (exp_locked)
		return -7;                                              /* E3: the volume is about to be formatted by the next start */
	/* the thermal layer is written by the DEFE (DMA): the CPU must not read stale cache lines of an earlier frame (device: hatched
	 * blocks where the UI chips blend into the picture) */
	dcache_inv_range(fb_therm_front_addr(), THERM_W * THERM_H * 4u);
	return in->fmt ? save_bmp(in, num) : save_jpg(in, num);
}

static int load_bmp(uint32_t num, struct shot *out)
{
	FIL f;
	char path[40];
	uint8_t m[60];
	UINT br;
	uint32_t k, i;

	path_of(path, num);
	if (f_open(&f, path, FA_READ) != FR_OK)
		return -2;
	if (f_size(&f) < BMP_FILE_SIZE) {
		f_close(&f);
		return -3;
	}
	out->num = num;
	out->meta_ok = 0u;
	if (f_lseek(&f, BMP_META_OFF) != FR_OK || f_read(&f, m, 60u, &br) != FR_OK || br != 60u) {
		f_close(&f);
		return -4;
	}
	out->meta_ok = (uint8_t)rjpg_meta_parse(m, out);
	if (f_lseek(&f, BMP_PLANE_OFF) != FR_OK) {
		f_close(&f);
		return -5;
	}
	for (k = 0; k < RAW_W * RAW_H * 2u; k += 4096u) {
		uint32_t chunk = RAW_W * RAW_H * 2u - k;
		if (chunk > 4096u)
			chunk = 4096u;
		if (f_read(&f, iobuf, chunk, &br) != FR_OK || br != chunk) {
			f_close(&f);
			return -6;
		}
		for (i = 0; i < chunk; i += 2u)
			out->plane[(k + i) / 2u] = (uint16_t)(iobuf[i] | (iobuf[i + 1u] << 8));
	}
	f_close(&f);
	return 0;
}

/* radiometric JPEG: walk the segments, collect the APP1 "FLIR" chunks (FFF block) and the private APP2 "ET15C" metadata; stop at the
 * first table / frame marker */
static int load_jpg(uint32_t num, struct shot *out)
{
	FIL f;
	char path[44];
	uint8_t *fff = (uint8_t *)(uintptr_t)RJ_WORK_ADDR;
	uint8_t h[4];
	UINT br;
	uint32_t fffn = 0, chunks = 0, last = 0xFFFFu, i, got = 0;
	int rc = 0;

	path_jpg(path, num);
	if (f_open(&f, path, FA_READ) != FR_OK)
		return -2;
	out->num = num;
	out->meta_ok = 0u;
	if (f_read(&f, h, 2u, &br) != FR_OK || br != 2u || h[0] != 0xFFu || h[1] != 0xD8u) {
		rc = -3;
		goto done;
	}
	for (i = 0; i < 64u; i++) {                              /* at most 64 header segments */
		uint32_t len, m;

		if (f_read(&f, h, 4u, &br) != FR_OK || br != 4u || h[0] != 0xFFu) {
			rc = -4;
			goto done;
		}
		m = h[1];
		len = ((uint32_t)h[2] << 8) | h[3];
		if (len < 2u || m == 0xDBu || m == 0xC0u || m == 0xDAu)
			break;
		len -= 2u;
		if (m == 0xE1u && len > 8u && len <= 65535u) {
			uint8_t id[8];

			if (f_read(&f, id, 8u, &br) != FR_OK || br != 8u) {
				rc = -5;
				goto done;
			}
			if (id[0] == 'F' && id[1] == 'L' && id[2] == 'I' && id[3] == 'R' && id[4] == 0u) {
				uint32_t idx = id[6], tot = (uint32_t)id[7] + 1u, n = len - 8u;

				if (idx >= tot || (idx + 1u) * 65525u > RJ_FFF_MAX || (idx + 1u < tot && n != 65525u)) {
					rc = -6;
					goto done;
				}
				if (f_read(&f, fff + idx * 65525u, n, &br) != FR_OK || br != n) {
					rc = -5;
					goto done;
				}
				chunks++;
				got |= 1u << idx;
				last = tot;
				if (idx + 1u == tot)
					fffn = idx * 65525u + n;
				continue;
			}
			len -= 8u;                                       /* some other APP1 (the 8 bytes are consumed) */
			if (len && f_lseek(&f, f_tell(&f) + len) != FR_OK) {
				rc = -4;
				goto done;
			}
			continue;
		}
		if (m == 0xE2u && len >= RJ_PRIV_LEN) {
			uint8_t pv[RJ_PRIV_LEN];

			if (f_read(&f, pv, RJ_PRIV_LEN, &br) != FR_OK || br != RJ_PRIV_LEN) {
				rc = -5;
				goto done;
			}
			out->meta_ok = (uint8_t)rjpg_priv_parse(pv, RJ_PRIV_LEN, out);
			len -= RJ_PRIV_LEN;
		}
		if (len && f_lseek(&f, f_tell(&f) + len) != FR_OK) {
			rc = -4;
			goto done;
		}
	}
	if (!chunks || last == 0xFFFFu || got != (1u << last) - 1u || !fffn || rjpg_fff_plane(fff, fffn, out->plane) != 0)
		rc = -7;
done:
	f_close(&f);
	return rc;
}

int store_photo_load(uint32_t num, struct shot *out)
{
	FILINFO fno;
	char path[44];

	if (!mounted)
		return -1;
	path_jpg(path, num);
	if (f_stat(path, &fno) == FR_OK)
		return load_jpg(num, out);
	return load_bmp(num, out);
}

int store_photo_delete(uint32_t num)
{
	char path[44];
	int ok = 0;

	if (!mounted || exp_locked)
		return -1;
	path_jpg(path, num);
	if (f_unlink(path) == FR_OK)
		ok = 1;
	path_of(path, num);
	if (f_unlink(path) == FR_OK)
		ok = 1;
	path_vid(path, num, 0);
	if (f_unlink(path) == FR_OK)
		ok = 1;
	path_vid(path, num, 1);
	(void)f_unlink(path);
	return ok ? 0 : -2;
}

/* files only: every ir<N>.bmp in the stock folder and every IR_<NNNN>.jpg in DCIM/ET15C, never a format. One pass over each directory (deleting the
 * entry just returned is safe with FF_FS_LOCK = 0), names that are not photos are skipped, failures are counted and reported (M9); diskio feeds the
 * watchdog per sector. */
static uint32_t delete_all_in(const char *dir, const char *pat, int kind)          /* 0 BMP, 1 JPEG, 2 video, 3 video journal */
{
	DIR dj;
	FILINFO fno;
	uint32_t v, bad = 0u, i, k;
	char path[56];
	FRESULT fr;

	for (fr = f_findfirst(&dj, &fno, dir, pat); fr == FR_OK && fno.fname[0]; fr = f_findnext(&dj, &fno)) {
		if (!(kind >= 2 ? parse_vid(fno.fname, &v, kind == 3) : kind ? parse_jpg(fno.fname, &v) : parse_num(fno.fname, &v)))
			continue;
		for (i = 0; dir[i] && i < 24u; i++)
			path[i] = dir[i];
		path[i++] = '/';
		for (k = 0; fno.fname[k] && i < sizeof(path) - 1u; k++)
			path[i++] = fno.fname[k];
		path[i] = '\0';
		if (f_unlink(path) != FR_OK)
			bad++;
	}
	f_closedir(&dj);
	return bad;
}

int store_photo_delete_all(void)
{
	uint32_t bad;

	if (!mounted || exp_locked)
		return -1;
	bad = delete_all_in(PHOTO_DIR, "ir*.bmp", 0);
	bad += delete_all_in(JPG_DIR, "IR_*.jpg", 1);
	bad += delete_all_in(JPG_DIR, "VID_*.avi", 2);
	(void)delete_all_in(JPG_DIR, "VID_*.TMP", 3);
	return bad ? -3 : 0;
}

int32_t store_free_mb(void)
{
	if (!mounted || fs.free_clst > fs.n_fatent - 2u)
		return -1;
	return (int32_t)udiv32((uint32_t)fs.free_clst * (uint32_t)fs.csize, 2048u);
}

/* ---------------------------------------------------------------- USB disk window: only the FAT partition, never LBA 0..2047 */
static uint32_t part_start, part_size;

static int ud_read(uint32_t lba, uint32_t n, uint8_t *buf)
{
	if (lba + n > part_size || lba + n < lba)
		return -1;
	return sd_read(part_start + lba, n, buf);
}

static int ud_write(uint32_t lba, uint32_t n, const uint8_t *buf)
{
	if (lba + n > part_size || lba + n < lba)
		return -1;
	return sd_write(part_start + lba, n, buf);
}

int store_msc_disk(struct msc_disk *d)
{
	uint32_t start, size;

	if (!card || exp_locked || sd_read(0u, 1u, blk) != 0)
		return -1;
	if (blk[510] != 0x55u || blk[511] != 0xAAu || !blk[0x1BEu + 4u])
		return -2;
	start = (uint32_t)blk[0x1BEu + 8u] | ((uint32_t)blk[0x1BEu + 9u] << 8) | ((uint32_t)blk[0x1BEu + 10u] << 16) |
	        ((uint32_t)blk[0x1BEu + 11u] << 24);
	size = (uint32_t)blk[0x1BEu + 12u] | ((uint32_t)blk[0x1BEu + 13u] << 8) | ((uint32_t)blk[0x1BEu + 14u] << 16) |
	       ((uint32_t)blk[0x1BEu + 15u] << 24);
	if (start < 2048u || !size || start + size < start)
		return -3;                                    /* nothing below LBA 2048 is ever exposed */
	/* the capacity is unknown when the SPL left the card initialised (no CSD read): probe the last sector of the partition instead */
	if (sd_blocks() ? (start + size > sd_blocks()) : (sd_read(start + size - 1u, 1u, blk) != 0))
		return -4;
	part_start = start;
	part_size = size;
	d->blocks = size;
	d->readonly = 0;
	d->read = ud_read;
	d->write = ud_write;
	return 0;
}

void store_remount(void)
{
	(void)f_mount(0, "0:", 0);
	mounted = 0u;
	if (card && f_mount(&fs, "0:", 1) == FR_OK)
		mounted = 1u;
}

/* ---------------------------------------------------------------- palette ramps cache (LBA 2040..2043, spare blocks below the settings) */
#define LUT_LBA 2040u
#define LUT_MAGIC 0x54554C50u                          /* "PLUT" */
static uint32_t lutbuf[2048u / 4u];

int store_lut_save(const uint16_t lut[15][64], uint32_t mask)
{
	uint32_t i, p;
	uint16_t *d = (uint16_t *)(void *)((uint8_t *)lutbuf + 16u);

	if (!card || !raw_ok)
		return -1;
	for (i = 0u; i < 2048u / 4u; i++)
		lutbuf[i] = 0u;
	for (p = 0u; p < 15u; p++)
		for (i = 0u; i < 64u; i++)
			d[p * 64u + i] = (mask & (1u << p)) ? lut[p][i] : 0u;
	lutbuf[0] = LUT_MAGIC;
	lutbuf[1] = 3u;                                  /* v3: colours taken from the DEFE output (v1 / v2 ramps converted the YUV wrongly) */
	lutbuf[2] = mask & 0x7FFFu;
	lutbuf[3] = crc32((const uint8_t *)lutbuf + 16u, 15u * 128u);
	return sd_write(LUT_LBA, 4u, lutbuf) == 0 ? 0 : -2;
}

int store_lut_load(uint16_t lut[15][64], uint32_t *mask)
{
	uint32_t p, i;
	const uint16_t *d = (const uint16_t *)(const void *)((const uint8_t *)lutbuf + 16u);

	if (!card || sd_read(LUT_LBA, 4u, lutbuf) != 0)
		return -1;
	if (lutbuf[0] != LUT_MAGIC || lutbuf[1] != 3u || lutbuf[3] != crc32((const uint8_t *)lutbuf + 16u, 15u * 128u))
		return -2;
	*mask = lutbuf[2] & 0x7FFFu;
	for (p = 0u; p < 15u; p++)
		for (i = 0u; i < 64u; i++)
			lut[p][i] = d[p * 64u + i];
	return 0;
}

/* ---------------------------------------------------------------- first-boot expand of the install image
 * tools/mkimage.py writes a 64 MiB image (partition 1 = FAT32 from LBA 2048 to the end of the image) with the marker file
 * /ET15C/EXPAND.FLG. On a larger card the partition is grown to the end of the card and formatted again; the files of the image
 * (OS.BIN, README.TXT) are put back.
 *
 * It starts only when ALL hold (cheap checks first, the capacity probe - which deselects the card for a moment - last):
 *   - MBR entry 1 starts at LBA 2048 and is FAT32 (0x0B / 0x0C), entries 2..4 are EMPTY (type 0, size 0: nothing the user created in the free space);
 *   - /ET15C/EXPAND.FLG exists and the volume holds nothing but ET15C/{OS.BIN,EXPAND.FLG} and README.TXT (a short whitelist of the hidden
 *     entries Windows / macOS create is tolerated, any other hidden entry counts as user data);
 *   - the CSD capacity is plausible and there are at least 32 MiB behind the partition, sector cap-1 is readable.
 * A card that already fills its capacity loses the marker (no more probes); a card without marker (user data!) is never touched.
 *
 * Power-cut safety: before anything destructive a state block "EXP2" {capacity, old / new partition size, staged OS crc / length / slot, CRC32} is
 * written to LBA 2045; it stays until the new volume holds OS.BIN again, so every start in between repeats the idempotent steps (MBR size, mkfs,
 * restore the files). The resume refuses when the card capacity differs from the recorded one (a dd copy of a half-expanded card), and when the
 * volume mounts but holds anything else than our files it abandons the expand and clears the block. While a block exists after a failed run (no
 * power cut) photo saves, deletes and USB sessions are locked, so no user data can land on a volume that the next start would format.
 * The OS image is the newest one: OS.BIN when valid, else the raw copy at LBA 256; when OS.BIN differs from the raw copy it is first parked in a
 * slot at LBA 1024 (verified), so a resume restores the same image. The raw copy at LBA 256 and the loader at LBA 64 are never touched. */
#define EXP_LBA 2045u
#define EXP_MAGIC 0x32505845u                           /* "EXP2" */
#define EXP_TAIL_MIN 65536u                             /* blocks (32 MiB) of unused card behind the partition */
#define EXP_BUF 0x80C00000u                             /* 1 MiB staging area for the OS image (CPU only) */
#define EXP_BUF2 0x80D00000u                            /* 1 MiB read-back area */
#define EXP_BUF_MAX 0x100000u
#define EXP_WORK 0x80B00000u                            /* 256 KiB work buffer of f_mkfs */
#define EXP_WORK_LEN 0x40000u
#define EXP_SLOT_LBA 1024u                              /* parked newer OS image: header + payload, at most 1015 payload blocks */
#define EXP_SLOT_MAX 1015u
#define RAW_OS_LBA 256u
#define RAW_OS_MAX 1783u                                /* payload blocks at LBA 257..2039 */
#define RAW_OS_MAX_FOR_SLOT 767u                        /* the raw copy ends below the slot only if it has at most this many payload blocks */

struct exp_state { uint32_t magic, cap, old_size, new_size, os_len, os_crc, slot_lba, crc; };

static const char readme_txt[] =
	"ET15C thermal camera - custom firmware\r\n"
	"UPDATE: copy a new OS.BIN into the folder ET15C of this card (card reader or the camera's USB disk mode).\r\n"
	"If OS.BIN is missing or damaged the camera starts the copy stored in the raw area of the card.\r\n"
	"\r\n"
	"Файл ET15C/OS.BIN - система камери. Оновлення: скопіюйте новий OS.BIN у папку ET15C на картці.\r\n";

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

int store_locked(void)
{
	return exp_locked;
}

/* ET15APP1 header (header CRC, version, length); *total = 512 + payload; *crc = the payload CRC of the header */
static int app_hdr_ok(const uint8_t *h, uint32_t *total, uint32_t *crc)
{
	static const char magic[8] = "ET15APP1";
	uint32_t i, c, len, a = 0xFFFFFFFFu;

	for (i = 0; i < 8u; i++)
		if (h[i] != (uint8_t)magic[i])
			return 0;
	for (i = 0; i < 0x40u; i++) {                              /* zlib crc32 over 0x00..0x1B and 0x20..0x3F */
		uint32_t k;

		if (i >= 0x1Cu && i < 0x20u)
			continue;
		a ^= h[i];
		for (k = 0; k < 8u; k++)
			a = (a >> 1) ^ (0xEDB88320u & (0u - (a & 1u)));
	}
	c = ~a;
	len = le32(h + 0x14);
	if (c != le32(h + 0x1C) || h[8] != 1u || !len || len + 512u > EXP_BUF_MAX)
		return 0;
	*total = 512u + len;
	*crc = le32(h + 0x18);
	return 1;
}

/* a complete, CRC-checked image in `buf` (header + payload); returns its size or 0 */
static uint32_t image_in(const uint8_t *buf, uint32_t *crc)
{
	uint32_t total;

	if (!app_hdr_ok(buf, &total, crc))
		return 0u;
	return crc32(buf + 512u, total - 512u) == *crc ? total : 0u;
}

/* OS.BIN of the volume into buf; size or 0 */
static uint32_t read_os_file(uint8_t *buf, uint32_t *crc)
{
	FIL f;
	UINT br;
	uint32_t total = 0, c;

	if (!mounted || f_open(&f, "0:/ET15C/OS.BIN", FA_READ) != FR_OK)
		return 0u;
	if (f_read(&f, buf, 512u, &br) != FR_OK || br != 512u || !app_hdr_ok(buf, &total, &c) || f_size(&f) < total ||
	    f_read(&f, buf + 512u, total - 512u, &br) != FR_OK || br != total - 512u) {
		f_close(&f);
		return 0u;
	}
	f_close(&f);
	return image_in(buf, crc);
}

/* the image stored at lba (header block + payload blocks); size or 0 */
static uint32_t read_os_raw(uint32_t lba, uint32_t max_payload_blocks, uint8_t *buf, uint32_t *crc)
{
	uint32_t total, n, c;

	if (sd_read(lba, 1u, buf) != 0 || !app_hdr_ok(buf, &total, &c))
		return 0u;
	n = (total - 512u + 511u) / 512u;
	if (n > max_payload_blocks || sd_read(lba + 1u, n, buf + 512u) != 0)
		return 0u;
	return image_in(buf, crc);
}

/* R4: payload blocks the raw copy at LBA 256 CLAIMS, from the first block alone (magic + length, no CRC, no payload read); ~0 when it cannot be read.
 * The staging slot (LBA 1024..) may only be written when this is at most RAW_OS_MAX_FOR_SLOT - whatever else is damaged, a copy that is longer would be cut. */
static uint32_t raw_claimed_blocks(void)
{
	static const char magic[8] = "ET15APP1";
	uint8_t *h = (uint8_t *)(uintptr_t)EXP_BUF2;
	uint32_t i, len;

	if (sd_read(RAW_OS_LBA, 1u, h) != 0)
		return ~0u;
	for (i = 0; i < 8u; i++)
		if (h[i] != (uint8_t)magic[i])
			return 0u;                                         /* no ET15 image there: nothing a slot could cut */
	len = le32(h + 0x14);
	return len > 0xFFFFFFFFu - 511u ? ~0u : (len + 511u) / 512u;
}

/* R5: total sectors the BPB of the volume at `start` claims; 0 when there is no BPB there */
static uint32_t vbr_total(uint32_t start)
{
	uint32_t t;

	if (sd_read(start, 1u, blk) != 0 || blk[510] != 0x55u || blk[511] != 0xAAu || (uint32_t)(blk[11] | (blk[12] << 8)) != 512u)
		return 0u;
	t = (uint32_t)(blk[19] | (blk[20] << 8));
	return t ? t : le32(blk + 32);
}

static int exp_state_read(struct exp_state *st)
{
	uint32_t *w = (uint32_t *)(void *)blk;

	if (sd_read(EXP_LBA, 1u, blk) != 0 || w[0] != EXP_MAGIC || w[7] != crc32(blk, 28u))
		return 0;
	st->magic = w[0];
	st->cap = w[1];
	st->old_size = w[2];
	st->new_size = w[3];
	st->os_len = w[4];
	st->os_crc = w[5];
	st->slot_lba = w[6];
	st->crc = w[7];
	return 1;
}

static int exp_state_write(const struct exp_state *st)                /* st == 0: clear */
{
	uint32_t *w = (uint32_t *)(void *)blk, i;

	for (i = 0; i < 128u; i++)
		w[i] = 0u;
	if (st) {
		w[0] = EXP_MAGIC;
		w[1] = st->cap;
		w[2] = st->old_size;
		w[3] = st->new_size;
		w[4] = st->os_len;
		w[5] = st->os_crc;
		w[6] = st->slot_lba;
		w[7] = crc32(blk, 28u);
	}
	return sd_write(EXP_LBA, 1u, blk);
}

/* MBR entry 1 (start / size / type); entries 2..4 must be empty: *others_empty */
static int mbr_scan(uint32_t *start, uint32_t *size, uint32_t *type, int *others_empty)
{
	uint32_t i;

	if (sd_read(0u, 1u, blk) != 0 || blk[510] != 0x55u || blk[511] != 0xAAu)
		return 0;
	*type = blk[0x1BEu + 4u];
	*start = le32(blk + 0x1BEu + 8u);
	*size = le32(blk + 0x1BEu + 12u);
	*others_empty = 1;
	for (i = 1; i < 4u; i++) {
		const uint8_t *e = blk + 0x1BEu + i * 16u;

		if (e[4] || le32(e + 12) || le32(e + 8))
			*others_empty = 0;
	}
	return 1;
}

static int name_is(const char *a, const char *b)
{
	while (*a && *b) {
		char x = *a++, y = *b++;

		if (x >= 'a' && x <= 'z')
			x = (char)(x - 32);
		if (y >= 'a' && y <= 'z')
			y = (char)(y - 32);
		if (x != y)
			return 0;
	}
	return !*a && !*b;
}

/* E8: hidden / system entries Windows and macOS create on their own; everything else that is hidden is the user's */
static int junk_name(const char *n)
{
	static const char *const names[] = { "System Volume Information", "$RECYCLE.BIN", ".Spotlight-V100", ".fseventsd", ".Trashes", ".TemporaryItems",
	                                     ".DS_Store", "desktop.ini", "Thumbs.db" };
	uint32_t i;

	if (n[0] == '.' && n[1] == '_')
		return 1;                                               /* macOS AppleDouble "._name" */
	for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
		if (name_is(n, names[i]))
			return 1;
	return 0;
}

/* nothing but our own files on the volume */
static int exp_volume_is_ours(void)
{
	DIR dj;
	FILINFO fno;
	FRESULT fr;
	int ok = 1, k;

	for (k = 0; k < 2 && ok; k++) {
		for (fr = f_findfirst(&dj, &fno, k ? "0:/ET15C" : "0:/", "*"); fr == FR_OK && fno.fname[0]; fr = f_findnext(&dj, &fno)) {
			if ((fno.fattrib & (AM_HID | AM_SYS)) && junk_name(fno.fname))
				continue;
			if (k == 0 ? !((fno.fattrib & AM_DIR) ? name_is(fno.fname, "ET15C") : name_is(fno.fname, "README.TXT"))
			           : ((fno.fattrib & AM_DIR) || !(name_is(fno.fname, "OS.BIN") || name_is(fno.fname, "EXPAND.FLG")))) {
				ok = 0;
				break;
			}
		}
		f_closedir(&dj);
	}
	return ok;
}

/* 0 = nothing to do, 1 = a fresh expand, 2 = resume an interrupted one */
int store_expand_needed(void)
{
	uint32_t cap, start, size, type;
	int others;
	struct exp_state st;
	FILINFO fno;

	exp_locked = 0u;
	if (!card || !raw_ok || !mbr_scan(&start, &size, &type, &others) || start != PART_START_EXPECT || (type != 0x0Bu && type != 0x0Cu))
		return 0;
	if (!others) {                                                /* E2: the user has partitions of its own: never grow over them */
		if (exp_state_read(&st))
			(void)exp_state_write(0);                             /* a pending expand is void now */
		return 0;
	}
	if (exp_state_read(&st))
		return 2;
	if (!mounted || f_stat("0:/ET15C/EXPAND.FLG", &fno) != FR_OK || !exp_volume_is_ours())
		return 0;
	cap = sd_capacity();                                          /* E4: only now, when everything else already says yes */
	if (!cap)
		return 0;
	if (cap < start + size || cap - (start + size) < EXP_TAIL_MIN) {
		(void)f_unlink("0:/ET15C/EXPAND.FLG");                    /* the card is not bigger than the image: no more probing at every start */
		return 0;
	}
	return 1;
}

static int mbr_set_size(uint32_t newsize)
{
	uint32_t start, size, type;
	int others;

	if (!mbr_scan(&start, &size, &type, &others) || start != PART_START_EXPECT || !others)
		return -1;
	blk[0x1BEu + 4u] = 0x0Cu;
	put_le32(blk + 0x1BEu + 12u, newsize);
	return sd_write(0u, 1u, blk);
}

/* parks `total` bytes of the staged image at the slot and reads it back; 0 ok */
static int slot_write(uint32_t total, uint32_t crc)
{
	uint8_t *buf = (uint8_t *)(uintptr_t)EXP_BUF, *chk = (uint8_t *)(uintptr_t)EXP_BUF2;
	uint32_t n = (total + 511u) / 512u, c;

	if (sd_write(EXP_SLOT_LBA, n, buf) != 0)
		return -1;
	return read_os_raw(EXP_SLOT_LBA, EXP_SLOT_MAX, chk, &c) == total && c == crc ? 0 : -2;
}

static void exp_readme(void)
{
	FIL f;
	UINT bw;

	if (f_open(&f, "0:/README.TXT", FA_CREATE_ALWAYS | FA_WRITE) == FR_OK) {
		(void)f_write(&f, readme_txt, sizeof(readme_txt) - 1u, &bw);
		(void)f_close(&f);
	}
}

/* the volume is built and the state block is gone: the parked image has done its job, the volume is free */
static void exp_finish(const struct exp_state *st)
{
	uint32_t i;

	if (st->slot_lba) {
		for (i = 0; i < 128u; i++)
			((uint32_t *)(void *)blk)[i] = 0u;
		(void)sd_write(EXP_SLOT_LBA, 1u, blk);
	}
	exp_locked = 0u;
}

/* 0 ok, <0 failed (a state block that was written stays; -1..-9 nothing destructive happened yet) */
int store_expand_run(void)
{
	uint8_t *buf = (uint8_t *)(uintptr_t)EXP_BUF;
	MKFS_PARM opt = { FM_FAT32, 2, 0, 0, 0 };
	struct exp_state st;
	uint32_t cap, start, size, type, total = 0, crc = 0, newsize, i;
	int others, resume;
	FIL f;
	UINT bw;

	if (!card || !raw_ok)
		return -1;
	cap = sd_capacity();
	resume = exp_state_read(&st);
	exp_locked = (uint8_t)resume;                                /* a state block exists: the volume is not to be used until this run succeeds or abandons */
	if (resume && cap && cap != st.cap) {                        /* E9: another card (a dd copy of a half-expanded one): not ours to format */
		(void)exp_state_write(0);
		exp_locked = 0u;
		return 0;
	}
	if (!cap)
		return -2;
	if (!mbr_scan(&start, &size, &type, &others) || start != PART_START_EXPECT || !others)
		return -3;
	(void)store_boot_ok(1);                                      /* E5: this OS demonstrably booted - a long format must not count as a crash */
	if (resume) {
		uint32_t vt = mounted ? vbr_total(start) : 0u;
		int mine = mounted && vt == st.new_size;                 /* R5: the volume already has the NEW size: our own mkfs ran (at least its first write) */

		if (mine) {
			/* its root may hold stale data of an older card (not "foreign files"): the content check only makes sense for the OLD volume.
			 * A volume that is complete (OS.BIN is the staged image) only lacks the clearing of the state block: finish that, never format it again */
			if (read_os_file(buf, &crc) == st.os_len && crc == st.os_crc) {
				FILINFO fno;

				if (f_stat("0:/README.TXT", &fno) != FR_OK || fno.fsize != sizeof(readme_txt) - 1u)      /* (the cut came before / inside README.TXT) */
					exp_readme();
				if (exp_state_write(0) != 0)
					return -27;
				exp_finish(&st);
				return 0;
			}
		} else if (mounted && (vt != st.old_size || !exp_volume_is_ours())) {      /* E3: somebody put files on it meanwhile / another volume: leave it alone */
			(void)exp_state_write(0);
			exp_locked = 0u;
			return 0;
		}
		total = st.slot_lba ? read_os_raw(st.slot_lba, EXP_SLOT_MAX, buf, &crc) : read_os_raw(RAW_OS_LBA, RAW_OS_MAX, buf, &crc);
		if (total && crc != st.os_crc)
			total = 0u;
		if (!total && mounted && !mine) {                        /* the image cannot be restored and the old volume is still there: do not format it */
			(void)exp_state_write(0);
			exp_locked = 0u;
			return 0;
		}
		newsize = st.new_size;
	} else {
		uint32_t raw_crc, raw_total;
		uint8_t *chk = (uint8_t *)(uintptr_t)EXP_BUF2;

		if (cap < start + size || cap - (start + size) < EXP_TAIL_MIN || sd_read(cap - 1u, 1u, blk) != 0)   /* E4: the capacity must be real */
			return -4;
		if (!mounted || !exp_volume_is_ours())
			return -5;
		total = read_os_file(buf, &crc);                         /* the newest image: OS.BIN, else the raw copy */
		if (!total)
			total = read_os_raw(RAW_OS_LBA, RAW_OS_MAX, buf, &crc);
		if (!total)
			return -6;
		st.slot_lba = 0u;
		raw_total = read_os_raw(RAW_OS_LBA, RAW_OS_MAX, chk, &raw_crc);          /* E6: when the raw copy is something else (also only another header), park the newer image */
		if (!raw_total || raw_crc != crc || raw_total != total || memcmp(chk, buf, 512u) != 0) {
			if ((total - 512u + 511u) / 512u > EXP_SLOT_MAX || raw_claimed_blocks() > RAW_OS_MAX_FOR_SLOT)      /* R4: judged by the header block only */
				return -7;
			if (slot_write(total, crc) != 0)
				return -8;
			st.slot_lba = EXP_SLOT_LBA;
		}
		newsize = cap - start;
		st.cap = cap;
		st.old_size = size;
		st.new_size = newsize;
		st.os_len = total;
		st.os_crc = crc;
		if (exp_state_write(&st) != 0)
			return -9;
	}
	/* ---- from here on a failure keeps the state block (and locks the volume) ---- */
	exp_locked = 1u;
	if (store_idle_hook)
		store_idle_hook();
	f_mount(0, "0:", 0);
	mounted = 0u;
	if (mbr_set_size(newsize) != 0)
		return -20;
	opt.align = newsize >= 65536u ? 8192u : 0u;                  /* data area aligned to 4 MiB (the SD allocation unit) when there is room */
	if (f_mkfs("0:", &opt, (void *)(uintptr_t)EXP_WORK, EXP_WORK_LEN) != FR_OK) {      /* E5: 256 KiB work buffer */
		opt.align = 0u;
		if (f_mkfs("0:", &opt, (void *)(uintptr_t)EXP_WORK, EXP_WORK_LEN) != FR_OK)
			return -21;
	}
	if (f_mount(&fs, "0:", 1) != FR_OK)
		return -22;
	mounted = 1u;
	(void)f_setlabel("0:ET15C");
	if (f_mkdir("0:/ET15C") != FR_OK)
		return -23;
	if (total) {
		if (f_open(&f, "0:/ET15C/OS.BIN", FA_CREATE_ALWAYS | FA_WRITE) != FR_OK)
			return -24;
		for (i = 0; i < total; i += 4096u) {
			uint32_t n = total - i > 4096u ? 4096u : total - i;

			if (f_write(&f, buf + i, n, &bw) != FR_OK || bw != n) {
				f_close(&f);
				return -25;
			}
			if (store_idle_hook)
				store_idle_hook();
		}
		if (f_close(&f) != FR_OK)
			return -26;
	}
	exp_readme();
	if (exp_state_write(0) != 0)                                 /* done: the marker file is gone with the old volume, the state block too */
		return -27;
	exp_finish(&st);
	return 0;
}

/* ---------------------------------------------------------------- safe boot: the loader's boot-attempt record (loader/loader.c, LBA 2047) */
#define BC_LBA 2047u
#define BC_MAGIC 0x544F4F42u                              /* "BOOT" */

/* The OS tells the loader how well the session goes.
 * level 1: the main loop runs (~2 s) - the failed-start count goes (a long format at the first boot must not count as a crash);
 * level 2: healthy for minutes - the crash evidence (src bits 8..15, counted by the loader from the DRAM markers) goes, a healthy raw session lifts the
 *   blacklist (probation), a healthy OS.BIN ends its probation; level 3: an orderly power-off - everything of that goes at once.
 * The record only exists when the loader started us. */
int store_boot_ok(int level)
{
	uint32_t *w = (uint32_t *)(void *)blk, changed = 0u;

	if (!card || !raw_ok || sd_read(BC_LBA, 1u, blk) != 0 || w[0] != BC_MAGIC)
		return -1;
	if (w[5] != (w[0] ^ (w[1] * 3u) ^ (w[2] * 5u) ^ w[3] ^ (w[4] * 7u) ^ 0x5A5A5A5Au))
		return -2;
	if (level != 2 && w[1]) {                         /* the failed-start count */
		w[1] = 0u;
		changed = 1u;
	}
	if (level >= 2) {                                 /* healthy for minutes, or an orderly power-off: not just "the main loop came up" (R1) */
		if ((w[2] & 0xFu) == 2u && w[4]) {            /* a healthy raw-copy session: OS.BIN is no longer blacklisted, it gets one more start (probation) */
			w[4] = 0u;
			w[2] |= 0x10u;
			changed = 1u;
		} else if ((w[2] & 0xFu) == 1u && (w[2] & 0x10u)) {      /* OS.BIN ran healthily: probation over */
			w[2] &= ~0x10u;
			changed = 1u;
		}
		if (w[2] & 0xFF00u) {                         /* crashes after the main loop came up */
			w[2] &= ~0xFF00u;
			changed = 1u;
		}
	}
	if (!changed)
		return 0;
	w[5] = w[0] ^ (w[1] * 3u) ^ (w[2] * 5u) ^ w[3] ^ (w[4] * 7u) ^ 0x5A5A5A5Au;
	return sd_write(BC_LBA, 1u, blk) == 0 ? 0 : -3;
}
