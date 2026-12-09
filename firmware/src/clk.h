#ifndef ET15C_CLK_H
#define ET15C_CLK_H

#include <stdint.h>

uint32_t clk_cpu_hz(void);
uint32_t clk_ahb_hz(void);
uint32_t clk_apb_hz(void);
void clk_ensure_boot0_safe(void);
void clk_set_video_390m(void);
/* CPU clock in 24 MHz steps (PLL_CPU N = mhz / 24, K = M = P = 1); AHB = CPU / 2 and APB = AHB / 2 stay as boot0 left them, so 600 MHz
 * gives AHB 300 / APB 150 MHz like the stock application. Call it before the AHB / APB users (UARTs, SPI1, TWI) are set up: their
 * dividers follow clk_ahb_hz() / clk_apb_hz() at init. 0 ok; on a PLL that does not lock the CPU stays on 24 MHz (-1). */
int clk_set_cpu_mhz(uint32_t mhz);

#endif
