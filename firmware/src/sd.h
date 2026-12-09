#ifndef ET15C_SD_H
#define ET15C_SD_H

#include <stdint.h>

/* SMHC0 driver: 1-bit 12 MHz PIO (the loader, and the fallback), 4-bit / 50 MHz / DMA in the OS after sd_speed_up (sd.c). Register
 * facts and the base sequences are those of fw/sdw/sdw.c and fw/spl/spl.c, which are proven on the device. Every wait is bounded.
 * DMA is used for 32-byte aligned buffers (the caches are maintained here), anything else goes by PIO. */
int sd_attach(void);                                  /* 0 ok: reuse the SPL's card state or initialise from CMD0 */
int sd_ready(void);
uint32_t sd_blocks(void);                             /* capacity if already known (0 after the SPL hand-over) */
uint32_t sd_capacity(void);                           /* capacity, reads the CSD when needed (CMD7/9/7); 0 = unknown */                             /* capacity in 512-byte blocks */
int sd_read(uint32_t lba, uint32_t n, void *buf);     /* any alignment (32-byte aligned = DMA); 0 ok */
int sd_write(uint32_t lba, uint32_t n, const void *buf);
uint32_t sd_last_error(void);
int sd_speed_up(void);                                /* OS: 4-bit bus, 50 MHz high speed (CMD6), DMA - each verified; 0 = done (possibly still slow) */
uint32_t sd_mode(void);                               /* bit 0 4-bit, bit 1 50 MHz, bit 2 DMA, bits 8.. how often an error dropped back to 1-bit PIO */
extern void (*sd_idle_hook)(void);                    /* served during long card-busy waits (must not touch the card) */

#endif
