/* Small baseline JPEG encoder for the radiometric photos: 4:2:0, standard (Annex K) Huffman tables, tables of tools/rjpg_gen.py.
 * Forward DCT = the accurate integer "slow" LL&M algorithm (13-bit constants), output scaled by 8, quantised with reciprocals. */
#include "jpeg.h"
#include "rjpg_tab.h"

#define OBUF 4096u

struct enc {
	jpeg_sink_fn sink;
	void *ctx;
	uint8_t buf[OBUF];
	uint32_t n;
	uint32_t acc, nacc;
	int err;
	uint16_t code[4][256];
	uint8_t len[4][256];
};

static void flush(struct enc *e)
{
	if (e->n && !e->err && e->sink(e->ctx, e->buf, e->n) != 0)
		e->err = 1;
	e->n = 0;
}

static void put8(struct enc *e, uint32_t b)
{
	if (e->n >= OBUF)
		flush(e);
	e->buf[e->n++] = (uint8_t)b;
}

static void put16be(struct enc *e, uint32_t v)
{
	put8(e, v >> 8);
	put8(e, v);
}

static void put_bits(struct enc *e, uint32_t v, uint32_t n)
{
	if (!n)
		return;
	e->acc = (e->acc << n) | (v & ((1u << n) - 1u));
	e->nacc += n;
	while (e->nacc >= 8u) {
		uint32_t b = (e->acc >> (e->nacc - 8u)) & 0xFFu;

		put8(e, b);
		if (b == 0xFFu)
			put8(e, 0u);
		e->nacc -= 8u;
	}
}

static void build_huff(struct enc *e, uint32_t t, const uint8_t *bits, const uint8_t *vals)
{
	uint32_t code = 0, i, k, n = 0;

	for (i = 0; i < 256u; i++)
		e->len[t][i] = 0u;
	for (i = 1; i <= 16u; i++) {
		for (k = 0; k < bits[i - 1u]; k++) {
			e->code[t][vals[n]] = (uint16_t)code;
			e->len[t][vals[n]] = (uint8_t)i;
			code++;
			n++;
		}
		code <<= 1;
	}
}

static void put_marker(struct enc *e, uint32_t m, uint32_t len)
{
	put8(e, 0xFFu);
	put8(e, m);
	put16be(e, len);
}

static void put_dht(struct enc *e, uint32_t tc_th, const uint8_t *bits, const uint8_t *vals, uint32_t nv)
{
	uint32_t i;

	put_marker(e, 0xC4u, 2u + 1u + 16u + nv);
	put8(e, tc_th);
	for (i = 0; i < 16u; i++)
		put8(e, bits[i]);
	for (i = 0; i < nv; i++)
		put8(e, vals[i]);
}

/* ---- forward DCT (jfdctint) */
#define CB 13
#define P1 2
#define DESC(x, n) (((x) + (1 << ((n) - 1))) >> (n))

