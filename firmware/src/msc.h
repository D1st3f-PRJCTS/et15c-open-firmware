#ifndef ET15C_MSC_H
#define ET15C_MSC_H

/* USB mass storage (bulk-only transport + a minimal SCSI block-device subset) and the control requests of the device,
 * independent of the controller: musb.c moves bytes between this engine and the MUSB FIFOs. Portable C (stdint only), so the
 * engine is unit-tested on the host (tests/msc_host_test.c) with a fake endpoint transport.
 *
 * References: USB Mass Storage Class - Bulk-Only Transport 1.0 (the 13 host/device data cases, reset recovery), SPC-2/SBC-2
 * command formats, Linux drivers/usb/storage/transport.c (what a Linux host expects from the CSW / stalls). */

#include <stdint.h>

#define MSC_BLOCK 512u

struct msc_disk {
	uint32_t blocks;                                          /* capacity in 512-byte blocks */
	int readonly;
	int (*read)(uint32_t lba, uint32_t n, uint8_t *buf);      /* 0 = ok; lba is relative to the exposed volume */
	int (*write)(uint32_t lba, uint32_t n, const uint8_t *buf);
};

/* The endpoint transport. The bulk OUT endpoint delivers one packet at a time, the bulk IN endpoint takes one packet. */
struct msc_hw {
	int (*out_avail)(void);                                   /* length of the packet waiting on bulk OUT, -1 = none */
	void (*out_read)(uint8_t *dst, uint32_t n);               /* take the waiting packet (n = its length) */
	int (*in_ready)(void);                                    /* bulk IN FIFO can take a packet */
	void (*in_send)(const uint8_t *src, uint32_t n);          /* queue one packet (n may be 0 = zero-length packet) */
	void (*stall)(int ep_in, int on);                         /* set / clear the halt of a bulk endpoint */
	uint32_t maxp;                                            /* bulk max packet size (64 full speed, 512 high speed) */
};

struct msc_stats {
	uint32_t cbw, reads, writes, blocks_r, blocks_w, errors, resets, stalls, unsupported;
};

void msc_init(const struct msc_disk *disk, const struct msc_hw *hw);
void msc_bus_reset(void);                                     /* USB bus reset: back to default state, command phase */
void msc_set_maxp(uint32_t maxp);                             /* speed changed (after the bus reset) */
/* One control request (8-byte SETUP). Returns 1 = data stage IN (*data, *len set, already clipped to wLength),
 * 0 = no data (status only), -1 = STALL. *addr = new device address to apply after the status stage (else unchanged -1). */
int msc_setup(const uint8_t s[8], const uint8_t **data, uint32_t *len, int *addr);
void msc_poll(void);                                          /* advance the bulk-only engine; never blocks except the disk calls */
void msc_abort_data(void);                    /* cut a running data phase (no more disk access); CSW fails after the stall is cleared */
int msc_configured(void);
void msc_set_online(int on);                                  /* offline: the host sees an empty reader (NOT READY / MEDIUM NOT PRESENT); going online raises a unit attention */
int msc_ejected(void);                                        /* the host sent START STOP UNIT with eject */
const struct msc_stats *msc_get_stats(void);

#endif
