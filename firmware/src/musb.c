#include "musb.h"
#include "soc.h"
#include "timer.h"

#define USB_BASE 0x01C13000u
#define R8(o)  (*(volatile uint8_t *)(USB_BASE + (o)))
#define R16(o) (*(volatile uint16_t *)(USB_BASE + (o)))
#define R32(o) (*(volatile uint32_t *)(USB_BASE + (o)))

/* sunxi register layout (musb_regs.h, CONFIG_ARCH_SUNXI) */
#define M_FIFO(ep)   ((ep) * 4u)
#define M_POWER      0x40u
#define M_DEVCTL     0x41u
#define M_INDEX      0x42u
#define M_VEND0      0x43u
#define M_INTRTX     0x44u
#define M_INTRRX     0x46u
#define M_INTRTXE    0x48u
#define M_INTRRXE    0x4Au
#define M_INTRUSB    0x4Cu
#define M_INTRUSBE   0x50u
#define M_TXFIFOSZ   0x90u
#define M_TXFIFOADD  0x92u
#define M_RXFIFOSZ   0x94u
#define M_RXFIFOADD  0x96u
#define M_FADDR      0x98u
#define M_TXMAXP     0x80u
#define M_CSR0       0x82u
#define M_TXCSR      0x82u
#define M_RXMAXP     0x84u
#define M_RXCSR      0x86u
#define M_COUNT0     0x88u
#define M_RXCOUNT    0x88u
#define M_ISCR       0x400u                       /* PHY block: interface status and control (u-boot USBC_REG_o_ISCR) */
#define M_PHYCTL     0x404u                       /* PHYCTL_A10 layout */

#define POWER_SOFTCONN 0x40u
#define POWER_HSENAB   0x20u
#define POWER_HSMODE   0x10u
#define INTR_SUSPEND   0x01u
#define INTR_RESUME    0x02u
#define INTR_RESET     0x04u

#define CSR0_RXPKTRDY  0x0001u
#define CSR0_TXPKTRDY  0x0002u
#define CSR0_SENTSTALL 0x0004u
#define CSR0_DATAEND   0x0008u
#define CSR0_SETUPEND  0x0010u
#define CSR0_SENDSTALL 0x0020u
#define CSR0_SVDRXPKT  0x0040u
#define CSR0_SVDSETUP  0x0080u
#define CSR0_FLUSH     0x0100u

#define TXCSR_TXPKTRDY 0x0001u
#define TXCSR_FLUSH    0x0008u
#define TXCSR_SENDSTALL 0x0010u
#define TXCSR_CLRTOG   0x0040u
#define RXCSR_RXPKTRDY 0x0001u
#define RXCSR_FLUSH    0x0010u
#define RXCSR_SENDSTALL 0x0020u
#define RXCSR_CLRTOG   0x0080u

static struct {
	uint32_t started, reset_seen, hs, suspended;
	uint32_t ep0_state;                             /* 0 idle, 1 sending the data stage */
	const uint8_t *ep0_data;
	uint32_t ep0_left, ep0_zlp, ep0_irq;
	int addr_pending;
	uint32_t addr_wait_ms;
} M;

/* ---------------------------------------------------------------- FIFOs */
static void fifo_read(uint32_t ep, uint8_t *d, uint32_t n)
{
	volatile uint32_t *f32 = (volatile uint32_t *)(USB_BASE + M_FIFO(ep));
	volatile uint8_t *f8 = (volatile uint8_t *)(USB_BASE + M_FIFO(ep));

	while (n >= 4u && !((uintptr_t)d & 3u)) {
		*(uint32_t *)(void *)d = *f32;
		d += 4;
		n -= 4u;
	}
	while (n--)
		*d++ = *f8;
}

static void fifo_write(uint32_t ep, const uint8_t *s, uint32_t n)
{
	volatile uint32_t *f32 = (volatile uint32_t *)(USB_BASE + M_FIFO(ep));
	volatile uint8_t *f8 = (volatile uint8_t *)(USB_BASE + M_FIFO(ep));

	while (n >= 4u && !((uintptr_t)s & 3u)) {
		*f32 = *(const uint32_t *)(const void *)s;
		s += 4;
		n -= 4u;
	}
	while (n--)
		*f8 = *s++;
}