static void fdct(int32_t *d)
{
	int32_t t0, t1, t2, t3, t4, t5, t6, t7, t10, t11, t12, t13, z1, z2, z3, z4, z5;
	int32_t *p;
	uint32_t i;

	for (i = 0, p = d; i < 8u; i++, p += 8) {
		t0 = p[0] + p[7]; t7 = p[0] - p[7];
		t1 = p[1] + p[6]; t6 = p[1] - p[6];
		t2 = p[2] + p[5]; t5 = p[2] - p[5];
		t3 = p[3] + p[4]; t4 = p[3] - p[4];
		t10 = t0 + t3; t13 = t0 - t3;
		t11 = t1 + t2; t12 = t1 - t2;
		p[0] = (t10 + t11) << P1;
		p[4] = (t10 - t11) << P1;
		z1 = (t12 + t13) * 4433;
		p[2] = DESC(z1 + t13 * 6270, CB - P1);
		p[6] = DESC(z1 - t12 * 15137, CB - P1);
		z1 = t4 + t7; z2 = t5 + t6; z3 = t4 + t6; z4 = t5 + t7;
		z5 = (z3 + z4) * 9633;
		t4 *= 2446; t5 *= 16819; t6 *= 25172; t7 *= 12299;
		z1 *= -7373; z2 *= -20995; z3 *= -16069; z4 *= -3196;
		z3 += z5; z4 += z5;
		p[7] = DESC(t4 + z1 + z3, CB - P1);
		p[5] = DESC(t5 + z2 + z4, CB - P1);
		p[3] = DESC(t6 + z2 + z3, CB - P1);
		p[1] = DESC(t7 + z1 + z4, CB - P1);
	}
	for (i = 0, p = d; i < 8u; i++, p++) {
		t0 = p[0] + p[56]; t7 = p[0] - p[56];
		t1 = p[8] + p[48]; t6 = p[8] - p[48];
		t2 = p[16] + p[40]; t5 = p[16] - p[40];
		t3 = p[24] + p[32]; t4 = p[24] - p[32];
		t10 = t0 + t3; t13 = t0 - t3;
		t11 = t1 + t2; t12 = t1 - t2;
		p[0] = DESC(t10 + t11, P1);
		p[32] = DESC(t10 - t11, P1);
		z1 = (t12 + t13) * 4433;
		p[16] = DESC(z1 + t13 * 6270, CB + P1);
		p[48] = DESC(z1 - t12 * 15137, CB + P1);
		z1 = t4 + t7; z2 = t5 + t6; z3 = t4 + t6; z4 = t5 + t7;
		z5 = (z3 + z4) * 9633;
		t4 *= 2446; t5 *= 16819; t6 *= 25172; t7 *= 12299;
		z1 *= -7373; z2 *= -20995; z3 *= -16069; z4 *= -3196;
		z3 += z5; z4 += z5;
		p[56] = DESC(t4 + z1 + z3, CB + P1);
		p[40] = DESC(t5 + z2 + z4, CB + P1);
		p[24] = DESC(t6 + z2 + z3, CB + P1);
		p[8] = DESC(t7 + z1 + z4, CB + P1);
	}
}

static uint32_t nbits(uint32_t v)
{
	uint32_t n = 0;

	while (v) {
		n++;
		v >>= 1;
	}
	return n;
}

/* quantise, then Huffman-code one block; returns the new DC predictor */
static int32_t enc_block(struct enc *e, int32_t *d, const uint16_t *rcp, uint32_t dct, uint32_t act, int32_t pred)
{
	int32_t q[64];
	uint32_t i, run = 0, s;
	int32_t v, diff;

	fdct(d);
	for (i = 0; i < 64u; i++) {
		v = d[i];
		if (v < 0)
			q[i] = -(int32_t)((((uint32_t)(-v)) * rcp[i] + (1u << 17)) >> 18);
		else
			q[i] = (int32_t)(((uint32_t)v * rcp[i] + (1u << 17)) >> 18);
	}
	diff = q[0] - pred;
	v = diff < 0 ? -diff : diff;
	s = nbits((uint32_t)v);
	put_bits(e, e->code[dct][s], e->len[dct][s]);
	put_bits(e, (uint32_t)(diff < 0 ? diff - 1 : diff), s);
	for (i = 1; i < 64u; i++) {
		v = q[rj_zz[i]];
		if (!v) {
			run++;
			continue;
		}
		while (run > 15u) {
			put_bits(e, e->code[act][0xF0], e->len[act][0xF0]);
			run -= 16u;
		}
		s = nbits((uint32_t)(v < 0 ? -v : v));
		put_bits(e, e->code[act][(run << 4) | s], e->len[act][(run << 4) | s]);
		put_bits(e, (uint32_t)(v < 0 ? v - 1 : v), s);
		run = 0;
	}
	if (run)
		put_bits(e, e->code[act][0x00], e->len[act][0x00]);
	return q[0];
}

static struct enc E;

