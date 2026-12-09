/* Fast baseline JPEG encoder for the screen recording: see mjpeg.h.
 *
 * Per 8x8 block: AAN forward DCT (5 multiplies per 8-point pass, libjpeg jfdctfst constants with 8 fraction bits), quantisation by a
 * 16-bit reciprocal that already contains the AAN output scaling (libjpeg jcdctmgr divisors for JDCT_IFAST). The quantiser walks the
 * coefficients in natural order and first compares each with the smallest magnitude that rounds to a non-zero level (one add and an
 * unsigned compare), so the multiply is only spent on the few coefficients that survive; those are stored in zig-zag order and marked
 * in a 63-bit occupancy mask. The Huffman coder then jumps from one non-zero coefficient to the next with CLZ on that mask (the run
 * lengths fall out of the bit distances), so the cost of a block follows its non-zero count, not its last position. Code and value
 * bits go out in one shift-or (code tables hold length << 16 | code), the output space is checked once per block. */
#include "mjpeg.h"

static const uint8_t zz[64] = {                                     /* zig-zag position -> natural index */
	0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
	12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
	35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
	58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};
static const uint8_t std_q[2][64] = {                               /* Annex K, natural order */
	{ 16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55, 14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22, 29, 51, 87, 80, 62,
	  18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92, 49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99 },
	{ 17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99, 99, 99, 99, 99,
	  99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99 },
};
static const uint16_t aan[64] = {                                   /* libjpeg aanscales: 16384 * s(u) * s(v) */
	16384, 22725, 21407, 19266, 16384, 12873, 8867, 4520, 22725, 31521, 29692, 26722, 22725, 17855, 12299, 6270,
	21407, 29692, 27969, 25172, 21407, 16819, 11585, 5906, 19266, 26722, 25172, 22654, 19266, 15137, 10426, 5315,
	16384, 22725, 21407, 19266, 16384, 12873, 8867, 4520, 12873, 17855, 16819, 15137, 12873, 10114, 6967, 3552,
	8867, 12299, 11585, 10426, 8867, 6967, 4799, 2446, 4520, 6270, 5906, 5315, 4520, 3552, 2446, 1247,
};
static const uint8_t dcl_bits[16] = { 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0 };
static const uint8_t dcc_bits[16] = { 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0 };
static const uint8_t dc_val[12] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
static const uint8_t acl_bits[16] = { 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7D };
static const uint8_t acl_val[162] = {
	0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08,
	0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
	0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
	0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
	0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6,
	0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
	0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa,
};
static const uint8_t acc_bits[16] = { 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77 };
static const uint8_t acc_val[162] = {
	0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91,
	0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
	0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58,
	0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
	0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4,
	0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
	0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa,
};

static const uint8_t izz[64] = {                                    /* natural index -> zig-zag position */
	0, 1, 5, 6, 14, 15, 27, 28, 2, 4, 7, 13, 16, 26, 29, 42, 3, 8, 12, 17, 25, 30, 41, 43, 9, 11, 18, 24, 31, 40, 44, 53,
	10, 19, 23, 32, 39, 45, 52, 54, 20, 22, 33, 38, 46, 51, 55, 60, 21, 34, 37, 47, 50, 56, 59, 61, 35, 36, 48, 49, 57, 58, 62, 63,
};

static struct {
	uint32_t quality;
	uint8_t dqt[2][64];                   /* zig-zag order, as written */
	uint16_t qb[2][64];                   /* natural order: thr - 1, thr = the smallest |x| with a non-zero level */
	uint16_t rcp[2][64];                  /* natural order: 2^16 / divisor */
	uint32_t dc[2][12];                   /* length << 16 | code */
	uint32_t ac[2][256];
} T;

static void huff(const uint8_t *bits, const uint8_t *val, uint32_t *tab)
{
	uint32_t c = 0, i, k, n = 0;

	for (i = 1; i <= 16u; i++) {
		for (k = 0; k < bits[i - 1u]; k++, n++)
			tab[val[n]] = i << 16 | c++;
		c <<= 1;
	}
}

