/* SMHC0 driver. The loader build (ET15C_LOADER) is the proven 1-bit 12 MHz PIO path only. The OS build can switch the card to the
 * 4-bit bus and, after a CMD6 high-speed switch, to 50 MHz like the stock firmware (analysis/hwspec/sec_lcd_sd_cfg_boot.md 5.1), and
 * moves 32-byte aligned buffers with the SMHC's internal DMA (IDMAC, chained descriptors, Linux sunxi-mmc.c register layout).
 * Every step is verified (the MBR read back in the new mode must match the 1-bit read); any later transfer error drops back to
 * 1-bit 12 MHz PIO and retries once, so every SD user (FatFs, settings blocks, USB disk) keeps working on a card or a board that
 * does not take the fast modes. */
#include "sd.h"
#include "soc.h"
#include "gpio.h"
#include "timer.h"
#ifndef ET15C_LOADER
#include "mmu.h"
#endif

#define CCU_SMHC0_CLK 0x01C20088u
#define SD_BASE   0x01C0F000u
#define SD_GCTL   (SD_BASE + 0x00u)
#define SD_CKCR   (SD_BASE + 0x04u)
#define SD_TMOR   (SD_BASE + 0x08u)
#define SD_BWDR   (SD_BASE + 0x0Cu)
#define SD_BKSR   (SD_BASE + 0x10u)
#define SD_BYCR   (SD_BASE + 0x14u)
#define SD_CMDR   (SD_BASE + 0x18u)
#define SD_CAGR   (SD_BASE + 0x1Cu)
#define SD_RESP0  (SD_BASE + 0x20u)
#define SD_IMKR   (SD_BASE + 0x30u)
#define SD_RISR   (SD_BASE + 0x38u)
#define SD_STAR   (SD_BASE + 0x3Cu)
#define SD_FIFO   (SD_BASE + 0x200u)
#define SD_FTRGL  (SD_BASE + 0x40u)
#define SD_DMAC   (SD_BASE + 0x80u)
#define SD_DLBA   (SD_BASE + 0x84u)
#define SD_IDST   (SD_BASE + 0x88u)
#define SD_IDIE   (SD_BASE + 0x8Cu)

#define CCU_400K  0x8002000Eu                             /* OSC24M / 4 / 15 */
#define CCU_12M   0x80500001u                             /* OSC24M / 2, sample phase 5 (the SPL's and the stock SDSC speed) */
#define CCU_50M   0x8140030Bu                             /* PLL_PERIPH 600 MHz / 12, sample phase 4, output phase 3 (stock after CMD6) */

#define CMD_START   (1u << 31)
#define CMD_UPCLK   ((1u << 21) | (1u << 13))
#define CMD_INITSEQ (1u << 15)
#define CMD_AUTOSTP (1u << 12)
#define CMD_WRITE   (1u << 10)
#define CMD_DATA    ((1u << 9) | (1u << 13))
#define R_R1        ((1u << 6) | (1u << 8))
#define R_R2        ((1u << 6) | (1u << 7) | (1u << 8))
#define R_R3        (1u << 6)
#define RI_DONE     (1u << 2)
#define RI_DATA     (1u << 3)
#define RI_AUTO     (1u << 14)
#define RI_RESPTMO  (1u << 8)
#define RI_ERRORS   ((1u << 1) | (1u << 6) | (1u << 7) | (1u << 8) | (1u << 9) | (1u << 11) | (1u << 12) | (1u << 13) | (1u << 15))

static uint32_t ccs, rca, blocks, ready, last_err, cap_tried;
#ifndef ET15C_LOADER
static uint32_t bus4, hs, dma_on, fast_falls;          /* the fast modes in use; how often a transfer error dropped them */
#endif
void (*sd_idle_hook)(void);                            /* served during long card-busy waits (never touches the card) */

static uint32_t tk(void)
{
	return (uint32_t)timer_ticks_24m();
}

static int within(uint32_t t, uint32_t ms)
{
	return (tk() - t) < ms * 24000u;
}

static void wait_us(uint32_t us)
{
	uint32_t t = tk();

	while ((tk() - t) < us * 24u)
		;
}

