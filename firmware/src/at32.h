#ifndef ET15C_AT32_H
#define ET15C_AT32_H

#include <stdint.h>

#define AT32_CMD_KEY         0x01u
#define AT32_CMD_BATTERY     0x02u
#define AT32_CMD_TIME_RX     0x03u
#define AT32_CMD_VER_RX      0x06u
#define AT32_CMD_POLL_BATT   0x12u
#define AT32_CMD_POLL_VER    0x16u
#define AT32_CMD_POWER_CTL   0x21u
#define AT32_CMD_LED_CTL     0x22u
#define AT32_CMD_BOOT_REASON 0x23u
#define AT32_CMD_BOOT_ACK    0x25u

struct at32_state {
	uint8_t  batt_raw;
	uint8_t  batt_level;
	uint8_t  batt_charging;
	uint8_t  batt_valid;
	uint16_t fw_version;
	uint16_t boot_reason;
	uint16_t last_key_code;
	uint32_t last_key_ms;
	uint32_t key_events;
	uint32_t rx_frames;
	uint32_t bad_checksums;
	uint32_t power_hold_count;
	uint32_t power_hold_start_ms;
	uint8_t  power_hold_active;
	uint8_t  power_off_requested;
	uint8_t  at32_shutdown_seen;
	uint8_t  led_on;
	/* m3 additions */
	uint8_t  pwr_ignore;        /* Power hold tracking suppressed (launch hold, see below) */
	uint8_t  pwr_ignore_noexp;  /* ... and does not expire by absence of hold frames */
	uint8_t  boot_reason_valid;
	uint8_t  ver_valid;
	uint32_t reply_cnt;         /* valid frames other than 0x01 key / 0x23 boot reason */
	uint32_t n23;               /* 0x23 boot-reason frames seen */
	uint32_t pwr_last_ms;       /* time of the last Power hold frame (ev 0x04/0x06, btn 0x40) */
	uint32_t pwr_since_ms;      /* start of the current uninterrupted Power hold run */
	uint8_t  time[6];           /* last 0x03 reply: YY MM DD hh mm ss (the AT32 keeps the RTC, sec_at32_gpio.md) */
	uint8_t  time_valid;
	uint32_t time_ms;           /* timer_ms() when that reply arrived */
	uint32_t time_seq;
	/* Power button: time based (stock counted 151 hold frames; frames can be lost) */
	uint8_t  pwr_exempt;        /* the hold that started the unit: ignored until its first release or 400 ms without hold frames */
	uint8_t  pwr_short;         /* a short Power press happened (consumed by at32_take_power_short) */
	uint8_t  pwr_released;      /* a release frame arrived (power-off sequence waits for it) */
	uint16_t pwr_event;         /* last Power frame (0x01 / 0x04 / 0x06 / 0x10 << 8 | 0x40) */
	uint32_t pwr_event_ms, pwr_boot_ms;
	uint8_t  pwr_lock;          /* a short press was acted on: further Power short/release frames are ignored until released and 400 ms passed */
	uint32_t pwr_lock_ms;
	uint8_t  pwr_log_n;         /* Power frame log (the real sequence the AT32 sends), newest at index pwr_log_n % 8 - 1 */
	uint16_t pwr_log_code[8];
	uint16_t pwr_log_cnt[8];    /* how many times in a row */
	uint32_t pwr_log_ms[8];     /* time of the first frame of the run */
};

void at32_init(void);
/* m3: stock handshake (dbg_at32.c order), waits for replies; see src/boot3.c */
void at32_m3_begin(void);
void at32_m3_pe4_init(void);
/* values the SD-boot SPL already read from the AT32 (results block, see boot3.c) */
void at32_m3_import(uint32_t stat, int stat_valid, uint32_t reason, int reason_valid, uint32_t ver);
int  at32_m3_query(uint8_t cmd, const uint8_t *data, uint8_t len, uint32_t timeout_ms, uint32_t tries,
                   void (*idle)(void));
int  at32_m3_wait_boot_reason(uint32_t ms, void (*idle)(void));
void at32_m3_launch(void (*idle)(void));
/* Power hold currently ongoing for at least ms (hold frames still arriving) */
int  at32_power_held_ms(uint32_t ms);
void at32_power_ignore(int active, int noexpire);
void at32_send_frame(uint8_t cmd, const uint8_t *data, uint8_t len);
void at32_poll(void);
int  at32_pop_key(uint16_t *code);
int at32_take_power_short(void);
void at32_poll_battery(void);
void at32_request_time(void);                 /* 0x13 -> reply 0x03 */
void at32_set_time(const uint8_t t[6]);       /* 0x24: write the AT32 RTC */
void at32_set_led(uint8_t on);
void at32_power_off(void);
const struct at32_state *at32_get_state(void);
const char *at32_key_event_name(uint16_t code);
const char *at32_key_button_name(uint16_t code);

#endif
