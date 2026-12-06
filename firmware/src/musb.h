#ifndef ET15C_MUSB_H
#define ET15C_MUSB_H

#include <stdint.h>
#include "msc.h"

/* Allwinner F1C100s MUSB OTG controller (0x01C13000) in device mode, polled (the interrupt line is not used), carrying the
 * mass-storage engine of msc.c. Register map, PHY recipe and EP0 / bulk handling follow u-boot drivers/usb/musb-new/sunxi.c +
 * musb_regs.h (CONFIG_ARCH_SUNXI layout), drivers/phy/allwinner/phy-sun4i-usb.c (suniv_f1c100s_cfg: PHYCTL at +0x04, 1 PHY),
 * Linux drivers/usb/musb/sunxi.c and musb_gadget_ep0.c.
 * NOT verified on hardware. */

int musb_start(const struct msc_disk *disk);   /* clocks, PHY, controller, soft-connect; 0 ok */
void musb_stop(void);                          /* disconnect from the bus and power the controller down */
void musb_poll(void);                          /* bounded; call as often as possible */
int musb_reset_seen(void);                     /* the host reset the bus since musb_start */
int musb_configured(void);                     /* the host selected the configuration */
uint32_t musb_high_speed(void);
const struct msc_stats *musb_stats(void);

#endif
