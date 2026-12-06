#ifndef ET15C_CLK_H
#define ET15C_CLK_H

#include <stdint.h>

uint32_t clk_cpu_hz(void);
uint32_t clk_ahb_hz(void);
uint32_t clk_apb_hz(void);
void clk_ensure_boot0_safe(void);
void clk_set_video_390m(void);

#endif