void mj_setup(struct mj *m, uint32_t quality)
{
	uint32_t t, k, scale, rcp, thr;

	if (quality < 1u)
		quality = 1u;
	if (quality > 100u)
		quality = 100u;
	m->quality = quality;
	if (T.quality == quality)
		return;
	scale = quality < 50u ? 5000u / quality : 200u - quality * 2u;   /* libjpeg jpeg_quality_scaling */
	for (t = 0; t < 2u; t++)
		for (k = 0; k < 64u; k++) {
			uint32_t nat = zz[k], q = (std_q[t][nat] * scale + 50u) / 100u, div;

			if (q < 1u)
				q = 1u;
			if (q > 255u)
				q = 255u;
			T.dqt[t][k] = (uint8_t)q;
			div = (q * aan[nat] + (1u << 10)) >> 11;                 /* jcdctmgr: DESCALE(q * aanscale, CONST_BITS - 3) */
			if (div < 1u)
				div = 1u;
			rcp = (65536u + div / 2u) / div > 65535u ? 65535u : (65536u + div / 2u) / div;
			thr = (32768u + rcp - 1u) / rcp;                         /* (|x| * rcp + 32768) >> 16 >= 1  <=>  |x| >= thr */
			T.qb[t][nat] = (uint16_t)(thr - 1u);
			T.rcp[t][nat] = (uint16_t)rcp;
		}
	huff(dcl_bits, dc_val, T.dc[0]);
	huff(dcc_bits, dc_val, T.dc[1]);
	huff(acl_bits, acl_val, T.ac[0]);
	huff(acc_bits, acc_val, T.ac[1]);
	T.quality = quality;
}

/* ---- output */
static inline void put8(struct mj *m, uint32_t b)
{
	if (m->n < m->cap)
		m->buf[m->n++] = (uint8_t)b;
	else
		m->err = 1;
}

static void put16(struct mj *m, uint32_t v)
{
	put8(m, v >> 8);
	put8(m, v & 0xFFu);
}

static inline void bits(struct mj *m, uint32_t v, uint32_t n)          /* n <= 16 */
{
	m->acc = (m->acc << n) | (v & ((1u << n) - 1u));
	m->nb += n;
	while (m->nb >= 8u) {
		uint32_t b = (m->acc >> (m->nb - 8u)) & 0xFFu;

		m->nb -= 8u;
		if (m->n + 2u <= m->cap) {
			m->buf[m->n++] = (uint8_t)b;
			if (b == 0xFFu)
				m->buf[m->n++] = 0u;                                 /* byte stuffing */
		} else {
			m->err = 1;
		}
	}
}

static inline uint32_t cat(uint32_t v)                                /* magnitude category: bit length */
{
	return v ? 32u - (uint32_t)__builtin_clz(v) : 0u;
}

int mj_begin(struct mj *m, uint8_t *out, uint32_t cap, uint32_t w, uint32_t h)
{
	uint32_t t, i;
	static const uint8_t *const hb[4] = { dcl_bits, acl_bits, dcc_bits, acc_bits };
	static const uint8_t *const hv[4] = { dc_val, acl_val, dc_val, acc_val };
	static const uint8_t hn[4] = { 12, 162, 12, 162 }, hid[4] = { 0x00, 0x10, 0x01, 0x11 };

	m->buf = out;
	m->cap = cap;
	m->n = 0u;
	m->err = 0;
	m->acc = m->nb = 0u;
	m->pdc[0] = m->pdc[1] = m->pdc[2] = 0;
	m->w = w;
	m->h = h;
	m->mcux = (w + 15u) >> 4;
	m->mcuy = (h + 15u) >> 4;
	m->row = 0u;
	put16(m, 0xFFD8u);
	for (t = 0; t < 2u; t++) {
		put16(m, 0xFFDBu);
		put16(m, 67u);
		put8(m, t);
		for (i = 0; i < 64u; i++)
			put8(m, T.dqt[t][i]);
	}
	put16(m, 0xFFC0u);
	put16(m, 17u);
	put8(m, 8u);
	put16(m, h);
	put16(m, w);
	put8(m, 3u);
	put8(m, 1u); put8(m, 0x22u); put8(m, 0u);
	put8(m, 2u); put8(m, 0x11u); put8(m, 1u);
	put8(m, 3u); put8(m, 0x11u); put8(m, 1u);
	for (t = 0; t < 4u; t++) {
		put16(m, 0xFFC4u);
		put16(m, 2u + 1u + 16u + hn[t]);
		put8(m, hid[t]);
		for (i = 0; i < 16u; i++)
			put8(m, hb[t][i]);
		for (i = 0; i < hn[t]; i++)
			put8(m, hv[t][i]);
	}
	put16(m, 0xFFDAu);
	put16(m, 12u);
	put8(m, 3u);
	put8(m, 1u); put8(m, 0x00u);
	put8(m, 2u); put8(m, 0x11u);
	put8(m, 3u); put8(m, 0x11u);
	put8(m, 0u); put8(m, 63u); put8(m, 0u);
	return m->err ? -1 : 0;
}

/* ---- AAN forward DCT (jfdctfst), in place, rows then columns; output scaled as the reciprocals expect */
#define F_0_382 98
#define F_0_541 139
#define F_0_707 181
#define F_1_306 334
#define MUL8(v, c) (((v) * (c)) >> 8)

/* rows straight from the plane (8-bit samples), then columns; the level shift (-128) is folded into the DC term afterwards: the DC
 * output of this DCT is the plain sum of the 64 inputs, so sum(x - 128) = sum(x) - 8192 */
