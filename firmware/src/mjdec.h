#ifndef ET15C_MJDEC_H
#define ET15C_MJDEC_H

#include <stdint.h>

/* Baseline JPEG decoder for the camera's video player (vplay.c): 8-bit, three components, luma sampled 1x1 / 2x1 / 2x2 with
 * 1x1 chroma (the recorder writes 2x2 = 4:2:0), Huffman and quantisation tables from the stream, no restart markers, not
 * progressive. Decodes a few MCU rows per call straight into an ARGB8888 frame buffer, so a frame can be spread over several
 * main-loop passes. AAN integer IDCT (libjpeg jidctfst) with the scaling folded into the dequantisation, DC-only shortcuts. */
struct mjd_huff {
	uint16_t look[512];               /* 9-bit lookahead: (length << 8) | symbol, 0 = a longer code */
	int32_t maxcode[18], valoff[18];
	uint8_t vals[256];
};

struct mjd {
	const uint8_t *p, *end;
	uint32_t acc;
	int32_t nb;                       /* valid bits in acc (left aligned at bit 31) */
	int32_t qt[4][64];                /* dequantisation x AAN scale, natural order */
	struct mjd_huff hdc[2], hac[2];
	uint8_t cid[3], ch[3], cv[3], ctq[3], ctd[3], cta[3];
	uint32_t w, h, hmax, vmax, mcux, mcuy, row;
	int32_t pred[3];
	int err;
};

int mjd_begin(struct mjd *d, const uint8_t *jpg, uint32_t n);        /* headers up to SOS; 0 ok, <0 not supported / broken */
/* decode up to `rows` MCU rows; picture row r goes to dst row r - first (rows outside [first, first + out_h) are dropped), each
 * dst row `stride` pixels; 1 = frame complete, 0 = more to do, <0 = error */
int mjd_rows(struct mjd *d, uint32_t *dst, uint32_t stride, uint32_t first, uint32_t out_h, uint32_t rows);

#endif
