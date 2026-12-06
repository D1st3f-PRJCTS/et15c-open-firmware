#ifndef ET15C_WDT_H
#define ET15C_WDT_H

/* Watchdog policy for Milestone 1:
 * Stock bootloader starts a ~5 s watchdog before jumping to the app.
 * During M1 bring-up (both FEL and chain-loading tests), wdt_disable() turns
 * the WDT off at startup so interactive testing does not suffer spurious resets.
 * wdt_reset_now() is provided for power-off fallback. */
void wdt_disable(void);
void wdt_feed(void);
void wdt_reset_now(void);

#endif
