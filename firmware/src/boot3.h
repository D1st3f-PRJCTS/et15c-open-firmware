#ifndef ET15C_BOOT3_H
#define ET15C_BOOT3_H

#include <stdint.h>

/* m3 boot stages (shown on the HUD) */
enum m3_stage {
	M3_ST_AT32 = 1,   /* stock AT32 handshake */
	M3_ST_HOLD,       /* USB/charging: waiting for a Power hold */
	M3_ST_BOOTRSN,    /* waiting for the 0x23 boot reason */
	M3_ST_LAUNCH,     /* launch sequence */
	M3_ST_PE5,        /* waiting for PE5 frame-sync activity */
	M3_ST_SETTLE,     /* stock 1000 ms after TWI/SPI init */
	M3_ST_I2C,        /* 19-step init */
	M3_ST_RUN,        /* frame path armed */
	M3_ST_FAIL,       /* module never answered on I2C */
};

struct m3_status {
	uint8_t  stage;
	uint8_t  launched;
	uint8_t  hs_mask;        /* bit0..3: 0x16, 0x12, 0x14, 0x26 answered */
	uint8_t  charging;       /* S & 0x20 */
	uint8_t  hold_seen;      /* Power hold of >= 300 ms accepted */
	uint32_t hold_ms;
	uint32_t pe5_edges;      /* edges seen on PE5 since the launch */
	uint32_t pe5_hz;         /* edges in the last second */
	uint32_t t_start_ms;
};

void m3_boot(void);
void m3_retry_sensor(void);
void m3_draw_boot_hud(void);
const struct m3_status *m3_get_status(void);

#endif
