#ifndef ET15C_SND_H
#define ET15C_SND_H

/* Tiny non-blocking sound engine: synthesised 16 kHz / 16-bit mono sounds, played by NDMA channel 0 into the audio codec
 * DAC FIFO (the camera owns NDMA channel 1). Register recipe and DMA configuration follow the stock application
 * (sec_lcd_sd_cfg_boot.md 5.3: PLL_AUDIO 0x80005514, DAC_FIFOC, DAC_ACTL volume, PD0 = amplifier enable, NDMA cfg 0x12C0111). */

#include <stdint.h>

enum snd_id { SND_NONE = 0, SND_CLICK, SND_SHUTTER, SND_START, SND_POWEROFF, SND_ALARM, SND_REC_ON, SND_REC_OFF, SND_COUNT };

void snd_init(void);                     /* synthesises the waveforms (RAM only, no hardware access) */
void snd_set_enabled(int on);            /* the "Sound" setting */
void snd_set_volume(uint32_t pct);       /* 10..100 */
void snd_play(enum snd_id id);           /* returns at once; the first call powers the codec up in the background (300 ms) */
void snd_alarm(int on);                  /* alarm pattern repeats while on */
void snd_service(void);                  /* main loop: codec power-up steps, chaining, amplifier switch-off; bounded */
int snd_busy(void);                      /* something is playing */

#endif