/* ---------------------------------------------------------------- PHY */
static void phy_write(uint32_t addr, uint32_t data, uint32_t len)
{
	uint32_t i, t;

	for (i = 0u; i < len; i++) {
		t = R32(M_PHYCTL);
		t &= ~(0xFFu << 8);
		t |= (addr + i) << 8;
		R32(M_PHYCTL) = t;
		t = R8(M_PHYCTL);
		if (data & 1u)
			t |= 0x80u;                              /* PHYCTL_DATA */
		else
			t &= ~0x80u;
		t &= ~1u;                                    /* usbc bit of PHY 0 */
		R8(M_PHYCTL) = (uint8_t)t;
		t = R8(M_PHYCTL);
		R8(M_PHYCTL) = (uint8_t)(t | 1u);            /* pulse */
		t = R8(M_PHYCTL);
		R8(M_PHYCTL) = (uint8_t)(t & ~1u);
		data >>= 1;
	}
}

static void iscr_update(uint32_t clear, uint32_t set)
{
	uint32_t v = R32(M_ISCR);

	v &= ~(1u << 6 | 1u << 5 | 1u << 4);             /* never write the change-detect flags back (write-1-to-clear) */
	v &= ~clear;
	v |= set;
	R32(M_ISCR) = v;
}

/* ---------------------------------------------------------------- endpoint 1 (bulk IN + OUT) as the msc transport */
static void ep_select(uint32_t i)
{
	R8(M_INDEX) = (uint8_t)i;
}

static int hw_out_avail(void)
{
	uint32_t csr;

	ep_select(1u);
	csr = R16(M_RXCSR);
	if (!(csr & RXCSR_RXPKTRDY))
		return -1;
	return (int)R16(M_RXCOUNT);
}

static void hw_out_read(uint8_t *dst, uint32_t n)
{
	uint32_t csr;

	ep_select(1u);
	fifo_read(1u, dst, n);
	csr = R16(M_RXCSR);
	R16(M_RXCSR) = (uint16_t)(csr & ~(RXCSR_RXPKTRDY | 0x0004u | 0x0040u));   /* ack the packet, clear OVERRUN / SENTSTALL */
}

static int hw_in_ready(void)
{
	ep_select(1u);
	return !(R16(M_TXCSR) & TXCSR_TXPKTRDY);
}

static void hw_in_send(const uint8_t *src, uint32_t n)
{
	uint32_t csr;

	ep_select(1u);
	if (n)
		fifo_write(1u, src, n);
	csr = R16(M_TXCSR);
	R16(M_TXCSR) = (uint16_t)((csr & ~(0x0080u | 0x0020u | 0x0004u)) | TXCSR_TXPKTRDY);
}

static void hw_stall(int ep_in, int on)
{
	uint32_t csr;

	ep_select(1u);
	if (ep_in) {
		csr = R16(M_TXCSR);
		if (on)
			csr = (csr | TXCSR_SENDSTALL) & ~0x0020u;
		else
			csr = ((csr & ~(TXCSR_SENDSTALL | 0x0020u)) | TXCSR_CLRTOG);
		R16(M_TXCSR) = (uint16_t)csr;
	} else {
		csr = R16(M_RXCSR);
		if (on)
			csr = (csr | RXCSR_SENDSTALL) & ~0x0040u;
		else
			csr = ((csr & ~(RXCSR_SENDSTALL | 0x0040u)) | RXCSR_CLRTOG);
		R16(M_RXCSR) = (uint16_t)csr;
	}
}

static struct msc_hw HW = { hw_out_avail, hw_out_read, hw_in_ready, hw_in_send, hw_stall, 64u };

static void ep1_configure(uint32_t maxp)
{
	/* dynamic FIFOs: ep1 TX 512 bytes at 64, ep1 RX 512 bytes at 576 (u-boot sunxi_musb_mode_cfg); size code log2(512 / 8) = 6 */
	ep_select(1u);
	R8(M_TXFIFOSZ) = 6u;
	R16(M_TXFIFOADD) = 64u >> 3;
	R8(M_RXFIFOSZ) = 6u;
	R16(M_RXFIFOADD) = 576u >> 3;
	R16(M_TXMAXP) = (uint16_t)maxp;
	R16(M_RXMAXP) = (uint16_t)maxp;
	R16(M_TXCSR) = TXCSR_CLRTOG | TXCSR_FLUSH;
	R16(M_TXCSR) = TXCSR_CLRTOG | TXCSR_FLUSH;
	R16(M_RXCSR) = RXCSR_CLRTOG | RXCSR_FLUSH;
	R16(M_RXCSR) = RXCSR_CLRTOG | RXCSR_FLUSH;
}

