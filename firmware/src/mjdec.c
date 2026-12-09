/* Baseline JPEG decoder for the video player: see mjdec.h. */
#include "mjdec.h"

static const uint8_t zz[80] = {                                     /* zig-zag position -> natural index */
	0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
	12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
	35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
	58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
	63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63,   /* run-past-the-end guard */
};
static const uint16_t aan[64] = {                                   /* libjpeg aanscales (14-bit) */
	16384, 22725, 21407, 19266, 16384, 12873, 8867, 4520, 22725, 31521, 29692, 26722, 22725, 17855, 12299, 6270,
	21407, 29692, 27969, 25172, 21407, 16819, 11585, 5906, 19266, 26722, 25172, 22654, 19266, 15137, 10426, 5315,
	16384, 22725, 21407, 19266, 16384, 12873, 8867, 4520, 12873, 17855, 16819, 15137, 12873, 10114, 6967, 3552,
	8867, 12299, 11585, 10426, 8867, 6967, 4799, 2446, 4520, 6270, 5906, 5315, 4520, 3552, 2446, 1247,
};

static int32_t crr[256], cbb[256], cg_b[256], cg_r[256];          /* JFIF YCbCr -> RGB terms */
static uint8_t clip_t[1024];                                       /* x + 384 -> 0..255 */

static void tables(void)
{
	int32_t i;

	if (clip_t[1023])
		return;
	for (i = 0; i < 1024; i++)
		clip_t[i] = (uint8_t)(i < 384 ? 0 : i > 384 + 255 ? 255 : i - 384);
	for (i = 0; i < 256; i++) {
		int32_t x = i - 128;

		crr[i] = (91881 * x + 32768) >> 16;                     /* 1.40200 */
		cbb[i] = (116130 * x + 32768) >> 16;                    /* 1.77200 */
		cg_b[i] = -22554 * x;                                  /* -0.34414 << 16 */
		cg_r[i] = -46802 * x + 32768;                          /* -0.71414 << 16, rounding */
	}
}

static uint32_t be16(const uint8_t *p)
{
	return ((uint32_t)p[0] << 8) | p[1];
}

static int huff_build(struct mjd_huff *h, const uint8_t *bits, const uint8_t *vals, uint32_t nv)
{
	uint32_t l, i, k = 0, code = 0;

	for (i = 0; i < 512u; i++)
		h->look[i] = 0u;
	for (l = 1; l <= 16u; l++) {
		uint32_t n = bits[l - 1u];

		h->valoff[l] = (int32_t)k - (int32_t)code;
		for (i = 0; i < n; i++, k++, code++) {
			if (k >= nv || k >= 256u || code >= (1u << l))
				return -1;
			h->vals[k] = vals[k];
			if (l <= 9u) {
				uint32_t pre = code << (9u - l), cnt = 1u << (9u - l), j;

				for (j = 0; j < cnt; j++)
					h->look[pre + j] = (uint16_t)((l << 8) | vals[k]);
			}
		}
		h->maxcode[l] = n ? (int32_t)code - 1 : -1;
		code <<= 1;
	}
	h->maxcode[17] = 0x7FFFFFFF;
	return 0;
}

