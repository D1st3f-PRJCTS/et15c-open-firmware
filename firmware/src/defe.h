#ifndef ET15C_DEFE_H
#define ET15C_DEFE_H

#include <stdint.h>

void defe_init(void);
void defe_start(uint32_t src_yuv422, uint32_t dst_argb, uint32_t out_w, uint32_t out_h);
int defe_busy(void);
void defe_scale_yuv422_to_argb(uint32_t src_yuv422, uint32_t dst_argb,
                                uint32_t out_w, uint32_t out_h);

#endif
