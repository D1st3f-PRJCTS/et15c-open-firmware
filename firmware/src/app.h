#ifndef ET15C_APP_H
#define ET15C_APP_H

#include <stdint.h>

/* State shared between the application core (app.c: boot, keys, services) and the screens (ui_scr.c). */
struct appst {
	uint32_t sleeping;
	uint32_t torch;
	uint32_t alarm_on, alarm_muted;
	uint32_t no_signal_hint;
	uint32_t spl_ok, spl_hs_us, spl_jump_us;
	uint32_t menu_dirty;
	uint32_t usb_host, usb_offer, usb_start_req;         /* a host is on the bus; usb_offer = the plate / soft key stay until any key dismisses them */
	uint32_t usb_active, usb_exit_req;       /* USB mass-storage session running: the card belongs to the host, video is paused */
	uint32_t usb_blocks_r, usb_blocks_w;
	uint32_t card_fail;                      /* the first-boot expand failed with this code (0 = fine): the volume is locked until the next start */
	uint32_t batt_crit;                      /* battery <= level 1 for 60 s without a charger: saves / deletes are refused, shutdown at 90 s (stock behaviour) */
	uint32_t clock_ok;                        /* the AT32 RTC delivered a plausible date (else photos carry a counter) */
	uint32_t ui_us, ui_us_max;                /* duration of the last / longest UI frame (build + render) */
};
extern struct appst AS;

/* how this start was decided (app.c boot_decide; diagnostics screen) */
enum { BP_NORMAL = 0, BP_CHARGE, BP_OFF };
enum { BW_BUTTON = 1, BW_KEY, BW_NOREASON, BW_ZERO, BW_CHARGER, BW_POWER_LATE };
struct boot_info {
	uint32_t spl, first, pre, post, count, keys, last_key, no_reason, reason, path, why;
};
extern struct boot_info AS_boot;

void app_settings_changed(void);          /* g_set was edited: sanitise, push to the module, mark dirty for the SD save */
int app_save_photo(uint32_t *num);        /* 0 ok; pauses video while the file is written */
void app_set_torch(uint32_t on);
void app_save_settings_now(void);
int app_clock(uint8_t out[6]);            /* current date/time YY MM DD hh mm ss; 0 = clock not valid */
void app_set_clock(const uint8_t t[6]);   /* user edited the time: AT32 0x24 + local base */
int app_debug_dump(uint32_t *num);       /* diagnostics: raw frame + learned ramps + DEFE output -> ET15C/DBG_<NNNN>.BIN; 0 ok */
int app_rec_toggle(void);                 /* screen recording on / off (MARK long); <0 refused: -1 no card, -2 USB, -3 battery, -7 locked, else file */
void app_rec_end(uint32_t why);           /* stop a running recording (enum rec_stop), with sound and message */

#endif