int mjd_begin(struct mjd *d, const uint8_t *j, uint32_t n)
{
	const uint8_t *p = j, *end = j + n;
	uint32_t have_sof = 0, i;

	tables();
	d->err = 0;
	if (n < 4u || p[0] != 0xFFu || p[1] != 0xD8u)
		return -1;
	p += 2;
	while (p + 4 <= end) {
		uint32_t m, len;

		if (p[0] != 0xFFu)
			return -2;
		m = p[1];
		if (m == 0xFFu) {
			p++;
			continue;
		}
		len = be16(p + 2);
		if (len < 2u || p + 2 + len > end)
			return -3;
		if (m == 0xDBu) {                                          /* DQT: one or more 8-bit tables */
			const uint8_t *q = p + 4, *qe = p + 2 + len;

			while (q + 65 <= qe) {
				uint32_t t = q[0] & 15u;

				if ((q[0] >> 4) || t > 3u)
					return -4;
				for (i = 0; i < 64u; i++)
					d->qt[t][zz[i]] = (int32_t)((q[1u + i] * (uint32_t)aan[zz[i]] + (1u << 11)) >> 12);
				q += 65;
			}
		} else if (m == 0xC4u) {                                   /* DHT */
			const uint8_t *q = p + 4, *qe = p + 2 + len;

			while (q + 17 <= qe) {
				uint32_t tc = q[0] >> 4, th = q[0] & 15u, nv = 0;

				for (i = 0; i < 16u; i++)
					nv += q[1u + i];
				if (tc > 1u || th > 1u || q + 17 + nv > qe)
					return -5;
				if (huff_build(tc ? &d->hac[th] : &d->hdc[th], q + 1, q + 17, nv) != 0)
					return -5;
				q += 17 + nv;
			}
		} else if (m == 0xC0u || m == 0xC1u) {                    /* SOF0 / SOF1 (baseline / extended Huffman, 8-bit) */
			if (p[4] != 8u || p[9] != 3u)
				return -6;
			d->h = be16(p + 5);
			d->w = be16(p + 7);
			for (i = 0; i < 3u; i++) {
				d->cid[i] = p[10 + 3 * i];
				d->ch[i] = p[11 + 3 * i] >> 4;
				d->cv[i] = p[11 + 3 * i] & 15u;
				d->ctq[i] = p[12 + 3 * i] & 3u;
			}
			if (d->ch[0] < 1u || d->ch[0] > 2u || d->cv[0] < 1u || d->cv[0] > 2u || d->ch[1] != 1u || d->cv[1] != 1u ||
			    d->ch[2] != 1u || d->cv[2] != 1u || !d->w || !d->h)
				return -6;
			d->hmax = d->ch[0];
			d->vmax = d->cv[0];
			d->mcux = (d->w + 8u * d->hmax - 1u) / (8u * d->hmax);
			d->mcuy = (d->h + 8u * d->vmax - 1u) / (8u * d->vmax);
			have_sof = 1u;
		} else if ((m >= 0xC2u && m <= 0xCFu && m != 0xC4u && m != 0xC8u && m != 0xCCu)) {
			return -7;                                             /* progressive / lossless / arithmetic */
		} else if (m == 0xDDu) {
			if (be16(p + 4))
				return -8;                                         /* restart intervals: never written by the recorder */
		} else if (m == 0xDAu) {                                   /* SOS */
			if (!have_sof || p[4] != 3u)
				return -9;
			for (i = 0; i < 3u; i++) {
				uint32_t k, id = p[5 + 2 * i];

				for (k = 0; k < 3u && d->cid[k] != id; k++)
					;
				if (k != i)
					return -9;                                     /* components in frame order only */
				d->ctd[i] = p[6 + 2 * i] >> 4;
				d->cta[i] = p[6 + 2 * i] & 15u;
				if (d->ctd[i] > 1u || d->cta[i] > 1u)
					return -9;
			}
			d->p = p + 2 + len;
			d->end = end;
			d->acc = 0u;
			d->nb = 0;
			d->pred[0] = d->pred[1] = d->pred[2] = 0;
			d->row = 0u;
			return 0;
		}
		p += 2 + len;
	}
	return -10;
}

/* ---- entropy decoding */
static inline void fill(struct mjd *d)
{
	while (d->nb <= 24) {
		uint32_t b = 0u;

		if (d->p < d->end) {
			b = *d->p;
			if (b == 0xFFu) {
				if (d->p + 1 < d->end && d->p[1] == 0u) {
					d->p += 2;                                     /* stuffed 0xFF 00 */
				} else {
					b = 0u;                                        /* a marker (EOI): from here on zeros */
					d->end = d->p;
				}
			} else {
				d->p++;
			}
		}
		d->acc |= b << (24 - d->nb);
		d->nb += 8;
	}
}

