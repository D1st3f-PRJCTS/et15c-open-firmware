#ifndef ET15C_RJPG_H
#define ET15C_RJPG_H

/* FLIR-style radiometric JPEG ("R-JPG"): baseline JPEG of the thermal picture + APP1 "FLIR" segments carrying an FFF block with a
 * CameraInfo record (Planck constants ...) and a RawData record (192 x 256 16-bit counts as a PNG, FLIR byte order), see rjpg.c. */

#include <stdint.h>
#include "store.h"
#include "jpeg.h"

#define RJ_FFF_MAX 0x28000u                      /* worst-case size of the FFF block */

/* module plane (1/64 K above -50 C) <-> FLIR raw counts of the file */
uint16_t rjpg_to_count(uint32_t m);
uint16_t rjpg_to_mod(uint32_t c);

void rjpg_meta_build(uint8_t *m, const struct shot_in *in);      /* the stock "FR03E" metadata block */
int rjpg_meta_parse(const uint8_t *m, struct shot *out);         /* 1 when it is an FR03E block */

/* builds the FFF block in `buf` (RJ_FFF_MAX bytes); returns its size */
uint32_t rjpg_fff_build(uint8_t *buf, const struct shot_in *in);
/* reads the raw plane (as module values) from an FFF block; 0 ok */
int rjpg_fff_plane(const uint8_t *fff, uint32_t len, uint16_t *plane);

/* the whole file through sink(); `work` = RJ_FFF_MAX bytes. argb: the thermal picture (w x h, stride in pixels) */
int rjpg_write(const struct shot_in *in, const uint32_t *argb, uint32_t w, uint32_t h, uint32_t stride, uint8_t *work,
               jpeg_sink_fn sink, void *ctx);

/* APP2 "ET15C" private segment payload (after the 2 length bytes): id, version, FR03E block, distance (cm) */
#define RJ_PRIV_LEN (6u + 1u + 60u + 2u)
int rjpg_priv_parse(const uint8_t *p, uint32_t n, struct shot *out);

#endif