/* ---------------------------------------------------------------- endpoint 0 */
static void ep0_send_chunk(void)
{
	uint32_t n = M.ep0_left > 64u ? 64u : M.ep0_left, csr = CSR0_TXPKTRDY;

	ep_select(0u);
	if (n)
		fifo_write(0u, M.ep0_data, n);
	M.ep0_data += n;
	M.ep0_left -= n;
	if (M.ep0_left) {
		/* more packets follow */
	} else if (n == 64u && M.ep0_zlp == 1u) {
		M.ep0_zlp = 2u;                              /* exact multiple of 64 but shorter than wLength: a zero-length packet follows */
	} else {
		M.ep0_zlp = 0u;
		csr |= CSR0_DATAEND;                         /* the last packet of the data stage */
		M.ep0_state = 0u;
	}
	R16(M_CSR0) = (uint16_t)csr;
}

static void ep0_poll(void)
{
	uint32_t csr;

	ep_select(0u);
	csr = R16(M_CSR0);
	if (csr & CSR0_SENTSTALL) {
		R16(M_CSR0) = (uint16_t)(csr & ~CSR0_SENTSTALL);
		M.ep0_state = 0u;
	}
	if (csr & CSR0_SETUPEND) {
		R16(M_CSR0) = CSR0_SVDSETUP;
		M.ep0_state = 0u;
	}
	if (M.addr_pending >= 0 && !(csr & (CSR0_RXPKTRDY | CSR0_TXPKTRDY)) && (M.ep0_irq || (timer_ms() - M.addr_wait_ms) >= 20u)) {
		R8(M_FADDR) = (uint8_t)M.addr_pending;       /* after the status stage of SET_ADDRESS (EP0 interrupt flag; 20 ms fallback) */
		M.addr_pending = -1;
	}
	if (csr & CSR0_RXPKTRDY) {
		uint8_t s[8];
		const uint8_t *data = 0;
		uint32_t len = 0u, cnt = R16(M_COUNT0), wlen;
		int addr = -1, r;

		if (cnt != 8u) {                             /* not a SETUP packet we understand */
			R16(M_CSR0) = CSR0_SVDRXPKT | CSR0_SENDSTALL | CSR0_FLUSH;
			return;
		}
		fifo_read(0u, s, 8u);
		wlen = (uint32_t)s[6] | ((uint32_t)s[7] << 8);
		r = msc_setup(s, &data, &len, &addr);
		ep_select(0u);                               /* msc_setup may have touched endpoint 1 (halt clearing): INDEX is shared */
		if (r < 0) {
			R16(M_CSR0) = CSR0_SVDRXPKT | CSR0_SENDSTALL;
		} else if (r == 0) {
			if (addr >= 0) {
				M.addr_pending = addr;
				M.addr_wait_ms = timer_ms();
				M.ep0_irq = 0u;
			}
			R16(M_CSR0) = CSR0_SVDRXPKT | CSR0_DATAEND;
		} else {
			M.ep0_data = data;
			M.ep0_left = len;
			M.ep0_zlp = (len && len < wlen && (len % 64u) == 0u) ? 1u : 0u;
			M.ep0_state = 1u;
			R16(M_CSR0) = CSR0_SVDRXPKT;
			if (!len) {                              /* nothing to send: status only */
				R16(M_CSR0) = CSR0_SVDRXPKT | CSR0_DATAEND;
				M.ep0_state = 0u;
			} else {
				ep0_send_chunk();
			}
		}
		return;
	}
	if (M.ep0_state == 1u && !(csr & CSR0_TXPKTRDY)) {
		if (M.ep0_left || M.ep0_zlp == 2u)
			ep0_send_chunk();
		else
			M.ep0_state = 0u;
	}
}

/* ---------------------------------------------------------------- start / stop / poll */
static void bus_reset(void)
{
	uint32_t hs = (R8(M_POWER) & POWER_HSMODE) ? 1u : 0u;

	M.reset_seen = 1u;
	M.hs = hs;
	M.ep0_state = 0u;
	M.addr_pending = -1;
	R8(M_FADDR) = 0u;
	HW.maxp = hs ? 512u : 64u;
	msc_bus_reset();
	msc_set_maxp(HW.maxp);
	ep1_configure(HW.maxp);
}