static int upclk(void)
{
	uint32_t t = tk();

	wr(SD_RISR, 0xFFFFFFFFu);
	wr(SD_CMDR, CMD_START | CMD_UPCLK);
	while (rd(SD_CMDR) & CMD_START)
		if (!within(t, 200u))
			return -1;
	wr(SD_RISR, 0xFFFFFFFFu);
	return 0;
}

static int ctl_reset(void)
{
	uint32_t t = tk();

	wr(SD_GCTL, 7u);
	while (rd(SD_GCTL) & 7u)
		if (!within(t, 20u))
			return -1;
	return 0;
}

/* 0 ok, else the RINT (never 0) */
static uint32_t cmd(uint32_t idx, uint32_t arg, uint32_t flags, uint32_t *resp, int busy)
{
	uint32_t t = tk(), rint;

	wr(SD_RISR, 0xFFFFFFFFu);
	wr(SD_CAGR, arg);
	wr(SD_CMDR, CMD_START | flags | idx);
	do {
		rint = rd(SD_RISR);
		if (rint & (RI_DONE | RI_ERRORS))
			break;
	} while (within(t, 300u));
	last_err = rint;
	if (!(rint & (RI_DONE | RI_ERRORS)))
		return 0x80000000u;
	if (resp && (flags & (1u << 6))) {
		if (flags & (1u << 7)) {
			resp[0] = rd(SD_RESP0 + 12u);
			resp[1] = rd(SD_RESP0 + 8u);
			resp[2] = rd(SD_RESP0 + 4u);
			resp[3] = rd(SD_RESP0);
		} else {
			resp[0] = rd(SD_RESP0);
		}
	}
	if (rint & RI_ERRORS)
		return rint;
	wr(SD_RISR, rint & ~RI_DATA);
	if (busy) {
		t = tk();
		while (rd(SD_STAR) & (1u << 9))
			if (!within(t, 1500u))
				return 0x40000000u;
	}
	return 0;
}

static void pins_and_clocks(void)
{
	uint32_t pin;

	for (pin = 0u; pin < 6u; pin++) {                     /* PF0-PF5 function 2, pull-up */
		wr(0x01C208B4u, (rd(0x01C208B4u) & ~(0xFu << (pin * 4u))) | (2u << (pin * 4u)));
		wr(0x01C208D0u, (rd(0x01C208D0u) & ~(3u << (pin * 2u))) | (1u << (pin * 2u)));
	}
	wr(CCU_BUS_GATE0, rd(CCU_BUS_GATE0) | (1u << 8));
}

static void csd_capacity(const uint32_t *r)
{
	if ((r[0] >> 30) == 1u) {
		blocks = (((r[1] & 0x3Fu) << 16) | (r[2] >> 16)) + 1u;
		blocks <<= 10;
	} else {
		uint32_t c = ((r[1] & 0x3FFu) << 2) | (r[2] >> 30), mult = (r[2] >> 15) & 7u, bl = (r[1] >> 16) & 0xFu;
		blocks = ((c + 1u) << (mult + 2u)) << bl >> 9;
	}
}

/* controller registers for 1-bit PIO operation at 12 MHz (card already clocked at 12 MHz) */
static int ctl_setup(uint32_t ccu_clk)
{
	wr(CCU_SMHC0_CLK, ccu_clk);
	wait_us(100u);
	if (ctl_reset() < 0)
		return -1;
	wr(SD_GCTL, 0u);
	wr(SD_IMKR, 0u);
	wr(SD_TMOR, 0xFFFFFFFFu);
	wr(SD_BWDR, 0u);
	wr(SD_BKSR, 512u);
	wr(SD_CKCR, (1u << 16) | (1u << 17));
	return upclk();
}

