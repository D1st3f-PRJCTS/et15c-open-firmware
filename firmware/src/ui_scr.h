#ifndef ET15C_UI_SCR_H
#define ET15C_UI_SCR_H

#include <stdint.h>

/* The screens: state machines over the four soft keys (cells 0..3 = the four front buttons, left to right).
 * app.c maps AT32 key codes to cells through ui_keymap (one table, see below) and calls ui_key_event; ui_scr.c decides per
 * screen whether a button has a long action or auto-repeat (never both, UI_KEYS.md). */

enum { UK_SHORT = 1, UK_LONG = 2, UK_REPEAT = 3 };

/* cell index (left to right) -> AT32 button mask (sec_at32_gpio.md: 01 UP, 02 DOWN, 04 OK, 08 BACK, 10 LEFT, 20 RIGHT).
 * Verified by the owner: MENU = OK, MARK/REMOVE = UP, HOLD (torch icon) = DOWN, SAVE = BACK; 0x10 / 0x20 are side buttons
 * (palette - / +), delivered as cells 4 / 5. The button test (Settings > About) shows the raw code of every press. */
extern const uint8_t ui_keymap[4];

void ui_init(void);
void ui_key_event(uint32_t cell, uint32_t ev, uint32_t now_ms);   /* one AT32 key frame (ev 0x01 short, 0x04 long, 0x06 hold, 0x10 release) */
void ui_key_tick(uint32_t now_ms);        /* main loop: long thresholds and auto-repeat steps (UI_KEYS.md) */
void ui_key_swallow(uint32_t now_ms);     /* the waking key press does nothing else */
void ui_raw_key(uint16_t code);           /* every key frame, for the button test screen */
void ui_open_debug(void);
void ui_open_btest(void);
int ui_frame(uint32_t now_ms);            /* builds the components, renders what changed (self-throttling); 1 = ran */
void ui_toast_saved(uint32_t num, uint32_t fmt);     /* fmt 0 = IR_<NNNN>.jpg, 1 = ir<N>.bmp */
void ui_toast_error(uint32_t title_id, uint32_t sub_id);
void ui_rec_ended(uint32_t why);          /* toast after a recording (enum rec_stop; 0 = repaired after a power loss) */
void ui_charge_screen(uint32_t level, int charging, uint32_t phase);   /* the charge-only start (charger wake, no key): battery, %, hint */
void ui_card_prep_screen(uint32_t secs);   /* plate "preparing the card" with the seconds so far (first-boot expand) */
void ui_power_off_screen(void);           /* draws "power off" immediately */
void ui_wake(void);                       /* screen woke from sleep */
void ui_usb_enter(void);                  /* a USB mass-storage session started / ended: switch to / from the USB screen */
void ui_usb_leave(void);
int ui_pauses_video(void);                /* gallery screens read the card, video is paused there */

#endif
