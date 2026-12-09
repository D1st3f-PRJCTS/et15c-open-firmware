#ifndef ET15C_CAM_H
#define ET15C_CAM_H

/* Thermal module engine (m3 application): interrupt-driven frame capture (PE5 strobe -> SPI1/NDMA),
 * DEFE conversion from the TCON VBlank ISR, and an asynchronous, bounded command executor for the module's
 * I2C protocol (bit-bang, fw/src/i2cbb.c). Nothing here blocks the main loop for more than one I2C
 * transaction (a few ms; at worst 3 x 150 ms of clock stretching once the start-up script is done, 3 x 1 s during it); frames never wait for the main loop. */

#include <stdint.h>

#define CAM_FRAME_SZ     0x31600u
#define CAM_CALIB_GAP_MS 150u         /* no strobe for longer than this = module shutter / NUC / range switch */
#define CAM_HIST         10u

enum cam_state {
	CAM_NO_SIGNAL = 0,            /* no PE5 strobe seen yet */
	CAM_WARMUP,                   /* strobes seen, first frames dropped */
	CAM_LIVE,
	CAM_CALIBRATING,              /* strobe stalled for > CAM_CALIB_GAP_MS */
};

/* boot timeline marks (ms since the application's timer start; 0xFFFFFFFF = not reached) */
enum cam_mark {
	MK_APP_START, MK_AT32, MK_CAM_ARMED, MK_LCD_READY, MK_FIRST_STROBE, MK_FIRST_CAPTURE, MK_FIRST_FRAME,
	MK_SCRIPT_START, MK_SCRIPT_DONE, MK_SD_READY, MK_SETTINGS, MK_COUNT
};

struct cam_cfg {                      /* what the module should be told (from the settings) */
	uint8_t palette;              /* 0..14 */
	uint8_t range;                /* 0..2 -> 7D/05 = 4, 2, 3 */
	uint8_t emissivity;           /* percent 10..99 */
	uint8_t pad;
	uint16_t distance_cm;
	int16_t comp_x10;             /* SoC-side temperature compensation, 0.1 C */
};

struct cam_pub {                      /* statistics of the frame currently on the display */
	int32_t center_x10, min_x10, max_x10;
	uint16_t min_x, min_y, max_x, max_y;
	uint32_t raw_addr;            /* raw 0x31600-byte frame this was made from (valid until overwritten) */
};

/* All counters are plain u32 and the first block has a fixed layout: tests/emu_m3.py reads it by offset. */
struct cam {
	uint32_t frames;              /* 0x00 frames put on the display (DEFE done + layer flipped) */
	uint32_t strobes;             /* 0x04 PE5 strobes (EINT) */
	uint32_t captured;            /* 0x08 completed captures */
	uint32_t skipped;             /* 0x0C strobes ignored (capture busy / no free buffer / paused) */
	uint32_t dma_err;             /* 0x10 */
	uint32_t bad_frames;          /* 0x14 captured but failed the sanity check */
	uint32_t calib_count;         /* 0x18 stalls > CAM_CALIB_GAP_MS that ended */
	uint32_t script_done;         /* 0x1C 1 when the boot script has finished */
	uint32_t cmds_done;           /* 0x20 */
	uint32_t cmds_fail;           /* 0x24 */
	uint32_t state;               /* 0x28 enum cam_state */
	uint32_t gap_ms;              /* 0x2C current inter-command gap */
	uint32_t qn;                  /* 0x30 queued commands */
	uint32_t i2c_recov;           /* 0x34 bus recoveries */
	uint32_t last_strobe_ms;      /* 0x38 */
	uint32_t pad3c;

	/* timing / diagnostics (ticks = 24 MHz) */
	uint32_t cap_ticks_last, cap_ticks_max;     /* strobe -> capture done */
	uint32_t pe5_isr_max, vbl_isr_max;          /* longest ISR bodies */
	uint32_t vbl_count, defe_err, defe_runs;
	uint32_t strobe_gap_min_ms, strobe_gap_max_ms;   /* between consecutive strobes while live */
	uint32_t fps_frames_1s, fps;                /* frames shown in the last full second */
	uint32_t strobe_hz;