static int full_init(void)
{
	uint32_t r, resp[4], t, v2 = 0;

	pins_and_clocks();
	wr(CCU_BUS_RST0, rd(CCU_BUS_RST0) & ~(1u << 8));
	wait_us(100u);
	wr(CCU_BUS_RST0, rd(CCU_BUS_RST0) | (1u << 8));
	wait_us(100u);
	if (ctl_setup(0x8002000Eu) < 0)                       /* OSC24M / 4 / 15 = 400 kHz */
		return -1;
	if (cmd(0u, 0u, CMD_INITSEQ, 0, 0))
		return -2;
	wait_us(2000u);
	r = cmd(8u, 0x1AAu, R_R1, resp, 0);
	if (!r && (resp[0] & 0xFFFu) == 0x1AAu)
		v2 = 1u;
	else if (r && !(r & RI_RESPTMO))
		return -3;
	t = tk();
	for (;;) {
		if (cmd(55u, 0u, R_R1, resp, 0) || cmd(41u, (v2 ? (1u << 30) : 0u) | 0x00FF8000u, R_R3, resp, 0))
			return -4;
		if (resp[0] & 0x80000000u) {
			ccs = (resp[0] >> 30) & 1u;
			break;
		}
		if (!within(t, 1500u))
			return -5;
		wait_us(5000u);
	}
	if (cmd(2u, 0u, R_R2, resp, 0))
		return -6;
	if (cmd(3u, 0u, R_R1, resp, 0))
		return -7;
	rca = resp[0] >> 16;
	if (cmd(9u, rca << 16, R_R2, resp, 0))
		return -8;
	csd_capacity(resp);
	if (cmd(7u, rca << 16, R_R1, resp, 1))
		return -9;
	if (cmd(16u, 512u, R_R1, resp, 0))
		return -10;
	wr(SD_CKCR, rd(SD_CKCR) & ~(1u << 16));
	if (upclk() < 0)
		return -11;
	wr(CCU_SMHC0_CLK, 0x80500001u);                       /* 12 MHz */
	wait_us(100u);
	wr(SD_CKCR, rd(SD_CKCR) | (1u << 16) | (1u << 17));
	return upclk();
}

int sd_attach(void)
{
	volatile uint32_t *r = (volatile uint32_t *)0xAC00u;
	uint32_t resp[4];
	int rc;

	ready = 0u;
#ifndef ET15C_LOADER
	bus4 = hs = dma_on = 0u;
#endif
	/* The SPL left the card selected (transfer state) at 12 MHz; its RCA/OCR are in the results block while the
	 * magic is valid (the application clears +0x120 after importing, +0x14C/+0x148 stay). */
	if (r[0] == 0x31424453u && r[0x148u / 4u] & 0x80000000u && r[0x14Cu / 4u]) {
		pins_and_clocks();
		if (ctl_setup(0x80500001u) == 0) {
			rca = r[0x14Cu / 4u];
			ccs = (r[0x148u / 4u] >> 30) & 1u;
			if (!cmd(13u, rca << 16, R_R1, resp, 0) && ((resp[0] >> 9) & 0xFu) == 4u) {
				/* capacity: CSD can only be read in stand-by; derive it lazily, 0 = unknown */
				blocks = 0u;
				ready = 1u;
				return 0;
			}
		}
	}
	rc = full_init();
	if (rc < 0)
		return rc;
	ready = 1u;
	return 0;
}

int sd_ready(void)
{
	return (int)ready;
}

uint32_t sd_blocks(void)
{
	return blocks;
}

/* capacity in blocks; after the SPL hand-over the CSD has not been read: deselect the card, read the CSD (CMD9 needs stand-by),
 * select it again. 0 = unknown. Only for idle moments (no transfer in flight). */
uint32_t sd_capacity(void)
{
	uint32_t resp[4], b = 0u;
	int i, sel = -1;

	if (blocks || !ready || cap_tried)                       /* one probe per session (it deselects the card for a moment) */
		return blocks;
	cap_tried = 1u;
	if (cmd(7u, 0u, 0u, 0, 0) == 0 && cmd(9u, rca << 16, R_R2, resp, 0) == 0) {
		csd_capacity(resp);
		b = blocks;
		blocks = 0u;
	}
	for (i = 0; i < 3 && sel; i++)                           /* E4: select the card again - three tries */
		sel = cmd(7u, rca << 16, R_R1, resp, 1) ? -1 : 0;
	if (sel) {                                               /* still in stand-by: bring it back with a full initialisation (a card must never be lost to a probe) */
		ready = 0u;
		if (sd_attach() != 0)
			return 0u;
#ifndef ET15C_LOADER
		(void)sd_speed_up();
#endif
		if (!b)
			b = blocks;
	}
	if (ccs && (b & 1023u))                                  /* a block-addressed card's capacity is a multiple of 1024 blocks: anything else is a bad decode */
		b = 0u;
	blocks = b;
	return blocks;
}

