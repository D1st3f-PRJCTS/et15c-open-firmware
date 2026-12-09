#ifndef ET15C_VPLAY_H
#define ET15C_VPLAY_H

#include <stdint.h>

/* The video player of the gallery viewer (ui_scr.c): plays VID_<NNNN>.avi (rec.c's MJPEG AVI, or any AVI 1.0 with one baseline
 * MJPG stream) at its recorded rate on the thermal layer (picture rows 1..427 = the screen as it was recorded), frames decoded a
 * few MCU rows per main-loop pass (mjdec.c) into two own buffers, shown at VBlank; late frames are skipped, keys are never held up. */
int vplay_open(uint32_t num);             /* 0 ok: the first frame is being shown, paused */
void vplay_close(void);                   /* the camera's picture back on the layer */
int vplay_active(void);
void vplay_toggle(void);                  /* play / pause (at the end: from the start) */
void vplay_seek_ms(int32_t delta_ms);     /* relative, clamped; keeps playing / paused */
void vplay_step(int32_t frames);          /* pauses, then +/- frames */
void vplay_service(uint32_t now_ms);      /* main loop: decode slices, flip, timing */
uint32_t vplay_pos_ms(void);
uint32_t vplay_dur_ms(void);
int vplay_playing(void);
uint32_t vplay_shown(void);               /* frames shown since open (tests) */
uint32_t vplay_frame(void);               /* index of the frame on the screen */

#endif