	/* shutter / calibration statistics */
	uint32_t calib_last_ms;       /* boot-relative start of the last stall */
	uint32_t calib_stall_last_ms, calib_stall_max_ms;
	uint32_t calib_interval_last_ms;            /* start-to-start of the last two stalls */
	uint32_t calib_hist[CAM_HIST];              /* last start-to-start intervals */
	uint32_t calib_hist_n;
	uint32_t calib_avg10_ms;
	uint32_t hdr_diff_words;      /* words of the 0x1600-byte frame header that changed between the last two frames */
	uint32_t hdr_stall_diff_n;    /* ... between the last frame before and the first after the last stall */
	uint32_t hdr_stall_diff[4][2];/* first four such words: byte offset, new value (looking for a shutter flag) */

	uint32_t marks[MK_COUNT];
	uint32_t cmd_done_ms[24];     /* script commands: completion time, index = script slot */
	uint8_t  cmd_result[24];      /* 0 pending, 1 ok, 2 no answer (tolerated), 3 failed */
	uint32_t cmd_n;
	uint32_t module_ack;          /* 1 once the module answered an I2C address */
	uint32_t boot_state;          /* enum cam_boot: bring-up sequence of the module */
	uint32_t boot_attempt;        /* 0 first run of the init script, 1 the retry */
	uint32_t script_step;         /* init commands finished so far (progress for the start-up plate) */

	struct cam_cfg cfg;
	struct cam_pub pub;
	uint8_t pub_valid;
	uint8_t frozen, paused, armed;
	uint8_t radiometry_ok;        /* module stream format verified by the script (7D/16 = 8, rotation 1, no mirror) */
	uint8_t pad_end[4];
	/* colour ramps learned from the live picture (see learn_service): per palette 64 cold -> hot RGB565 entries */
	uint16_t learned[15][64];
	uint32_t learn_mask;          /* bit p: ramp of palette p is known */
	uint32_t learn_seq;           /* +1 whenever a ramp was learned or loaded */
	/* the module's YUV422 byte order, found by matching the frame against the DEFE's own output (learn_service):
	 * 0 UYVY, 1 YUYV, 2 VYUY, 3 YVYU (= the DEFE pixel-sequence code; 0x112 configures 2); 0xFF = not checked yet */
	uint32_t yuv_order;
	uint32_t yuv_err[4];          /* mean |RGB - DEFE output| per channel x 10 for each order, the last check */
};
extern struct cam cam;

/* Module bring-up (the sequence proven on the device): wait for PE5 activity (>= 4 edges, 6 s cap), settle 2 s, drain stale
 * answers, the full stock init with fixed 400 ms gaps, and only then capture frames. A script that fails is retried once after the
 * strobes resume. */
enum cam_boot { CB_WAIT_PE5, CB_SETTLE, CB_SCRIPT, CB_RETRY_WAIT, CB_DONE };

void cam_init(void);                       /* SPI1/DMA/DEFE/I2C pins + PE5 EINT; captures start at the first strobe */
void cam_show_enable(void);                /* LCD is up: the VBlank hook may flip the thermal layer */
void cam_service(void);                    /* main loop: command executor + stall detection, bounded */
void cam_mark(uint32_t m);                 /* timeline mark (first call wins) */
void cam_script_start(void);               /* (re)apply the full module configuration in the background */
void cam_set_palette(uint8_t idx);
void cam_set_range(uint8_t idx);
void cam_set_emissivity(uint8_t pct);
void cam_set_distance(uint16_t cm);
void cam_set_comp(int16_t comp_x10);
void cam_freeze(int on);                   /* keep showing the current frame (captures continue for the statistics) */
void cam_video_pause(int on);              /* no SPI/DEFE work at all (SD card access: FIFO needs the CPU) */
const char *cam_palette_name(uint8_t idx);
const char *cam_range_name(uint8_t idx);
int cam_get_pub(struct cam_pub *out);
void cam_learn_load(const uint16_t lut[15][64], uint32_t mask);   /* ramps cached on the card */      /* consistent copy of the displayed frame's statistics */

#endif
