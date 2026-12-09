#ifndef ET15C_REC_H
#define ET15C_REC_H

#include <stdint.h>

/* Screen recording: what the screen shows (thermal picture + every overlay, rows 0..427 without the soft-key bar) as MJPEG in a RIFF
 * AVI 1.0 file 0:/DCIM/ET15C/VID_<NNNN>.avi, numbers shared with the photos. Details and the power-loss story: rec.c. */

enum rec_stop { RS_USER = 1, RS_BATTERY, RS_CARD_FULL, RS_CARD_ERROR, RS_USB, RS_POWER, RS_SLEEP, RS_GALLERY };

struct rec_status {
	uint32_t on;                      /* recording */
	uint32_t num;                     /* VID_<num>.avi */
	uint32_t ms;                      /* recorded time */
	uint32_t frames, dropped;         /* frames written; thermal frames skipped because the encoder was busy */
	uint32_t bytes;                   /* file size so far */
	uint32_t enc_us_last, enc_us_max; /* CPU time of the last / longest frame (compose + encode slices) */
	uint32_t last_stop;               /* enum rec_stop of the last end, 0 = none yet */
	uint32_t last_num, last_ms, last_frames, last_err;
};

int rec_start(void);                      /* 0 ok, <0: no card / locked / no space / file error */
void rec_stop(uint32_t why);              /* finalise (index, header) and close; safe to call when not recording */
void rec_service(uint32_t now_ms);        /* main loop: capture / encode a slice / write; bounded (~3 ms of encoding per call) */
const struct rec_status *rec_status(void);
int rec_recover(void);                    /* start-up: a recording that was not finalised (power loss) gets its index and header; 1 = repaired */

/* gallery: a recording's facts and its first frame (RGB565, 320 x 428, stored in the file) */
struct rec_info {
	uint32_t frames, ms, w, h, ok, has_preview;
};
int rec_info(uint32_t num, struct rec_info *out);                    /* 0 ok */
int rec_preview(uint32_t num, uint16_t *rgb565, uint32_t max_px);    /* 0 ok: w * h pixels */

#define REC_W 320u
#define REC_H 428u

#endif