uint32_t sd_last_error(void)
{
	return last_err;
}

static int fail_reset(void)
{
	uint32_t resp[4];

	(void)ctl_reset();
	wr(SD_GCTL, 0u);
	wr(SD_CKCR, (1u << 16) | (1u << 17));
	(void)upclk();
	(void)cmd(12u, 0u, R_R1, resp, 1);
	return -1;
}

/* FatFs hands over buffers at any byte offset (after the partial first sector of a write / read): ARM9 word accesses at an
 * unaligned address rotate (load) or drop the low address bits (store), so those go byte by byte. */
static uint32_t get_unal(const uint32_t *buf, uint32_t i)
{
	const uint8_t *b = (const uint8_t *)buf + i * 4u;

	return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static void put_unal(uint32_t *buf, uint32_t i, uint32_t v)
{
	uint8_t *b = (uint8_t *)buf + i * 4u;

	b[0] = (uint8_t)v;
	b[1] = (uint8_t)(v >> 8);
	b[2] = (uint8_t)(v >> 16);
	b[3] = (uint8_t)(v >> 24);
}

static int busy_wait(void);

static int xfer_pio(int write, uint32_t lba, uint32_t n, uint32_t *buf)
{
	uint32_t resp[4], i, t, words = n * 128u, rint;
	uint32_t unal = (uint32_t)(uintptr_t)buf & 3u;

	if (!ready || n == 0u || n > 2048u)
		return -1;
	wr(SD_GCTL, (1u << 31) | 2u);
	t = tk();
	while (rd(SD_GCTL) & 2u)
		if (!within(t, 20u))
			return -1;
	wr(SD_BKSR, 512u);
	wr(SD_BYCR, n * 512u);
	if (cmd(write ? ((n > 1u) ? 25u : 24u) : ((n > 1u) ? 18u : 17u), ccs ? lba : lba << 9,
	        R_R1 | CMD_DATA | (write ? CMD_WRITE : 0u) | ((n > 1u) ? CMD_AUTOSTP : 0u), resp, 0))
		return fail_reset();
	for (i = 0u; i < words; i++) {
		t = tk();
		if (write) {
			while (rd(SD_STAR) & 8u) {                    /* FIFO full */
				rint = rd(SD_RISR);
				if ((rint & RI_ERRORS) || !within(t, 500u)) {
					last_err = rint;
					return fail_reset();
				}
			}
			wr(SD_FIFO, unal ? get_unal(buf, i) : buf[i]);
		} else {
			while (rd(SD_STAR) & 4u) {                    /* FIFO empty */
				rint = rd(SD_RISR);
				if ((rint & RI_ERRORS) || !within(t, 500u)) {
					last_err = rint;
					return fail_reset();
				}
			}
			if (unal)
				put_unal(buf, i, rd(SD_FIFO));
			else
				buf[i] = rd(SD_FIFO);
		}
	}
	t = tk();
	while (!(rd(SD_RISR) & RI_DATA)) {
		if ((rd(SD_RISR) & RI_ERRORS) || !within(t, 1000u)) {
			last_err = rd(SD_RISR);
			return fail_reset();
		}
	}
	if (rd(SD_RISR) & RI_ERRORS) {                        /* a data CRC error comes together with "data over": the block is not good */
		last_err = rd(SD_RISR);
		return fail_reset();
	}
	if (n > 1u) {
		t = tk();
		while (!(rd(SD_RISR) & RI_AUTO)) {
			if ((rd(SD_RISR) & RI_ERRORS) || !within(t, 500u)) {
				last_err = rd(SD_RISR);
				return fail_reset();
			}
		}
	}
	wr(SD_RISR, 0xFFFFFFFFu);
	return write ? busy_wait() : 0;
}

/* after a write: programming, CMD13 until READY_FOR_DATA and the state is no longer prg */
static int busy_wait(void)
{
	uint32_t resp[4], t = tk();

	for (;;) {
		if (cmd(13u, rca << 16, R_R1, resp, 0))
			return -1;
		if ((resp[0] & (1u << 8)) && ((resp[0] >> 9) & 0xFu) != 7u)
			return 0;
		if (!within(t, 2500u))
			return -1;
		wait_us(300u);
		if (sd_idle_hook)
			sd_idle_hook();
	}
}

#ifdef ET15C_LOADER
static int xfer(int write, uint32_t lba, uint32_t n, uint32_t *buf)
{
	return xfer_pio(write, lba, n, buf);
}
#else
/* ---------------------------------------------------------------- IDMAC (internal DMA of the SMHC) */
#define DES_OWN (1u << 31)
#define DES_CH  (1u << 4)
#define DES_FD  (1u << 3)
#define DES_LD  (1u << 2)
#define DES_DIC (1u << 1)
#define DES_CHUNK 4096u                                   /* per descriptor: fits the 13-bit (sun4i) and the 16-bit (sun7i) size field */
#define DMA_MAX_BLOCKS 128u                               /* 64 KiB per command: 16 descriptors */

struct idma_des { uint32_t cfg, size, buf, next; };
static struct idma_des des[DMA_MAX_BLOCKS * 512u / DES_CHUNK] __attribute__((aligned(32)));

static void gctl_pio(void)
{
	wr(SD_DMAC, 0u);                                      /* IDMAC off */
	wr(SD_GCTL, (rd(SD_GCTL) & ~(1u << 5)) | (1u << 31)); /* DMA off, FIFO by the AHB (CPU) */
}

static int xfer_dma(int write, uint32_t lba, uint32_t n, uint32_t *buf)
{
	uint32_t resp[4], t, bytes = n * 512u, nd, i, rint, idst, want;
	uint32_t a = (uint32_t)(uintptr_t)buf;

	nd = (bytes + DES_CHUNK - 1u) / DES_CHUNK;
	for (i = 0; i < nd; i++) {
		uint32_t len = bytes - i * DES_CHUNK > DES_CHUNK ? DES_CHUNK : bytes - i * DES_CHUNK;

		des[i].cfg = DES_OWN | DES_CH | DES_DIC | (i == 0u ? DES_FD : 0u);
		des[i].size = len;
		des[i].buf = a + i * DES_CHUNK;
		des[i].next = (uint32_t)(uintptr_t)&des[i + 1u];
	}
	des[nd - 1u].cfg = (des[nd - 1u].cfg & ~DES_DIC) | DES_LD;
	des[nd - 1u].next = 0u;
	dcache_clean_range((uint32_t)(uintptr_t)des, nd * sizeof(des[0]));
	if (write)
		dcache_clean_range(a, bytes);                     /* the data must be in the DRAM before the IDMAC reads it */
	else
		dcache_inv_range(a, bytes);                       /* 32-byte aligned, whole lines: no stale line may cover the DMA's data */
	wr(SD_GCTL, (rd(SD_GCTL) & ~(1u << 31)) | (1u << 5) | (1u << 2) | (1u << 1));   /* DMA path, reset FIFO + DMA */
	t = tk();
	while (rd(SD_GCTL) & 6u)
		if (!within(t, 20u)) {
			gctl_pio();
			return -1;
		}
	wr(SD_DMAC, 1u);                                      /* IDMAC soft reset */
	wr(SD_DLBA, (uint32_t)(uintptr_t)des);
	wr(SD_IDST, 0xFFFFFFFFu);
	wr(SD_IDIE, write ? 0u : 2u);                         /* polled; the receive flag enabled like Linux does (the SMHC IRQ is not routed) */
	wr(SD_DMAC, (1u << 7) | (1u << 1));                   /* IDMAC on, fixed burst */
	wr(SD_BKSR, 512u);
	wr(SD_BYCR, bytes);
	if (cmd(write ? ((n > 1u) ? 25u : 24u) : ((n > 1u) ? 18u : 17u), ccs ? lba : lba << 9,
	        R_R1 | CMD_DATA | (write ? CMD_WRITE : 0u) | ((n > 1u) ? CMD_AUTOSTP : 0u), resp, 0)) {
		gctl_pio();
		return fail_reset();
	}
	want = RI_DATA | (n > 1u ? RI_AUTO : 0u);
	t = tk();
	for (;;) {
		rint = rd(SD_RISR);
		idst = rd(SD_IDST);
		if ((rint & RI_ERRORS) || (idst & ((1u << 2) | (1u << 4) | (1u << 5)))) {
			last_err = rint | (idst << 16);
			gctl_pio();
			return fail_reset();
		}
		if ((rint & want) == want && (write || (idst & 2u) || rd(SD_BASE + 0x4Cu) >= bytes))
			break;                                        /* reads: also every byte through the bus interface (IDMAC RX or BIU count) */
		if (!within(t, 1500u)) {
			last_err = rint | (idst << 16);
			gctl_pio();
			return fail_reset();
		}
	}
	wr(SD_IDST, 0xFFFFFFFFu);
	wr(SD_RISR, 0xFFFFFFFFu);
	gctl_pio();
	return write ? busy_wait() : 0;
}

/* CMD6 (SWITCH_FUNC) with its 64-byte status block, PIO; 0 ok */
static int switch_func(uint32_t arg, uint8_t *st)
{
	uint32_t resp[4], i, t, w;

	wr(SD_GCTL, (rd(SD_GCTL) & ~(1u << 5)) | (1u << 31) | 2u);
	t = tk();
	while (rd(SD_GCTL) & 2u)
		if (!within(t, 20u))
			return -1;
	wr(SD_BKSR, 64u);
	wr(SD_BYCR, 64u);
	if (cmd(6u, arg, R_R1 | CMD_DATA, resp, 0)) {
		wr(SD_BKSR, 512u);
		(void)fail_reset();
		return -1;
	}
	for (i = 0; i < 16u; i++) {
		t = tk();
		while (rd(SD_STAR) & 4u)
			if ((rd(SD_RISR) & RI_ERRORS) || !within(t, 100u)) {
				wr(SD_BKSR, 512u);
				(void)fail_reset();
				return -1;
			}
		w = rd(SD_FIFO);
		st[i * 4u] = (uint8_t)w;
		st[i * 4u + 1u] = (uint8_t)(w >> 8);
		st[i * 4u + 2u] = (uint8_t)(w >> 16);
		st[i * 4u + 3u] = (uint8_t)(w >> 24);
	}
	t = tk();
	while (!(rd(SD_RISR) & RI_DATA))
		if ((rd(SD_RISR) & RI_ERRORS) || !within(t, 100u)) {
			wr(SD_BKSR, 512u);
			(void)fail_reset();
			return -1;
		}
	if (rd(SD_RISR) & RI_ERRORS) {
		wr(SD_BKSR, 512u);
		(void)fail_reset();
		return -1;
	}
	wr(SD_RISR, 0xFFFFFFFFu);
	wr(SD_BKSR, 512u);
	return 0;
}

static int set_card_clock(uint32_t ccu)
{
	wr(SD_CKCR, rd(SD_CKCR) & ~(1u << 16));
	if (upclk() < 0)
		return -1;
	wr(CCU_SMHC0_CLK, ccu);
	wait_us(100u);
	wr(SD_CKCR, rd(SD_CKCR) | (1u << 16) | (1u << 17));
	return upclk();
}

static int set_width(uint32_t four)
{
	uint32_t resp[4];

	if (cmd(55u, rca << 16, R_R1, resp, 0) || cmd(6u, four ? 2u : 0u, R_R1, resp, 0))
		return -1;
	wr(SD_BWDR, four ? 1u : 0u);
	bus4 = four;
	return 0;
}

/* back to the proven mode: 1-bit, 12 MHz, PIO (the card may stay in high-speed timing, harmless at 12 MHz) */
static void slow_down(void)
{
	(void)ctl_reset();
	wr(SD_GCTL, 1u << 31);
	wr(SD_DMAC, 0u);
	wr(SD_BKSR, 512u);
	(void)set_card_clock(CCU_12M);
	hs = 0u;
	dma_on = 0u;
	if (bus4 && set_width(0u) != 0) {
		wr(SD_BWDR, 0u);
		bus4 = 0u;
	}
}

static uint32_t ref_blk[128] __attribute__((aligned(32)));
static uint32_t chk_blk[128] __attribute__((aligned(32)));

static int same_as_ref(void)
{
	uint32_t i;

	for (i = 0; i < 128u; i++)
		if (chk_blk[i] != ref_blk[i])
			return 0;
	return 1;
}

int sd_speed_up(void)
{
	uint8_t st[64];
	uint32_t pll;

	if (!ready)
		return -1;
	if (bus4 || hs || dma_on)
		return 0;
	if (xfer_pio(0, 0u, 1u, ref_blk) != 0)                /* the reference: LBA 0 read in the proven mode */
		return -1;
	/* 1. the 4-bit bus (ACMD6) - verified by reading the same block again */
	if (set_width(1u) == 0) {
		if (xfer_pio(0, 0u, 1u, chk_blk) != 0 || !same_as_ref())
			slow_down();
	} else {
		(void)fail_reset();
	}
	/* 2. high speed: CMD6 check, switch, 50 MHz from PLL_PERIPH (only when that PLL runs at 600 MHz) */
	pll = rd(CCU_PLL_PERIPH);
	if ((pll & (1u << 31)) && ((pll >> 8) & 0x1Fu) == 24u && ((pll >> 4) & 3u) == 0u &&
	    switch_func(0x00FFFFF1u, st) == 0 && (st[13] & 2u) && switch_func(0x80FFFFF1u, st) == 0 && (st[16] & 0xFu) == 1u) {
		wait_us(10u);
		if (set_card_clock(CCU_50M) == 0 && xfer_pio(0, 0u, 1u, chk_blk) == 0 && same_as_ref())
			hs = 1u;
		else
			(void)set_card_clock(CCU_12M);
	}
	/* 3. DMA - verified like the rest */
	wr(SD_FTRGL, 0x20070008u);                            /* burst 8, RX watermark 7, TX watermark 8 (Linux sunxi-mmc) */
	chk_blk[0] = ~ref_blk[0];
	dcache_clean_range((uint32_t)(uintptr_t)chk_blk, 32u);  /* the marker must be in the DRAM: only a real DMA write replaces it */
	if (xfer_dma(0, 0u, 1u, chk_blk) == 0 && same_as_ref())
		dma_on = 1u;
	else
		gctl_pio();
	return 0;
}

uint32_t sd_mode(void)
{
	return (bus4 ? 1u : 0u) | (hs ? 2u : 0u) | (dma_on ? 4u : 0u) | (fast_falls << 8);
}

static int xfer(int write, uint32_t lba, uint32_t n, uint32_t *buf)
{
	int r;

	if (!ready || n == 0u || n > 2048u)
		return -1;
	if (dma_on && !((uint32_t)(uintptr_t)buf & 31u)) {
		uint32_t done = 0u;

		r = 0;
		while (done < n && r == 0) {
			uint32_t k = n - done > DMA_MAX_BLOCKS ? DMA_MAX_BLOCKS : n - done;

			r = xfer_dma(write, lba + done, k, buf + done * 128u);
			if (r == 0)
				done += k;
		}
		if (r == 0)
			return 0;
	} else {
		r = xfer_pio(write, lba, n, buf);
		if (r == 0 || !(bus4 || hs))
			return r;
	}
	/* a transfer failed in a fast mode: the proven mode from now on, one retry */
	fast_falls++;
	slow_down();
	return xfer_pio(write, lba, n, buf);
}
#endif

int sd_read(uint32_t lba, uint32_t n, void *buf)
{
	return xfer(0, lba, n, (uint32_t *)buf);
}

int sd_write(uint32_t lba, uint32_t n, const void *buf)
{
	return xfer(1, lba, n, (uint32_t *)(uintptr_t)buf);
}
