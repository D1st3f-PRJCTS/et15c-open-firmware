#include "wdt.h"
#include "soc.h"

void wdt_disable(void)
{
	wr(WDT_MODE, 0u);
}

void wdt_feed(void)
{
	wr(WDT_CTRL, (0xA57u << 1) | 1u);
}

void wdt_arm(uint32_t interval_idx)
{
	wr(WDT_CFG, 1u);                                   /* whole-system reset */
	wr(WDT_MODE, ((interval_idx & 0xFu) << 4) | 1u);
	wdt_feed();
}

void wdt_reset_now(void)
{
	wr(WDT_CFG, 1u);               /* whole-system reset */
	wr(WDT_MODE, (0u << 4) | 1u);  /* shortest interval (~0.5 s), enable */
}