int jpeg_encode(const uint32_t *argb, uint32_t w, uint32_t h, uint32_t stride, jpeg_sink_fn sink, void *ctx)
{
	struct enc *e = &E;
	uint32_t i, mx, my, mcux = (w + 15u) >> 4, mcuy = (h + 15u) >> 4;
	int32_t pred[3] = { 0, 0, 0 };
	int32_t Y[4][64], Cb[64], Cr[64];

	e->sink = sink;
	e->ctx = ctx;
	e->n = 0u;
	e->acc = 0u;
	e->nacc = 0u;
	e->err = 0;
	build_huff(e, 0, rj_dcl_bits, rj_dcl_val);
	build_huff(e, 1, rj_acl_bits, rj_acl_val);
	build_huff(e, 2, rj_dcc_bits, rj_dcc_val);
	build_huff(e, 3, rj_acc_bits, rj_acc_val);

	put_marker(e, 0xDBu, 2u + 65u);
	put8(e, 0x00u);
	for (i = 0; i < 64u; i++)
		put8(e, rj_dqt_l[i]);
	put_marker(e, 0xDBu, 2u + 65u);
	put8(e, 0x01u);
	for (i = 0; i < 64u; i++)
		put8(e, rj_dqt_c[i]);
	put_marker(e, 0xC0u, 17u);
	put8(e, 8u);
	put16be(e, h);
	put16be(e, w);
	put8(e, 3u);
	put8(e, 1u); put8(e, 0x22u); put8(e, 0u);
	put8(e, 2u); put8(e, 0x11u); put8(e, 1u);
	put8(e, 3u); put8(e, 0x11u); put8(e, 1u);
	put_dht(e, 0x00u, rj_dcl_bits, rj_dcl_val, sizeof(rj_dcl_val));
	put_dht(e, 0x10u, rj_acl_bits, rj_acl_val, sizeof(rj_acl_val));
	put_dht(e, 0x01u, rj_dcc_bits, rj_dcc_val, sizeof(rj_dcc_val));
	put_dht(e, 0x11u, rj_acc_bits, rj_acc_val, sizeof(rj_acc_val));
	put_marker(e, 0xDAu, 12u);
	put8(e, 3u);
	put8(e, 1u); put8(e, 0x00u);
	put8(e, 2u); put8(e, 0x11u);
	put8(e, 3u); put8(e, 0x11u);
	put8(e, 0u); put8(e, 63u); put8(e, 0u);

	for (my = 0; my < mcuy; my++) {
		for (mx = 0; mx < mcux; mx++) {
			uint32_t bx, by;

			for (by = 0; by < 16u; by++) {
				uint32_t yy = my * 16u + by;
				const uint32_t *row;

				if (yy >= h)
					yy = h - 1u;
				row = argb + yy * stride;
				for (bx = 0; bx < 16u; bx++) {
					uint32_t xx = mx * 16u + bx, p, yv;

					if (xx >= w)
						xx = w - 1u;
					p = row[xx];
					yv = (19595u * ((p >> 16) & 0xFFu) + 38470u * ((p >> 8) & 0xFFu) + 7471u * (p & 0xFFu) + 32768u) >> 16;
					Y[((by >> 3) << 1) | (bx >> 3)][((by & 7u) << 3) | (bx & 7u)] = (int32_t)yv - 128;
				}
			}
			/* chroma: average the 2 x 2 RGB block first */
			for (by = 0; by < 8u; by++) {
				for (bx = 0; bx < 8u; bx++) {
					uint32_t sr = 0, sg = 0, sb = 0, k;

					for (k = 0; k < 4u; k++) {
						uint32_t yy = my * 16u + by * 2u + (k >> 1), xx = mx * 16u + bx * 2u + (k & 1u), p;

						if (yy >= h)
							yy = h - 1u;
						if (xx >= w)
							xx = w - 1u;
						p = argb[yy * stride + xx];
						sr += (p >> 16) & 0xFFu;
						sg += (p >> 8) & 0xFFu;
						sb += p & 0xFFu;
					}
					/* sums of 4 samples: coefficients / 4 */
					Cb[by * 8u + bx] = (int32_t)((-11059 * (int32_t)sr - 21709 * (int32_t)sg + 32768 * (int32_t)sb + (1 << 17)) >> 18);
					Cr[by * 8u + bx] = (int32_t)((32768 * (int32_t)sr - 27439 * (int32_t)sg - 5329 * (int32_t)sb + (1 << 17)) >> 18);
				}
			}
			for (i = 0; i < 4u; i++)
				pred[0] = enc_block(e, Y[i], rj_rcp_l, 0u, 1u, pred[0]);
			pred[1] = enc_block(e, Cb, rj_rcp_c, 2u, 3u, pred[1]);
			pred[2] = enc_block(e, Cr, rj_rcp_c, 2u, 3u, pred[2]);
			if (e->err)
				return -1;
		}
	}
	if (e->nacc)
		put_bits(e, 0x7Fu, 8u - e->nacc);                 /* pad with 1-bits */
	put8(e, 0xFFu);
	put8(e, 0xD9u);
	flush(e);
	return e->err ? -1 : 0;
}
