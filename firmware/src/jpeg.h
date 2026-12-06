#ifndef ET15C_JPEG_H
#define ET15C_JPEG_H

#include <stdint.h>

/* Baseline JPEG encoder (YCbCr 4:2:0, standard Huffman tables, quality RJ_QUALITY), integer only, no libc.
 * Writes DQT, SOF0, DHT, SOS, the entropy-coded data and EOI (the caller writes SOI and the APPn segments).
 * argb: w * h pixels 0x??RRGGBB, `stride` pixels per row. sink() receives the bytes in chunks of <= 4096; returns 0 on success. */
typedef int (*jpeg_sink_fn)(void *ctx, const uint8_t *p, uint32_t n);

int jpeg_encode(const uint32_t *argb, uint32_t w, uint32_t h, uint32_t stride, jpeg_sink_fn sink, void *ctx);

#endif