static inline uint32_t huff(struct mjd *d, const struct mjd_huff *h)
{
	uint32_t look, l;

	fill(d);
	look = h->look[d->acc >> 23];
	if (look) {
		l = look >> 8;
		d->acc <<= l;
		d->nb -= (int32_t)l;
		return look & 0xFFu;
	}
	for (l = 10; l <= 16u; l++) {
		int32_t code = (int32_t)(d->acc >> (32u - l));

		if (code <= h->maxcode[l]) {
			d->acc <<= l;
			d->nb -= (int32_t)l;
			return h->vals[(h->valoff[l] + code) & 255];
		}
	}
	d->err = 1;
	return 0u;
}

static inline int32_t receive(struct mjd *d, uint32_t s)            /* s magnitude bits, sign-extended (JPEG EXTEND) */
{
	uint32_t v;

	if (!s)
		return 0;
	fill(d);
	v = d->acc >> (32u - s);
	d->acc <<= s;
	d->nb -= (int32_t)s;
	return v < (1u << (s - 1u)) ? (int32_t)v - (int32_t)(1u << s) + 1 : (int32_t)v;
}

/* ---- AAN IDCT (jidctfst) of one dequantised block -> 8 x 8 samples */
#define F_1_082 277
#define F_1_414 362
#define F_1_847 473
#define F_2_613 669
#define M8(v, c) (((v) * (c)) >> 8)
#define CL(v) clip_t[((v) + 512) & 1023]                           /* + 128 (level shift), clamped; the mask keeps corrupt data in the table */

__attribute__((optimize("O3"))) static void idct(int32_t *c, uint8_t *out, uint32_t stride)
{
	int32_t ws[64], *w;
	uint32_t i;

	for (i = 0, w = ws; i < 8u; i++, c++, w++) {
		int32_t t0, t1, t2, t3, t4, t5, t6, t7, t10, t11, t12, t13, z5, z10, z11, z12, z13;

		if (!(c[8] | c[16] | c[24] | c[32] | c[40] | c[48] | c[56])) {
			w[0] = w[8] = w[16] = w[24] = w[32] = w[40] = w[48] = w[56] = c[0];
			continue;
		}
		t0 = c[0]; t1 = c[16]; t2 = c[32]; t3 = c[48];
		t10 = t0 + t2; t11 = t0 - t2;
		t13 = t1 + t3; t12 = M8(t1 - t3, F_1_414) - t13;
		t0 = t10 + t13; t3 = t10 - t13; t1 = t11 + t12; t2 = t11 - t12;
		t4 = c[8]; t5 = c[24]; t6 = c[40]; t7 = c[56];
		z13 = t6 + t5; z10 = t6 - t5; z11 = t4 + t7; z12 = t4 - t7;
		t7 = z11 + z13;
		t11 = M8(z11 - z13, F_1_414);
		z5 = M8(z10 + z12, F_1_847);
		t10 = M8(z12, F_1_082) - z5;
		t12 = M8(z10, -F_2_613) + z5;
		t6 = t12 - t7; t5 = t11 - t6; t4 = t10 + t5;
		w[0] = t0 + t7; w[56] = t0 - t7; w[8] = t1 + t6; w[48] = t1 - t6;
		w[16] = t2 + t5; w[40] = t2 - t5; w[32] = t3 + t4; w[24] = t3 - t4;
	}
	for (i = 0, w = ws; i < 8u; i++, w += 8, out += stride) {
		int32_t t0, t1, t2, t3, t4, t5, t6, t7, t10, t11, t12, t13, z5, z10, z11, z12, z13;
		if (!(w[1] | w[2] | w[3] | w[4] | w[5] | w[6] | w[7])) {
			uint8_t v = CL((w[0] + 16) >> 5);

			out[0] = out[1] = out[2] = out[3] = out[4] = out[5] = out[6] = out[7] = v;
			continue;
		}
		t10 = w[0] + w[4]; t11 = w[0] - w[4];
		t13 = w[2] + w[6]; t12 = M8(w[2] - w[6], F_1_414) - t13;
		t0 = t10 + t13; t3 = t10 - t13; t1 = t11 + t12; t2 = t11 - t12;
		z13 = w[5] + w[3]; z10 = w[5] - w[3]; z11 = w[1] + w[7]; z12 = w[1] - w[7];
		t7 = z11 + z13;
		t11 = M8(z11 - z13, F_1_414);
		z5 = M8(z10 + z12, F_1_847);
		t10 = M8(z12, F_1_082) - z5;
		t12 = M8(z10, -F_2_613) + z5;
		t6 = t12 - t7; t5 = t11 - t6; t4 = t10 + t5;
		out[0] = CL((t0 + t7 + 16) >> 5); out[7] = CL((t0 - t7 + 16) >> 5);
		out[1] = CL((t1 + t6 + 16) >> 5); out[6] = CL((t1 - t6 + 16) >> 5);
		out[2] = CL((t2 + t5 + 16) >> 5); out[5] = CL((t2 - t5 + 16) >> 5);
		out[4] = CL((t3 + t4 + 16) >> 5); out[3] = CL((t3 - t4 + 16) >> 5);
	}
}