int musb_start(const struct msc_disk *disk)
{
	uint32_t i;

	for (i = 0u; i < sizeof(M); i++)
		((uint8_t *)&M)[i] = 0u;
	M.addr_pending = -1;
	/* clocks and resets: bus gate + reset of the OTG block (ccu-suniv-f1c100s.c: 0x060 bit 24, 0x2C0 bit 24), PHY gate + reset (0x0CC bits 1, 0) */
	wr(CCU_BUS_GATE0, rd(CCU_BUS_GATE0) | (1u << 24));
	wr(CCU_BUS_RST0, rd(CCU_BUS_RST0) | (1u << 24));
	wr(CCU_BASE + 0x0CCu, rd(CCU_BASE + 0x0CCu) | 3u);
	udelay(100u);
	wr(0x01C00004u, (rd(0x01C00004u) & ~3u) | 1u);               /* SRAM controller: FIFO RAM to the OTG (u-boot USBC_ConfigFIFO_Base) */
	/* PHY tuning as phy-sun4i-usb.c for PHY 0 */
	phy_write(0x0Cu, 1u, 1u);                                     /* PHY_RES45_CAL_EN */
	phy_write(0x20u, (1u << 4) | (1u << 2), 5u);                  /* TX amplitude / rate */
	phy_write(0x2Au, 3u, 2u);                                     /* disconnect threshold */
	/* glue: D+/D- pull-ups, ID pull-up, ID forced high (peripheral), VBUS forced valid (u-boot sunxi_musb_init / enable) */
	iscr_update(0x3u << 14 | 0x3u << 12, (1u << 16) | (1u << 17) | (0x3u << 14) | (0x3u << 12));
	ep_select(0u);
	R8(M_FADDR) = 0u;
	R8(M_VEND0) = 0u;                                             /* PIO mode */
	HW.maxp = 64u;
	msc_init(disk, &HW);
	R8(M_INTRUSBE) = 0xFFu;
	R16(M_INTRTXE) = 0x0003u;
	R16(M_INTRRXE) = 0x0002u;
	(void)R8(M_INTRUSB);
	R8(M_INTRUSB) = 0xFFu;                                        /* flags are write-1-to-clear */
	R16(M_INTRTX) = 0xFFFFu;
	R16(M_INTRRX) = 0xFFFFu;
	ep1_configure(64u);
	R8(M_POWER) = POWER_HSENAB | POWER_SOFTCONN;                  /* connect */
	M.started = 1u;
	return 0;
}

void musb_stop(void)
{
	if (!M.started)
		return;
	R8(M_POWER) = 0u;                                             /* soft-disconnect: the host sees the device vanish */
	iscr_update((1u << 16) | (0x3u << 12), 0u);
	mdelay(20u);
	wr(CCU_BASE + 0x0CCu, rd(CCU_BASE + 0x0CCu) & ~3u);
	wr(CCU_BUS_RST0, rd(CCU_BUS_RST0) & ~(1u << 24));
	wr(CCU_BUS_GATE0, rd(CCU_BUS_GATE0) & ~(1u << 24));
	M.started = 0u;
}

void musb_poll(void)
{
	uint32_t usb;

	if (!M.started)
		return;
	usb = R8(M_INTRUSB);
	if (usb) {
		R8(M_INTRUSB) = (uint8_t)usb;
		if (usb & INTR_RESET)
			bus_reset();
		if (usb & INTR_SUSPEND)
			M.suspended = 1u;
		if (usb & INTR_RESUME)
			M.suspended = 0u;
	}
	{
		uint32_t tx = R16(M_INTRTX), rx = R16(M_INTRRX);

		if (tx) {
			R16(M_INTRTX) = (uint16_t)tx;
			if (tx & 1u)
				M.ep0_irq = 1u;
		}
		if (rx)
			R16(M_INTRRX) = (uint16_t)rx;
	}
	ep0_poll();
	msc_poll();
}

int musb_reset_seen(void)
{
	return (int)M.reset_seen;
}

int musb_configured(void)
{
	return msc_configured();
}

uint32_t musb_high_speed(void)
{
	return M.hs;
}

const struct msc_stats *musb_stats(void)
{
	return msc_get_stats();
}