__attribute__((optimize("O3"))) static void fdct(const uint8_t *src, uint32_t stride, int32_t *d)
{
	int32_t t0, t1, t2, t3, t4, t5, t6, t7, t10, t11, t12, t13, z1, z2, z3, z4, z5, z11, z13;
	int32_t *p;
	uint32_t i;
	for (i = 0, p = d; i < 8u; i++, p += 8, src += stride) {
		int32_t s0 = src[0], s1 = src[1], s2 = src[2], s3 = src[3], s4 = src[4], s5 = src[5], s6 = src[6], s7 = src[7];

		t0 = s0 + s7; t7 = s0 - s7;
		t1 = s1 + s6; t6 = s1 - s6;
		t2 = s2 + s5; t5 = s2 - s5;
		t3 = s3 + s4; t4 = s3 - s4;
		t10 = t0 + t3; t13 = t0 - t3; t11 = t1 + t2; t12 = t1 - t2;
		p[0] = t10 + t11; p[4] = t10 - t11;
		z1 = MUL8(t12 + t13, F_0_707);
		p[2] = t13 + z1; p[6] = t13 - z1;
		t10 = t4 + t5; t11 = t5 + t6; t12 = t6 + t7;
		z5 = MUL8(t10 - t12, F_0_382);
		z2 = MUL8(t10, F_0_541) + z5;
		z4 = MUL8(t12, F_1_306) + z5;
		z3 = MUL8(t11, F_0_707);
		z11 = t7 + z3; z13 = t7 - z3;
		p[5] = z13 + z2; p[3] = z13 - z2; p[1] = z11 + z4; p[7] = z11 - z4;
	}
	for (i = 0, p = d; i < 8u; i++, p++) {
		t0 = p[0] + p[56]; t7 = p[0] - p[56];
		t1 = p[8] + p[48]; t6 = p[8] - p[48];
		t2 = p[16] + p[40]; t5 = p[16] - p[40];
		t3 = p[24] + p[32]; t4 = p[24] - p[32];
		t10 = t0 + t3; t13 = t0 - t3; t11 = t1 + t2; t12 = t1 - t2;
		p[0] = t10 + t11; p[32] = t10 - t11;
		z1 = MUL8(t12 + t13, F_0_707);
		p[16] = t13 + z1; p[48] = t13 - z1;
		t10 = t4 + t5; t11 = t5 + t6; t12 = t6 + t7;
		z5 = MUL8(t10 - t12, F_0_382);
		z2 = MUL8(t10, F_0_541) + z5;
		z4 = MUL8(t12, F_1_306) + z5;
		z3 = MUL8(t11, F_0_707);
		z11 = t7 + z3; z13 = t7 - z3;
		p[40] = z13 + z2; p[24] = z13 - z2; p[8] = z11 + z4; p[56] = z11 - z4;
	}
	d[0] -= 8192;
}

/* bits out: v < 2^n, at most 24 new bits (7 pending + 24 < 32); every completed byte is written, 0xFF stuffed */
#define PUT(v, n) do {                                                                \
		acc = (acc << (n)) | (v);                                             \
		nb += (n);                                                            \
		while (nb >= 8u) {                                                    \
			uint32_t b_;                                                  \
			nb -= 8u;                                                     \
			b_ = (acc >> nb) & 0xFFu;                                     \
			*o++ = (uint8_t)b_;                                           \
			if (b_ == 0xFFu)                                              \
				*o++ = 0u;                                            \
		}                                                                     \
	} while (0)

#define BLOCK_MAX 400u                        /* bytes one block can produce at most (63 x 26 bits + DC, all stuffed) */

/* one 8x8 block of a plane (samples 0..255) -> entropy-coded; t = table set (0 luma, 1 chroma); returns the new DC predictor */
__attribute__((optimize("O3"))) static int32_t block(struct mj *m, const uint8_t *src, uint32_t stride, uint32_t t, int32_t pred)
{
	int32_t d[64], q[64];
	const uint16_t *qb = T.qb[t], *rc = T.rcp[t];
	const uint32_t *ac = T.ac[t];
	uint32_t hi = 0u, lo = 0u, acc, nb, a, s, c;
	int32_t diff, x;
	uint8_t *o;

	fdct(src, stride, d);
	x = d[0];                                                          /* DC: always quantised */
	a = (uint32_t)(x < 0 ? -x : x);
	a = (a * rc[0] + 32768u) >> 16;
	q[0] = x < 0 ? -(int32_t)a : (int32_t)a;
	/* AC, unrolled: k and its zig-zag position are constants, |x| <= thr - 1 = b <=> x + b <= 2b (unsigned) costs an add and a compare */
#define QZ(k) do {                                                                              \
		int32_t x_ = d[k];                                                              \
		uint32_t b_ = qb[k];                                                            \
		if (__builtin_expect((uint32_t)(x_ + (int32_t)b_) > 2u * b_, 0)) {              \
			uint32_t a_ = ((uint32_t)(x_ < 0 ? -x_ : x_) * rc[k] + 32768u) >> 16;   \
			q[izz[k]] = x_ < 0 ? -(int32_t)a_ : (int32_t)a_;                         \
			if (izz[k] < 32u)                                                       \
				hi |= 0x80000000u >> izz[k];       /* bit 31 - z: zig-zag 1..31 */  \
			else                                                                    \
				lo |= 0x80000000u >> (izz[k] - 32u); /* bit 63 - z: 32..63 */       \
		}                                                                               \
	} while (0)
