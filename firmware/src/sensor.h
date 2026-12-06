#ifndef ET15C_SENSOR_H
#define ET15C_SENSOR_H

#include <stdint.h>

#define SENSOR_NUM_PALETTES 15u
#define SENSOR_NUM_RANGES   3u

struct sensor_state {
	uint8_t  init_done;
	uint32_t init_errs;
	char     id_str[40];
	uint8_t  palette;      /* 0..14 */
	uint8_t  range;        /* 0: -20~150C, 1: 100~550C, 2: AUTO */
	uint8_t  emissivity;   /* 1..100 (%) */
	uint32_t frames;
	uint32_t dma_errs;
	uint32_t vsync_irqs;
	int32_t  center_x10;   /* tenths of deg C */
	int32_t  min_x10;
	int32_t  max_x10;
	uint16_t min_x;        /* screen coords 0..319, 1..427 */
	uint16_t min_y;
	uint16_t max_x;
	uint16_t max_y;
	uint8_t  frame_valid;
	uint8_t  twi_fail_step;
	uint8_t  twi_fail_stat;
	uint8_t  twi_lcr;
	uint8_t  scl_in;
	uint8_t  sda_in;
	uint8_t  scl_nopull;
	uint8_t  sda_nopull;
	uint8_t  pe5_in;
	uint8_t  resp_diag;
	uint16_t resp_last_len;
	uint8_t  i2c_found_cnt;
	uint8_t  i2c_found[4];
	/* m3 staged init status (HUD) */
	uint8_t  init_step;     /* 0 = not started, 1..19 stock steps, 20 = applying settings */
	uint8_t  init_state;    /* 0 idle, 1 running, 2 done, 3 failed */
	uint8_t  init_stat;     /* TWI_STAT captured at the last failure */
	uint8_t  init_ftep;     /* twi0 failure step code of the last failure */
	uint8_t  init_to;       /* last failure was a wait timeout */
	uint8_t  init_attempt;  /* attempt number of the current command */
	uint32_t init_recov;    /* bus recoveries performed */
	uint8_t  frm_stage;     /* last frame failure: 1 header PIO timeout, 2 NDMA timeout */
	uint32_t frm_dma_pend, frm_cfg, frm_bc, frm_fsr, frm_isr, frm_tcr, frm_fcr;
	uint32_t captured, skipped;   /* m3: frames captured / strobes skipped (capture still busy) */
	uint32_t rt_sent, rt_fail;    /* m3: runtime commands sent / failed */
	uint8_t  rt_pending;          /* m3: queued runtime commands */
	uint32_t rt_range_until_ms;   /* m3: show "RANGE..." until this time */
	uint8_t  raw_probe[6];        /* m3: YUV plane (Y,U) of pixel 0 in rows 255, 224, 128 */
	uint8_t  step_res[24];  /* per init step: 0 pending, 1 answered, 2 no answer (tolerated), 3 failed */
};

void sensor_init(void);
/* m3: hardware TWI0/SPI1/DMA/DEFE bring-up (PE5 stays an input), the stock 19-step init with
 * retries and bus recovery, and the PE5 EINT arming. idle() is called while waiting. */
void sensor_m3_hw_init(void);
int  sensor_m3_run_init(void (*idle)(void));
void sensor_m3_arm_frames(void);
void sensor_m3_service(void);     /* main loop: send one queued runtime command when due */
void sensor_m3_recover(void);
uint32_t sensor_m3_recover_count(void);
int sensor_poll_frame(uint32_t dst_therm_fb);
void sensor_set_palette(uint8_t idx);
void sensor_set_range(uint8_t idx);
void sensor_set_emissivity(uint8_t pct);
const struct sensor_state *sensor_get_state(void);
const char *sensor_palette_name(uint8_t idx);
const char *sensor_range_name(uint8_t idx);

#endif
