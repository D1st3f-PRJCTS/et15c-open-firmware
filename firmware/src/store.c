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

#define SET_MAGIC 0x31305345u            /* "ES01" */
#define BMP_PIX_OFF 0x42u
#define BMP_META_OFF 0x4B042u
#define BMP_PLANE_OFF 0x4B07Eu
#define BMP_FILE_SIZE (BMP_PLANE_OFF + RAW_W * RAW_H * 2u)

static FATFS fs;
static uint8_t mounted, card;
static uint8_t blk[512] __attribute__((aligned(4)));
static uint8_t iobuf[4096] __attribute__((aligned(4)));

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

	if (!card)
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

static void meta_build(uint8_t *m, const struct shot_in *in)
{
	uint32_t i, sum = 0;

	for (i = 0; i < 60u; i++)
		m[i] = 0u;
	m[0] = 'F'; m[1] = 'R'; m[2] = '0'; m[3] = '3'; m[4] = 'E';
	put16(m + 0x10, 200u);
	put16(m + 0x12, 60u);
	put16(m + 0x14, 320u);
	put16(m + 0x16, 480u);
	put16(m + 0x1C, RAW_W);
	put16(m + 0x1E, RAW_H);
	m[0x20] = in->range;
	m[0x21] = in->units;
	put16(m + 0x22, in->emissivity);
	put32(m + 0x24, (uint32_t)in->max_x10);
	put32(m + 0x28, (uint32_t)in->min_x10);
	put32(m + 0x2C, (uint32_t)in->ctr_x10);
	put32(m + 0x30, (uint32_t)((int32_t)in->comp_x10 * 10));
	m[0x34] = in->palette;
	for (i = 0; i < 6u; i++)
		m[0x35u + i] = in->dt[i];
	for (i = 0; i < 0x3Bu; i++)
		sum += m[i];
	m[0x3B] = (uint8_t)sum;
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

/* the `max` newest (highest-numbered) photos in ascending order, *total = how many exist in all */
int store_photo_list(uint32_t *nums, uint32_t max, uint32_t *total)
{
	DIR dj;
	FILINFO fno;
	uint32_t n = 0, cnt = 0, v, i;
	FRESULT fr;

	*total = 0u;
	if (!mounted)
		return -1;
	for (fr = f_findfirst(&dj, &fno, PHOTO_DIR, "ir*.bmp"); fr == FR_OK && fno.fname[0]; fr = f_findnext(&dj, &fno)) {
		if (!parse_num(fno.fname, &v))
			continue;
		cnt++;
		if (!max)
			continue;
		if (n < max) {
			i = n++;
		} else if (v < nums[0]) {
			continue;                                       /* older than everything kept */
		} else {
			for (i = 0; i + 1u < n; i++)                    /* drop the oldest kept entry */
				nums[i] = nums[i + 1u];
			i = n - 1u;
		}
		while (i > 0 && nums[i - 1u] > v) {
			nums[i] = nums[i - 1u];
			i--;
		}
		nums[i] = v;
	}
	f_closedir(&dj);
	*total = cnt;
	return (int)n;
}

static uint32_t next_number(void)
{
	DIR dj;
	FILINFO fno;
	uint32_t best = 0, v;
	FRESULT fr;

	for (fr = f_findfirst(&dj, &fno, PHOTO_DIR, "ir*.bmp"); fr == FR_OK && fno.fname[0]; fr = f_findnext(&dj, &fno))
		if (parse_num(fno.fname, &v) && v > best)
			best = v;
	f_closedir(&dj);
	return best + 1u;
}

int store_photo_save(const struct shot_in *in, uint32_t *num)
{
	FIL f;
	char path[40];
	uint32_t n, y, k, got = 0;
	UINT bw;
	uint8_t hdr[0x42u];
	uint8_t meta[60];
	FRESULT fr;

	if (!mounted)
		return -1;
	/* the thermal layer is written by the DEFE (DMA): the CPU must not read stale cache lines of an earlier frame (device: hatched
	 * blocks where the UI chips blend into the picture) */
	dcache_inv_range(fb_therm_front_addr(), THERM_W * THERM_H * 4u);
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
	meta_build(meta, in);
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

int store_photo_load(uint32_t num, struct shot *out)
{
	FIL f;
	char path[40];
	uint8_t m[60];
	UINT br;
	uint32_t k, i;

	if (!mounted)
		return -1;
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
	if (m[0] == 'F' && m[1] == 'R' && m[2] == '0' && m[3] == '3' && m[4] == 'E') {
		out->meta_ok = 1u;
		out->range = m[0x20];
		out->units = m[0x21];
		out->emissivity = (uint16_t)(m[0x22] | (m[0x23] << 8));
		out->max_x10 = (int32_t)(m[0x24] | (m[0x25] << 8) | (m[0x26] << 16) | ((uint32_t)m[0x27] << 24));
		out->min_x10 = (int32_t)(m[0x28] | (m[0x29] << 8) | (m[0x2A] << 16) | ((uint32_t)m[0x2B] << 24));
		out->ctr_x10 = (int32_t)(m[0x2C] | (m[0x2D] << 8) | (m[0x2E] << 16) | ((uint32_t)m[0x2F] << 24));
		out->comp_x10 = (int16_t)(((int32_t)(m[0x30] | (m[0x31] << 8) | (m[0x32] << 16) | ((uint32_t)m[0x33] << 24))) / 10);
		out->palette = m[0x34];
		for (i = 0; i < 6u; i++)
			out->dt[i] = m[0x35u + i];
	}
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

int store_photo_delete(uint32_t num)
{
	char path[40];

	if (!mounted)
		return -1;
	path_of(path, num);
	return f_unlink(path) == FR_OK ? 0 : -2;
}

/* files only: every ir<N>.bmp in the photo folder, never a format */
int store_photo_delete_all(void)
{
	DIR dj;
	FILINFO fno;
	uint32_t v, guard;
	char path[40];

	if (!mounted)
		return -1;
	for (guard = 0; guard < 100000u; guard++) {
		if (f_findfirst(&dj, &fno, PHOTO_DIR, "ir*.bmp") != FR_OK || !fno.fname[0]) {
			f_closedir(&dj);
			return 0;
		}
		f_closedir(&dj);
		if (!parse_num(fno.fname, &v))
			return -2;
		path_of(path, v);
		if (f_unlink(path) != FR_OK)
			return -3;
	}
	return -4;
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

	if (!card || sd_read(0u, 1u, blk) != 0)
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

	if (!card)
		return -1;
	for (i = 0u; i < 2048u / 4u; i++)
		lutbuf[i] = 0u;
	for (p = 0u; p < 15u; p++)
		for (i = 0u; i < 64u; i++)
			d[p * 64u + i] = (mask & (1u << p)) ? lut[p][i] : 0u;
	lutbuf[0] = LUT_MAGIC;
	lutbuf[1] = 1u;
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
	if (lutbuf[0] != LUT_MAGIC || lutbuf[1] != 1u || lutbuf[3] != crc32((const uint8_t *)lutbuf + 16u, 15u * 128u))
		return -2;
	*mask = lutbuf[2] & 0x7FFFu;
	for (p = 0u; p < 15u; p++)
		for (i = 0u; i < 64u; i++)
			lut[p][i] = d[p * 64u + i];
	return 0;
}