#define QZ8(k) QZ(k); QZ(k + 1); QZ(k + 2); QZ(k + 3); QZ(k + 4); QZ(k + 5); QZ(k + 6); QZ(k + 7)
	QZ(1); QZ(2); QZ(3); QZ(4); QZ(5); QZ(6); QZ(7);
	QZ8(8); QZ8(16); QZ8(24); QZ8(32); QZ8(40); QZ8(48); QZ8(56);
#undef QZ8
#undef QZ
	if (m->n + BLOCK_MAX > m->cap) {
		m->err = 1;
		return q[0];
	}
	acc = m->acc;
	nb = m->nb;
	o = m->buf + m->n;
	diff = q[0] - pred;
	a = (uint32_t)(diff < 0 ? -diff : diff);
	s = a ? 32u - (uint32_t)__builtin_clz(a) : 0u;
	c = T.dc[t][s];
	PUT(((c & 0xFFFFu) << s) | ((uint32_t)(diff < 0 ? diff - 1 : diff) & ((1u << s) - 1u)), (c >> 16) + s);
	{
		uint32_t prev = 0u, z, run;

		for (;;) {
			if (hi) {
				z = (uint32_t)__builtin_clz(hi);
				hi &= ~(0x80000000u >> z);
			} else if (lo) {
				z = 32u + (uint32_t)__builtin_clz(lo);
				lo &= ~(0x80000000u >> (z - 32u));
			} else {
				break;
			}
			run = z - prev - 1u;
			prev = z;
			while (run > 15u) {
				c = ac[0xF0];
				PUT(c & 0xFFFFu, c >> 16);
				run -= 16u;
			}
			x = q[z];
			a = (uint32_t)(x < 0 ? -x : x);
			s = 32u - (uint32_t)__builtin_clz(a);
			c = ac[(run << 4) | s];
			if ((c >> 16) + s <= 24u) {
				PUT(((c & 0xFFFFu) << s) | ((uint32_t)(x < 0 ? x - 1 : x) & ((1u << s) - 1u)), (c >> 16) + s);
			} else {
				PUT(c & 0xFFFFu, c >> 16);
				PUT((uint32_t)(x < 0 ? x - 1 : x) & ((1u << s) - 1u), s);
			}
		}
		if (prev < 63u) {
			c = ac[0x00];                                             /* EOB */
			PUT(c & 0xFFFFu, c >> 16);
		}
	}
	m->acc = acc;
	m->nb = nb;
	m->n = (uint32_t)(o - m->buf);
	return q[0];
}

int mj_rows(struct mj *m, const uint8_t *Y, uint32_t ys, const uint8_t *Cb, const uint8_t *Cr, uint32_t cs, uint32_t rows)
{
	while (rows-- && m->row < m->mcuy) {
		uint32_t mx, my = m->row;

		for (mx = 0; mx < m->mcux; mx++) {
			const uint8_t *y0 = Y + my * 16u * ys + mx * 16u;
			const uint8_t *c0 = Cb + my * 8u * cs + mx * 8u, *c1 = Cr + my * 8u * cs + mx * 8u;

			m->pdc[0] = block(m, y0, ys, 0u, m->pdc[0]);
			m->pdc[0] = block(m, y0 + 8u, ys, 0u, m->pdc[0]);
			m->pdc[0] = block(m, y0 + 8u * ys, ys, 0u, m->pdc[0]);
			m->pdc[0] = block(m, y0 + 8u * ys + 8u, ys, 0u, m->pdc[0]);
			m->pdc[1] = block(m, c0, cs, 1u, m->pdc[1]);
			m->pdc[2] = block(m, c1, cs, 1u, m->pdc[2]);
		}
		m->row++;
		if (m->err)
			return -1;
	}
	return m->row >= m->mcuy ? 1 : 0;
}

uint32_t mj_end(struct mj *m)
{
	if (m->nb)
		bits(m, 0x7Fu, 8u - m->nb);                                 /* pad with 1-bits */
	put16(m, 0xFFD9u);
	return m->err ? 0u : m->n;
}
