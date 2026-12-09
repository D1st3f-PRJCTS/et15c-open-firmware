#ifndef ET15C_MJPEG_H
#define ET15C_MJPEG_H

#include <stdint.h>

/* Fast baseline JPEG encoder for the screen recording (rec.c): YCbCr 4:2:0 planes in (the caller composes and converts), a frame
 * is encoded a few MCU rows per call so the main loop never stalls, output into a caller buffer. AAN integer DCT (libjpeg
 * jfdctfst) with its scaling folded into the quantiser reciprocals, standard (Annex K) Huffman tables written into every frame
 * (MJPEG in AVI then decodes everywhere), no libc. */
struct mj {
	uint8_t *buf;
	uint32_t cap, n;
	int err;
	uint32_t acc, nb;                 /* bit buffer: nb bits pending in acc */
	int32_t pdc[3];
	uint32_t w, h, mcux, mcuy, row;
	uint32_t quality;
};

void mj_setup(struct mj *m, uint32_t quality);                       /* 1..100, tables built once per quality */
int mj_begin(struct mj *m, uint8_t *out, uint32_t cap, uint32_t w, uint32_t h);   /* SOI, DQT, SOF0, DHT, SOS; 0 ok */
/* encode up to `rows` MCU rows (16 picture rows each); Y: stride ys bytes, Cb / Cr: half width and height, stride cs; planes cover
 * the padded size (MCU multiples). 1 = the frame is complete, 0 = more rows to do, -1 = the output buffer is full */
int mj_rows(struct mj *m, const uint8_t *Y, uint32_t ys, const uint8_t *Cb, const uint8_t *Cr, uint32_t cs, uint32_t rows);
uint32_t mj_end(struct mj *m);                                       /* bit padding + EOI; the size, 0 on overflow */

#endif
