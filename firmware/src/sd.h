#ifndef ET15C_SD_H
#define ET15C_SD_H

#include <stdint.h>

/* SMHC0 PIO driver (1-bit, 12 MHz). Register facts and sequences are those of fw/sdw/sdw.c and fw/spl/spl.c, which
 * are proven on the device. Every wait is bounded. The FIFO is served by the CPU, so the caller pauses the video
 * (cam_video_pause) around transfers. */
int sd_attach(void);                                  /* 0 ok: reuse the SPL's card state or initialise from CMD0 */
int sd_ready(void);
uint32_t sd_blocks(void);                             /* capacity if already known (0 after the SPL hand-over) */
uint32_t sd_capacity(void);                           /* capacity, reads the CSD when needed (CMD7/9/7); 0 = unknown */                             /* capacity in 512-byte blocks */
int sd_read(uint32_t lba, uint32_t n, void *buf);     /* buf 4-byte aligned; 0 ok */
int sd_write(uint32_t lba, uint32_t n, const void *buf);
uint32_t sd_last_error(void);

#endif
