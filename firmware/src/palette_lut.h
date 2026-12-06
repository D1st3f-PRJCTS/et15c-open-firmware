#ifndef ET15C_PALETTE_LUT_H
#define ET15C_PALETTE_LUT_H

#include <stdint.h>

/* Colour ramps of the module's 15 palettes (64 entries, cold -> hot, 0xRRGGBB), captured from real frames by
 * `dbg.py palcap` + tools/palextract.py. palette_lut_valid[p] = 0: not captured yet, the UI uses its gradient approximation. */
extern const uint8_t palette_lut_valid[15];
extern const uint32_t palette_lut[15][64];

#endif
