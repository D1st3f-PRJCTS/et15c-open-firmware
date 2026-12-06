/* FLIR-style radiometric JPEG writer / reader.
 *
 * File: SOI, APP0 JFIF, APP2 "ET15C" (private: stock FR03E metadata + real distance), APP1 "FLIR\0" chunks (the FFF block, big-endian
 * like FLIR cameras write it), COM (what the numbers mean), then DQT/SOF0/DHT/SOS/data/EOI = the thermal picture (palette as shown,
 * without any UI overlay).
 *
 * FFF block: header (0x40) "FFF\0" + directory (2 x 0x20) big-endian like the FLIR cameras write them in JPEG APP1; the records themselves
 * (CameraInfo type 0x20, RawData type 1 subtype 3 = PNG) are little-endian with the 0x0002 byte-order marker, as in real R-JPG files
 * (several readers hard-code that).
 * RawData = 192 x 256 16-bit grey PNG (stored deflate blocks), the counts in the byte order FLIR cameras use (low byte first, i.e.
 * the 16-bit samples read back by a PNG decoder are byte-swapped, readers undo that exactly as for real FLIR files).
 *
 * Temperature model (see tools/rjpg_gen.py): count c = PR1 / (PR2 * (exp(PB / (T + 273.15)) - PF)) - PO; the FLIR formula with
 * Emissivity = 1, ObjectDistance = 0 (transmission 1), IR window transmission 1 and reflected = atmospheric = ambient reduces to
 * T = PB / ln(PR1 / (PR2 * (c + PO)) + PF) - 273.15 and returns the module's temperature. The camera has already applied the real
 * emissivity / distance / compensation to its plane, so those are NOT stored in the FLIR tags (a reader would correct twice); they are
 * kept in the private segment and the COM text. */
#include "rjpg.h"
#include "rjpg_tab.h"

static void wr_be16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void wr_be32(uint8_t *p, uint32_t v) { wr_be16(p, v >> 16); wr_be16(p + 2, v); }
static void wr_le16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr_le32(uint8_t *p, uint32_t v) { wr_le16(p, v); wr_le16(p + 2, v >> 16); }
static uint32_t rd_be16(const uint8_t *p) { return ((uint32_t)p[0] << 8) | p[1]; }
static uint32_t rd_be32(const uint8_t *p) { return (rd_be16(p) << 16) | rd_be16(p + 2); }
static uint32_t rd_le16(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }

static void zero(uint8_t *p, uint32_t n)
{
	while (n--)
		*p++ = 0u;
}

static void copy(uint8_t *d, const uint8_t *s, uint32_t n)
{
	while (n--)
		*d++ = *s++;
}

/* ---------------------------------------------------------------- counts <-> module values */
uint16_t rjpg_to_count(uint32_t m)
{
	uint32_t k = m >> 6, f = m & 63u, a, b;

	if (k >= 1024u)
		return rj_planck[1024];
	a = rj_planck[k];
	b = rj_planck[k + 1u];
	return (uint16_t)(a + (((b - a) * f + 32u) >> 6));
}

uint16_t rjpg_to_mod(uint32_t c)
{
	uint32_t lo = 0, hi = 1024u, k, a, d;

	if (c <= rj_planck[0])
		return 0u;
	if (c >= rj_planck[1024])
		return 65535u;
	while (hi - lo > 1u) {                         /* rj_planck[lo] <= c < rj_planck[hi] */
		k = (lo + hi) >> 1;
		if (rj_planck[k] <= c)
			lo = k;
		else
			hi = k;
	}
	a = rj_planck[lo];
	d = rj_planck[lo + 1u] - a;
	if (!d)
		return (uint16_t)(lo << 6);
	k = (lo << 6) + (((c - a) * 64u + (d >> 1)) / d);
	return (uint16_t)(k > 65535u ? 65535u : k);
}

/* ---------------------------------------------------------------- stock metadata block */
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }

void rjpg_meta_build(uint8_t *m, const struct shot_in *in)
{
	uint32_t i, sum = 0;

	zero(m, 60u);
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

int rjpg_meta_parse(const uint8_t *m, struct shot *out)
{
	uint32_t i;

	if (!(m[0] == 'F' && m[1] == 'R' && m[2] == '0' && m[3] == '3' && m[4] == 'E'))
		return 0;
	out->range = m[0x20];
	out->units = m[0x21];
	out->emissivity = (uint16_t)rd_le16(m + 0x22);
	out->max_x10 = (int32_t)(rd_le16(m + 0x24) | (rd_le16(m + 0x26) << 16));
	out->min_x10 = (int32_t)(rd_le16(m + 0x28) | (rd_le16(m + 0x2A) << 16));
	out->ctr_x10 = (int32_t)(rd_le16(m + 0x2C) | (rd_le16(m + 0x2E) << 16));
	out->comp_x10 = (int16_t)(((int32_t)(rd_le16(m + 0x30) | (rd_le16(m + 0x32) << 16))) / 10);
	out->palette = m[0x34];
	for (i = 0; i < 6u; i++)
		out->dt[i] = m[0x35u + i];
	/* M12: a file from a PC / a damaged file must not feed absurd numbers into the UI text buffers (the stock checksum byte is not trusted: the stock
	 * firmware writes it with a stale accumulator) */
	if (out->max_x10 < -1500 || out->max_x10 > 20500 || out->min_x10 < -1500 || out->min_x10 > 20500 || out->ctr_x10 < -1500 ||
	    out->ctr_x10 > 20500 || out->palette > 14u || out->emissivity > 100u || out->range > 2u || out->units > 1u ||
	    out->comp_x10 < -2000 || out->comp_x10 > 2000)
		return 0;
	return 1;
}

int rjpg_priv_parse(const uint8_t *p, uint32_t n, struct shot *out)
{
	if (n < RJ_PRIV_LEN || p[0] != 'E' || p[1] != 'T' || p[2] != '1' || p[3] != '5' || p[4] != 'C' || p[5] != 0 || p[6] != 1u)
		return 0;
	return rjpg_meta_parse(p + 7, out);
}

/* ---------------------------------------------------------------- PNG pieces */
static uint32_t crc_upd(uint32_t crc, const uint8_t *p, uint32_t n)
{
	static const uint32_t t[16] = { 0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu, 0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
	                                0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu, 0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu };

	while (n--) {
		crc ^= *p++;
		crc = (crc >> 4) ^ t[crc & 15u];
		crc = (crc >> 4) ^ t[crc & 15u];
	}
	return crc;
}

#define PNG_RAW ((1u + RAW_W * 2u) * RAW_H)              /* filtered scanlines, 98560 B */

/* writes the PNG at p, returns its length; min/max = counts range */
static uint32_t png_build(uint8_t *p, const struct shot_in *in, uint32_t *cmin, uint32_t *cmax)
{
	static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	uint8_t *q, *idat;
	uint32_t y, x, a = 1u, b = 0u, i, n1, crc, lo = 65535u, hi = 0u, total;

	copy(p, sig, 8u);
	q = p + 8;
	wr_be32(q, 13u);
	copy(q + 4, (const uint8_t *)"IHDR", 4u);
	wr_be32(q + 8, RAW_W);
	wr_be32(q + 12, RAW_H);
	q[16] = 16u; q[17] = 0u; q[18] = 0u; q[19] = 0u; q[20] = 0u;
	crc = ~crc_upd(0xFFFFFFFFu, q + 4, 17u);
	wr_be32(q + 21, crc);
	q += 25;
	idat = q;                                         /* length, "IDAT", zlib stream, crc */
	q += 8;
	q[0] = 0x78u; q[1] = 0x01u;
	q += 2;
	{
		uint8_t *s = q + 5;                           /* the raw scanlines are produced contiguously, block headers go in afterwards */
		const uint8_t *pl = in->plane;

		for (y = 0; y < RAW_H; y++) {
			*s++ = 0u;                                /* filter: none */
			for (x = 0; x < RAW_W; x++) {
				uint32_t c = rjpg_to_count(rd_le16(pl));

				pl += 2;
				if (c < lo) lo = c;
				if (c > hi) hi = c;
				s[0] = (uint8_t)c;                    /* FLIR order: low byte first */
				s[1] = (uint8_t)(c >> 8);
				s += 2;
			}
		}
		n1 = 65535u;
		for (i = n1 + PNG_RAW - n1; i > n1; i--)      /* move the tail up by the second block header (5 bytes) */
			q[5u + i - 1u + 5u] = q[5u + i - 1u];
		q[0] = 0x00u; q[1] = 0xFFu; q[2] = 0xFFu; q[3] = 0x00u; q[4] = 0x00u;             /* block 1: not final, len 65535 */
		{
			uint32_t n2 = PNG_RAW - n1;
			uint8_t *h2 = q + 5u + n1;

			h2[0] = 0x01u;
			h2[1] = (uint8_t)n2; h2[2] = (uint8_t)(n2 >> 8);
			h2[3] = (uint8_t)~n2; h2[4] = (uint8_t)(~n2 >> 8);
		}
		for (i = 0; i < n1; i++) {
			a += q[5u + i];
			b += a;
			if ((i & 0x3FFu) == 0x3FFu) { a %= 65521u; b %= 65521u; }
		}
		for (i = 0; i < PNG_RAW - n1; i++) {
			a += q[5u + n1 + 5u + i];
			b += a;
			if ((i & 0x3FFu) == 0x3FFu) { a %= 65521u; b %= 65521u; }
		}
		a %= 65521u;
		b %= 65521u;
		q += 5u + n1 + 5u + (PNG_RAW - n1);
		wr_be32(q, (b << 16) | a);
		q += 4;
	}
	total = (uint32_t)(q - (idat + 8));
	wr_be32(idat, total);
	copy(idat + 4, (const uint8_t *)"IDAT", 4u);
	crc = ~crc_upd(0xFFFFFFFFu, idat + 4, total + 4u);
	wr_be32(q, crc);
	q += 4;
	wr_be32(q, 0u);
	copy(q + 4, (const uint8_t *)"IEND", 4u);
	wr_be32(q + 8, 0xAE426082u);
	q += 12;
	*cmin = lo;
	*cmax = hi;
	return (uint32_t)(q - p);
}

/* ---------------------------------------------------------------- FFF block */
static void put_str(uint8_t *p, const char *s, uint32_t max)
{
	uint32_t i;

	for (i = 0; i < max && s[i]; i++)
		p[i] = (uint8_t)s[i];
}

static uint32_t days_from_civil(uint32_t y, uint32_t m, uint32_t d)
{
	uint32_t era, yoe, doy, doe;

	y -= m <= 2u;
	era = y / 400u;
	yoe = y - era * 400u;
	doy = (153u * (m > 2u ? m - 3u : m + 9u) + 2u) / 5u + d - 1u;
	doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
	return era * 146097u + doe - 719468u;
}

#define CAM_OFF 0x80u
#define CAM_LEN 0x470u
#define RAW_OFF (CAM_OFF + CAM_LEN)

uint32_t rjpg_fff_build(uint8_t *buf, const struct shot_in *in)
{
	uint8_t *h = buf, *d = buf + 0x40, *c = buf + CAM_OFF, *r = buf + RAW_OFF;
	uint32_t pnglen, cmin, cmax, n, secs;

	zero(buf, RAW_OFF + 0x20u);
	pnglen = png_build(r + 0x20, in, &cmin, &cmax);
	n = RAW_OFF + 0x20u + pnglen;

	/* RawData record */
	wr_le16(r + 0x00, 2u);
	wr_le16(r + 0x02, RAW_W);
	wr_le16(r + 0x04, RAW_H);
	wr_le16(r + 0x0C, RAW_W - 1u);
	wr_le16(r + 0x10, RAW_H - 1u);

	/* CameraInfo record */
	wr_le16(c + 0x00, 2u);
	wr_le16(c + 0x02, RAW_W);
	wr_le16(c + 0x04, RAW_H);
	wr_le32(c + 0x0C, RAW_W - 1u);
	wr_le32(c + 0x10, RAW_H - 1u);
	wr_le32(c + 0x20, RJ_F_ONE);                 /* Emissivity 1: the plane is already compensated, see the file comment */
	wr_le32(c + 0x24, 0u);                       /* ObjectDistance 0 m */
	wr_le32(c + 0x28, RJ_F_K20);                 /* reflected apparent temperature = ambient (irrelevant at E = 1) */
	wr_le32(c + 0x2C, RJ_F_K20);                 /* atmospheric temperature */
	wr_le32(c + 0x30, RJ_F_K20);                 /* IR window temperature */
	wr_le32(c + 0x34, RJ_F_ONE);                 /* IR window transmission 1 */
	wr_le32(c + 0x3C, RJ_F_RH);
	wr_le32(c + 0x58, RJ_F_PR1);
	wr_le32(c + 0x5C, RJ_F_PB);
	wr_le32(c + 0x60, RJ_F_PF);
	wr_le32(c + 0x70, RJ_F_ATA1);
	wr_le32(c + 0x74, RJ_F_ATA2);
	wr_le32(c + 0x78, RJ_F_ATB1);
	wr_le32(c + 0x7C, RJ_F_ATB2);
	wr_le32(c + 0x80, RJ_F_ATX);
	wr_le32(c + 0x90, RJ_F_RMAX);
	wr_le32(c + 0x94, RJ_F_RMIN);
	wr_le32(c + 0x98, RJ_F_CLIPMAX);
	wr_le32(c + 0x9C, RJ_F_CLIPMIN);
	wr_le32(c + 0xA0, RJ_F_RMAX);
	wr_le32(c + 0xA4, RJ_F_RMIN);
	wr_le32(c + 0xA8, RJ_F_CLIPMAX);
	wr_le32(c + 0xAC, RJ_F_CLIPMIN);
	put_str(c + 0xD4, "ET15C", 32u);
	put_str(c + 0xF4, "ET15C", 16u);
	put_str(c + 0x114, "ET15C-FW", 16u);
	put_str(c + 0x170, "fixed", 32u);
	wr_le32(c + 0x1B4, RJ_F_FOV);
	wr_le32(c + 0x308, (uint32_t)(int32_t)RJ_PO);
	wr_le32(c + 0x30C, RJ_F_PR2);
	wr_le16(c + 0x310, cmin);
	wr_le16(c + 0x312, cmax);
	wr_le16(c + 0x338, (cmin + cmax) / 2u);
	wr_le16(c + 0x33C, cmax - cmin);
	wr_le16(c + 0x464, 25u);
	if (in->dt_ok) {                             /* DateTimeOriginal: unix seconds, milliseconds, time zone (minutes) */
		secs = days_from_civil(2000u + in->dt[0], in->dt[1], in->dt[2]) * 86400u + in->dt[3] * 3600u + in->dt[4] * 60u + in->dt[5];
		wr_le32(c + 0x384, secs);
	}

	/* header + directory */
	copy(h, (const uint8_t *)"FFF", 3u);
	put_str(h + 4, "ET15C", 16u);
	wr_be32(h + 0x14, 100u);
	wr_be32(h + 0x18, 0x40u);
	wr_be32(h + 0x1C, 2u);
	wr_be32(h + 0x20, 3u);
	wr_be16(d + 0x00, 0x20u);                    /* CameraInfo */
	wr_be16(d + 0x02, 1u);
	wr_be32(d + 0x04, 100u);
	wr_be32(d + 0x08, 1u);
	wr_be32(d + 0x0C, CAM_OFF);
	wr_be32(d + 0x10, CAM_LEN);
	d += 0x20;
	wr_be16(d + 0x00, 0x01u);                    /* RawData, subtype 3 = PNG */
	wr_be16(d + 0x02, 3u);
	wr_be32(d + 0x04, 100u);
	wr_be32(d + 0x08, 2u);
	wr_be32(d + 0x0C, RAW_OFF);
	wr_be32(d + 0x10, 0x20u + pnglen);
	return n;
}

int rjpg_fff_plane(const uint8_t *fff, uint32_t len, uint16_t *plane)
{
	uint32_t dir, cnt, i, off = 0, rl = 0, p, plen, got = 0, rowpos = 0, y = 0, x = 0, bleft = 0, final = 0;
	const uint8_t *png, *z = 0;
	uint32_t zlen = 0, zp = 0;

	if (len < 0x80u || fff[0] != 'F' || fff[1] != 'F' || fff[2] != 'F' || fff[3] != 0u || rd_be32(fff + 0x14) != 100u)
		return -1;
	dir = rd_be32(fff + 0x18);
	cnt = rd_be32(fff + 0x1C);
	if (cnt > 16u || dir + cnt * 0x20u > len)
		return -2;
	for (i = 0; i < cnt; i++) {
		const uint8_t *e = fff + dir + i * 0x20u;

		if (rd_be16(e) == 1u && rd_be16(e + 2) == 3u) {
			off = rd_be32(e + 0x0C);
			rl = rd_be32(e + 0x10);
		}
	}
	if (!off || rl < 0x20u + 64u || off + rl > len || rd_le16(fff + off + 2) != RAW_W || rd_le16(fff + off + 4) != RAW_H)
		return -3;
	png = fff + off + 0x20u;
	plen = rl - 0x20u;
	if (png[0] != 0x89 || png[1] != 'P')
		return -4;
	p = 8u;
	while (p + 12u <= plen) {                       /* find IHDR (check) and IDAT */
		uint32_t cl = rd_be32(png + p);

		if (p + 12u + cl > plen)
			return -5;
		if (png[p + 4] == 'I' && png[p + 5] == 'H') {
			if (cl != 13u || rd_be32(png + p + 8) != RAW_W || rd_be32(png + p + 12) != RAW_H || png[p + 16] != 16u || png[p + 17] != 0u ||
			    png[p + 20] != 0u)
				return -6;
		} else if (png[p + 4] == 'I' && png[p + 5] == 'D') {
			z = png + p + 8;
			zlen = cl;
			break;
		}
		p += 12u + cl;
	}
	if (!z || zlen < 8u || (z[0] & 0x0Fu) != 8u)
		return -7;
	zp = 2u;
	for (;;) {                                       /* stored blocks only */
		if (!bleft) {
			if (final)
				break;
			if (zp + 5u > zlen)
				return -8;
			if ((z[zp] & 0x06u) != 0u)
				return -9;                           /* compressed block: not written by this firmware */
			final = z[zp] & 1u;
			bleft = rd_le16(z + zp + 1u);
			zp += 5u;
			if (zp + bleft > zlen)
				return -8;
			continue;
		}
		{
			uint8_t b = z[zp++];

			bleft--;
			if (rowpos == 0u) {                      /* filter byte */
				if (b != 0u)
					return -10;
				rowpos = 1u;
			} else {
				static uint8_t lo;

				if (rowpos & 1u) {
					lo = b;
				} else {
					plane[y * RAW_W + x] = rjpg_to_mod((uint32_t)lo | ((uint32_t)b << 8));
					x++;
				}
				rowpos++;
				if (rowpos > RAW_W * 2u) {
					rowpos = 0u;
					x = 0u;
					y++;
					if (y == RAW_H)
						return 0;
				}
			}
			got++;
		}
	}
	(void)got;
	return y == RAW_H ? 0 : -11;
}

/* Exif APP1 (little-endian TIFF, IFD0 only): Make, Model, Orientation, Software, DateTime. Several FLIR readers insist on a Model that
 * contains "FLIR" before they apply the FLIR formula, so the model says what the file is: a FLIR-compatible radiometric JPEG. */
static uint32_t exif_build(uint8_t *b, const struct shot_in *in)
{
	static const char make[] = "Tooltop", model[] = "FLIR-compatible ET15C", sw[] = "ET15C OS";
	uint32_t n = in->dt_ok ? 5u : 4u, off = 8u + 2u + n * 12u + 4u, i;
	const char *str[3] = { make, model, sw };
	static const uint16_t tag[3] = { 0x010Fu, 0x0110u, 0x0131u };
	uint32_t slen[3], k = 0;

	zero(b, 8u + 2u + 5u * 12u + 4u + 96u);
	b[0] = 'I'; b[1] = 'I'; b[2] = 0x2A;
	put32(b + 4, 8u);
	put16(b + 8, n);
	for (i = 0; i < 3u; i++) {
		uint32_t l = 0;

		while (str[i][l])
			l++;
		slen[i] = l + 1u;
	}
	/* entries */
	{
		uint8_t *p = b + 10u;
		uint32_t pos = off;

		for (i = 0; i < 2u; i++, p += 12) {            /* Make, Model */
			put16(p, tag[i]); put16(p + 2, 2u); put32(p + 4, slen[i]); put32(p + 8, pos);
			copy(b + pos, (const uint8_t *)str[i], slen[i]);
			pos += slen[i];
		}
		put16(p, 0x0112u); put16(p + 2, 3u); put32(p + 4, 1u); put16(p + 8, 1u);          /* Orientation: top-left */
		p += 12;
		put16(p, tag[2]); put16(p + 2, 2u); put32(p + 4, slen[2]); put32(p + 8, pos);
		copy(b + pos, (const uint8_t *)str[2], slen[2]);
		pos += slen[2];
		p += 12;
		if (in->dt_ok) {                               /* DateTime "YYYY:MM:DD HH:MM:SS" */
			uint8_t *q = b + pos;
			uint32_t v[6] = { 2000u + in->dt[0], in->dt[1], in->dt[2], in->dt[3], in->dt[4], in->dt[5] };

			put16(p, 0x0132u); put16(p + 2, 2u); put32(p + 4, 20u); put32(p + 8, pos);
			q[0] = (uint8_t)('0' + v[0] / 1000u); q[1] = (uint8_t)('0' + v[0] / 100u % 10u); q[2] = (uint8_t)('0' + v[0] / 10u % 10u);
			q[3] = (uint8_t)('0' + v[0] % 10u); q[4] = ':';
			q[5] = (uint8_t)('0' + v[1] / 10u); q[6] = (uint8_t)('0' + v[1] % 10u); q[7] = ':';
			q[8] = (uint8_t)('0' + v[2] / 10u); q[9] = (uint8_t)('0' + v[2] % 10u); q[10] = ' ';
			q[11] = (uint8_t)('0' + v[3] / 10u); q[12] = (uint8_t)('0' + v[3] % 10u); q[13] = ':';
			q[14] = (uint8_t)('0' + v[4] / 10u); q[15] = (uint8_t)('0' + v[4] % 10u); q[16] = ':';
			q[17] = (uint8_t)('0' + v[5] / 10u); q[18] = (uint8_t)('0' + v[5] % 10u); q[19] = 0;
			pos += 20u;
		}
		k = pos;
	}
	return k;
}

/* ---------------------------------------------------------------- the file */
struct out {
	jpeg_sink_fn sink;
	void *ctx;
	uint8_t b[128];
	uint32_t n;
	int err;
};

static void o_flush(struct out *o)
{
	if (o->n && !o->err && o->sink(o->ctx, o->b, o->n) != 0)
		o->err = 1;
	o->n = 0;
}

static void o_put(struct out *o, const uint8_t *p, uint32_t n)
{
	if (o->n + n > sizeof(o->b))
		o_flush(o);
	if (n > sizeof(o->b)) {                          /* big block straight through */
		if (!o->err && o->sink(o->ctx, p, n) != 0)
			o->err = 1;
		return;
	}
	copy(o->b + o->n, p, n);
	o->n += n;
}

static uint8_t *dec(uint8_t *p, uint32_t v)
{
	uint32_t d = 1000000u;
	int started = 0;

	while (d) {
		uint32_t q = v / d;

		v -= q * d;
		if (q || started || d == 1u) {
			*p++ = (uint8_t)('0' + q);
			started = 1;
		}
		d /= 10u;
	}
	return p;
}

static uint8_t *cat(uint8_t *p, const char *s)
{
	while (*s)
		*p++ = (uint8_t)*s++;
	return p;
}

int rjpg_write(const struct shot_in *in, const uint32_t *argb, uint32_t w, uint32_t h, uint32_t stride, uint8_t *work, jpeg_sink_fn sink,
               void *ctx)
{
	struct out o;
	uint8_t t[200], ex[8 + 2 + 5 * 12 + 4 + 96 + 16];
	uint32_t exl;
	uint32_t n, nseg, i, pos = 0, chunk;
	static const uint8_t soi[2] = { 0xFF, 0xD8 };
	static const uint8_t jfif[18] = { 0xFF, 0xE0, 0, 16, 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0 };

	o.sink = sink;
	o.ctx = ctx;
	o.n = 0;
	o.err = 0;
	n = rjpg_fff_build(work, in);
	o_put(&o, soi, 2u);
	o_put(&o, jfif, 18u);
	/* APP1 Exif */
	exl = exif_build(ex + 10, in);
	ex[0] = 0xFF; ex[1] = 0xE1;
	wr_be16(ex + 2, 2u + 6u + exl);
	copy(ex + 4, (const uint8_t *)"Exif", 4u);
	ex[8] = 0; ex[9] = 0;
	o_put(&o, ex, 10u + exl);
	/* APP2 "ET15C" */
	t[0] = 0xFF; t[1] = 0xE2;
	wr_be16(t + 2, 2u + RJ_PRIV_LEN);
	copy(t + 4, (const uint8_t *)"ET15C", 6u);
	t[10] = 1u;
	rjpg_meta_build(t + 11, in);
	put16(t + 71, in->distance_cm);
	o_put(&o, t, 4u + RJ_PRIV_LEN);
	/* APP1 "FLIR" chunks */
	nseg = (n + 65524u) / 65525u;
	for (i = 0; i < nseg; i++) {
		chunk = n - pos > 65525u ? 65525u : n - pos;
		t[0] = 0xFF; t[1] = 0xE1;
		wr_be16(t + 2, 2u + 8u + chunk);
		copy(t + 4, (const uint8_t *)"FLIR", 4u);
		t[8] = 0u; t[9] = 1u; t[10] = (uint8_t)i; t[11] = (uint8_t)(nseg - 1u);
		o_put(&o, t, 12u);
		o_put(&o, work + pos, chunk);
		pos += chunk;
	}
	/* COM: what the numbers mean */
	{
		uint8_t cm[360], *c = cm + 4;
		uint32_t l;

		c = cat(c, "ET15C radiometric JPEG. RawThermalImage = 16-bit counts; the FLIR formula with the Planck tags gives the final "
		           "temperature (E=1, OD=0: emissivity, distance and compensation were applied in the camera, do not correct again). "
		           "Camera settings: emissivity=");
		c = dec(c, in->emissivity);
		c = cat(c, "% distance=");
		c = dec(c, in->distance_cm);
		c = cat(c, " cm");
		l = (uint32_t)(c - cm) - 2u;
		cm[0] = 0xFF; cm[1] = 0xFE;
		wr_be16(cm + 2, l);
		o_put(&o, cm, l + 2u);
	}
	o_flush(&o);
	if (o.err)
		return -1;
	if (jpeg_encode(argb, w, h, stride, sink, ctx) != 0)
		return -2;
	return 0;
}
