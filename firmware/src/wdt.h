#ifndef ET15C_WDT_H
#define ET15C_WDT_H

#include <stdint.h>

/* Watchdog policy for Milestone 1:
 * Stock bootloader starts a ~5 s watchdog before jumping to the app.
 * During M1 bring-up (both FEL and chain-loading tests), wdt_disable() turns
 * the WDT off at startup so interactive testing does not suffer spurious resets.
 * wdt_reset_now() is provided for power-off fallback. */
void wdt_disable(void);
void wdt_feed(void);
void wdt_arm(uint32_t interval_idx);   /* reset in 0.5 s * ... : 0 = 0.5 s, 1 = 1 s, 2 = 2 s, 3 = 3 s ... 7 = 8 s, 8 = 10 s, 9 = 12 s, 0xB = 16 s */
void wdt_reset_now(void);

#endif