/* one block of component c: entropy-decoded, dequantised, transformed into out (stride) */
__attribute__((optimize("O3"))) static void block(struct mjd *d, uint32_t c, uint8_t *out, uint32_t stride)
{
	int32_t co[64];
	const int32_t *q = d->qt[d->ctq[c]];
	const struct mjd_huff *ha = &d->hac[d->cta[c]];
	uint32_t k, s, rs;

	for (k = 0; k < 64u; k++)
		co[k] = 0;
	s = huff(d, &d->hdc[d->ctd[c]]);
	d->pred[c] += receive(d, s);
	co[0] = d->pred[c] * q[0];
	for (k = 1; k < 64u; k++) {
		rs = huff(d, ha);
		s = rs & 15u;
		if (s) {
			k += rs >> 4;
			if (k > 63u) {
				d->err = 1;
				break;
			}
			co[zz[k]] = receive(d, s) * q[zz[k]];
		} else if ((rs >> 4) == 15u) {
			k += 15u;
		} else {
			break;                                                 /* EOB */
		}
	}
	idct(co, out, stride);
}

int mjd_rows(struct mjd *d, uint32_t *dst, uint32_t stride, uint32_t first, uint32_t out_h, uint32_t rows)
{
	uint8_t yb[256], cb[64], cr[64];
	uint32_t mw = 8u * d->hmax, mh = 8u * d->vmax;

	while (rows-- && d->row < d->mcuy) {
		uint32_t mx, my = d->row;

		for (mx = 0; mx < d->mcux; mx++) {
			uint32_t bx, by, px, py;

			for (by = 0; by < d->vmax; by++)
				for (bx = 0; bx < d->hmax; bx++)
					block(d, 0u, yb + by * 8u * 16u + bx * 8u, 16u);
			block(d, 1u, cb, 8u);
			block(d, 2u, cr, 8u);
			if (d->err)
				return -1;
			for (py = 0; py < mh; py++) {
				uint32_t y = my * mh + py, x0 = mx * mw, n, hs = d->hmax - 1u;          /* hmax, vmax: 1 or 2 -> shifts, no divisions */
				uint32_t *o;
				const uint8_t *yr = yb + py * 16u, *cbr = cb + (py >> (d->vmax - 1u)) * 8u, *crr_ = cr + (py >> (d->vmax - 1u)) * 8u;

				if (y < first || y >= first + out_h || y >= d->h || x0 >= d->w)
					continue;
				o = dst + (y - first) * stride + x0;
				n = d->w - x0 < mw ? d->w - x0 : mw;
				for (px = 0; px < n; px += hs + 1u) {                                 /* the chroma terms once per sample */
					uint32_t ci = px >> hs, k;
					int32_t cbv = cbr[ci], crv = crr_[ci], rd = crr[crv], gd = (cg_b[cbv] + cg_r[crv]) >> 16, bd = cbb[cbv];

					for (k = 0; k <= hs && px + k < n; k++) {
						int32_t yy = yr[px + k] + 384;

						o[px + k] = 0xFF000000u | ((uint32_t)clip_t[yy + rd] << 16) | ((uint32_t)clip_t[yy + gd] << 8) | clip_t[yy + bd];
					}
				}
			}
		}
		d->row++;
	}
	return d->row >= d->mcuy ? 1 : 0;
}
