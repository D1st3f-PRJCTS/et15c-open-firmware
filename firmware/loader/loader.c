/* ET15C loader: second boot stage, loaded by the SPL from the raw area (ET15APP1 image at LBA 64).
 *
 *   1. mount the FAT partition and load 0:/ET15C/OS.BIN   (an ET15APP1 image = header + payload, e.g. out/m3.app)
 *   2. missing / unreadable / bad header / bad CRC -> the raw copy of the OS at LBA 256 (header) + 257..
 *   3. both failed -> the camera switches itself off (AT32 0x21 00) - a normal user never sits in FEL with the power latched; with OK held (a developer)
 *      the BROM FEL routine instead (same epilogue as the SPL). Error codes in the results block 0xAC00+0x128. (FEL is also reachable by OK + Power
 *      at power-on: the SPL's escape.)
 * The OS is updated by copying a new OS.BIN to the card (card reader, or the camera's own USB disk mode).
 * The card is left selected at 12 MHz and the SPL's results block stays untouched, so the OS imports the card like after the SPL.
 */
#include <stdint.h>
#include "ff.h"
#include "sd.h"
#include "timer.h"
#include "soc.h"

#define RES ((volatile uint32_t *)0xAC00u)
#define OS_LBA 256u                         /* raw copy of the OS: header block, payload follows */
#define OS_MAX_BLOCKS 1783u                 /* LBA 257..2039 (2040.. = palette cache + settings) */
#define LOAD_MIN 0x80080000u
#define LOAD_MAX 0x81800000u

/* Safe boot: a boot-attempt record in the spare raw block LBA 2047 {magic, count, src, last_crc, bad_crc, check}. Only a REAL crash may count:
 *  - starts whose AT32 boot reason is not "button" (0x1998: charger / USB charge-only start, 0) are not counted at all;
 *  - the OS clears the count as soon as its main loop runs (~2 s), on every orderly power-off and when the charge screen is left (store_boot_ok),
 *    so a quick on/off cycle never counts;
 *  - crashes AFTER that point are caught by a DRAM marker: the OS writes "RUN!" (0x80001010) when its main loop starts and clears it at every orderly
 *    power-off; a watchdog / exception reset keeps the DRAM, so finding "RUN!" (or the fault handler's "CRAS" block at 0x80001000) at the next start
 *    means the previous session crashed or hung. That is counted in `src` bits 8..15 (whatever the boot reason says) until the OS reports minutes of
 *    healthy running or an orderly power-off. A power loss leaves garbage in the DRAM, which never matches;
 *  - two counted starts / two crashes in a row that never got that far = that image crashes at start-up: an OS.BIN with that payload CRC is skipped (the raw copy
 *    runs); it is NOT blacklisted for good: when the raw copy has run healthily the OS lifts the mark and OS.BIN gets one more try (probation: a
 *    single crash blacklists it again), and a different OS.BIN (other CRC) is tried at once;
 *  - when the raw copy fails twice as well, the loader switches the camera off (never FEL with the power latched) and forgets the count.
 * SAVE held at power-on = the raw copy. */
#define BC_LBA 2047u
#define BC_MAGIC 0x544F4F42u                 /* "BOOT" */
#define BK_SAVE 0x08u
#define BK_OK 0x04u
#define SRC_PROBATION 0x10u                  /* in `src`: OS.BIN is on probation (one crash is enough) */
#define SRC_CRASH_SHIFT 8u                   /* in `src` bits 8..15: crashes seen after the main loop was up */
#define CRASH_ADDR 0x80001000u               /* src/fault.h */
#define CRASH_MAGIC 0x53415243u              /* "CRAS" */
#define RUN_ADDR 0x80001010u
#define RUN_MAGIC 0x214E5552u                /* "RUN!" */
#define REASON_BUTTON 0x1998u
struct bc { uint32_t magic, count, src, last_crc, bad_crc, chk; };
static uint32_t bcbuf[128];
static struct bc BC;
static int rec_ok;                           /* the card layout allows writing the record (no partition below LBA 2048), like the OS's raw_ok */
static int counted;                          /* this start is a normal button start: it counts */
static int crash_ev;                         /* the DRAM says the previous session crashed or hung after its main loop was up */

static uint32_t bc_sum(const struct bc *b)
{
	return b->magic ^ (b->count * 3u) ^ (b->src * 5u) ^ b->last_crc ^ (b->bad_crc * 7u) ^ 0x5A5A5A5Au;
}

static void bc_load(void)
{
	uint32_t i;
	const struct bc *p = (const struct bc *)bcbuf;

	BC.magic = BC.count = BC.src = BC.last_crc = BC.bad_crc = BC.chk = 0u;
	if (sd_read(BC_LBA, 1u, bcbuf) == 0 && p->magic == BC_MAGIC && p->chk == bc_sum(p))
		BC = *p;
	(void)i;
}

/* E7: the same rule as the OS: LBA 2047 may only be written when no partition starts below 2048 */
static int layout_ok(void)
{
	const uint8_t *m = (const uint8_t *)bcbuf;
	uint32_t i;

	if (sd_read(0u, 1u, bcbuf) != 0 || m[510] != 0x55u || m[511] != 0xAAu)
		return 0;
	for (i = 0; i < 4u; i++) {
		const uint8_t *e = m + 0x1BEu + i * 16u;
		uint32_t st = (uint32_t)e[8] | ((uint32_t)e[9] << 8) | ((uint32_t)e[10] << 16) | ((uint32_t)e[11] << 24);

		if (e[4] && st < 2048u)
			return 0;
	}
	return 1;
}

static void bc_store(void)
{
	uint32_t i;

	if (!rec_ok)
		return;

	for (i = 0; i < 128u; i++)
		bcbuf[i] = 0u;
	BC.magic = BC_MAGIC;
	BC.chk = bc_sum(&BC);
	*(struct bc *)bcbuf = BC;
	(void)sd_write(BC_LBA, 1u, bcbuf);
}

enum { LE_NOFILE = 0x20, LE_HDR, LE_RANGE, LE_READ, LE_CRC, LE_RAW_HDR, LE_RAW_RANGE, LE_RAW_READ, LE_RAW_CRC, LE_SD = 0x30 };

extern void fel_return(uint32_t brom_sp);

static FATFS fs;
static FIL fil;
static uint32_t hdr[128];                   /* 512-byte header block, 4-byte aligned */

static uint32_t crc32(const volatile uint8_t *p, uint32_t n, uint32_t crc)
{
	static const uint32_t nib[16] = { 0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu, 0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
	                                  0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu, 0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu };
	uint32_t i;

	crc = ~crc;
	for (i = 0; i < n; i++) {
		crc ^= p[i];
		crc = (crc >> 4) ^ nib[crc & 15u];
		crc = (crc >> 4) ^ nib[crc & 15u];
	}
	return ~crc;
}

/* header checks as in the SPL; fills load / entry / len; 0 ok */
static int hdr_check(uint32_t *load, uint32_t *entry, uint32_t *len, uint32_t *crc)
{
	static const char magic[8] = "ET15APP1";
	const uint8_t *b = (const uint8_t *)hdr;
	uint32_t i, c;

	for (i = 0; i < 8u; i++)
		if (b[i] != (uint8_t)magic[i])
			return 1;
	c = crc32(b, 0x1Cu, 0u);
	c = crc32(b + 0x20u, 0x20u, c);
	if (c != hdr[0x1Cu / 4u] || hdr[2] != 1u)
		return 1;
	*load = hdr[3];
	*entry = hdr[4];
	*len = hdr[5];
	*crc = hdr[6];
	if (!*len || (*load & 3u) || *load < LOAD_MIN || *load + *len > LOAD_MAX || *load + *len < *load || *entry < *load ||
	    *entry >= *load + *len || (*entry & 3u))
		return 2;
	return 0;
}

static void start_os(uint32_t entry, uint32_t src, uint32_t crc)
{
	if (counted || crash_ev) {
		if (counted)
			BC.count++;                               /* cleared by the OS ~2 s into its main loop / at every orderly power-off */
		BC.src = src | (BC.src & (SRC_PROBATION | (0xFFu << SRC_CRASH_SHIFT)));
		BC.last_crc = crc;
		bc_store();
	}
	RES[0x128u / 4u] = 0u;
	RES[0x160u / 4u] = src;                           /* 1 = OS.BIN, 2 = raw copy (the OS shows it on the diagnostics screen) */
	((void (*)(void))(uintptr_t)entry)();
	for (;;)
		;
}

static uint32_t t_ctrl0, t_intv0;

/* header of 0:/ET15C/OS.BIN: 0 = a valid image, *crc = its payload CRC */
static int file_peek(uint32_t *crc)
{
	uint32_t load, entry, len;
	UINT br;
	int r;

	if (f_open(&fil, "0:/ET15C/OS.BIN", FA_READ) != FR_OK)
		return LE_NOFILE;
	r = (f_read(&fil, hdr, 512u, &br) != FR_OK || br != 512u) ? LE_HDR : hdr_check(&load, &entry, &len, crc) ? LE_HDR : 0;
	f_close(&fil);
	return r;
}

static int load_file(void)
{
	uint32_t load, entry, len, crc;
	UINT br;

	if (f_open(&fil, "0:/ET15C/OS.BIN", FA_READ) != FR_OK)
		return LE_NOFILE;
	if (f_read(&fil, hdr, 512u, &br) != FR_OK || br != 512u) {
		f_close(&fil);
		return LE_HDR;
	}
	if (hdr_check(&load, &entry, &len, &crc)) {
		f_close(&fil);
		return LE_HDR;
	}
	if (f_size(&fil) < 512u + len) {
		f_close(&fil);
		return LE_RANGE;
	}
	if (f_read(&fil, (void *)(uintptr_t)load, len, &br) != FR_OK || br != len) {
		f_close(&fil);
		return LE_READ;
	}
	f_close(&fil);
	if (crc32((const volatile uint8_t *)(uintptr_t)load, len, 0u) != crc)
		return LE_CRC;
	start_os(entry, 1u, crc);
	return 0;
}

static int load_raw(void)
{
	uint32_t load, entry, len, crc, blocks;
	int r;

	if (sd_read(OS_LBA, 1u, hdr) != 0)
		return LE_RAW_HDR;
	r = hdr_check(&load, &entry, &len, &crc);
	if (r == 1)
		return LE_RAW_HDR;
	blocks = (len + 511u) >> 9;
	if (r || blocks > OS_MAX_BLOCKS)
		return LE_RAW_RANGE;
	if (sd_read(OS_LBA + 1u, blocks, (void *)(uintptr_t)load) != 0)
		return LE_RAW_READ;
	if (crc32((const volatile uint8_t *)(uintptr_t)load, len, 0u) != crc)
		return LE_RAW_CRC;
	start_os(entry, 2u, crc);
	return 0;
}

#define UART0 0x01C25000u

static void uart_tx(uint8_t b)
{
	uint32_t n = 200000u;

	while (!(rd(UART0 + 0x7Cu) & 2u) && --n)         /* USR.TFNF, bounded */
		;
	wr(UART0, b);
}

/* nothing can be started: switch the camera off like the OS does (AT32 0x21 00 x3), then wait for the AT32 to cut the power */
static void power_off(void)
{
	static const uint8_t frame[7] = { 0xAA, 0x55, 0x21, 0x01, 0x00, 0x00, 0x22 };
	uint32_t k, i;

	for (k = 0; k < 3u; k++) {
		for (i = 0; i < 7u; i++)
			uart_tx(frame[i]);
		mdelay(20u);
	}
	mdelay(300u);
	for (;;)
		;
}

static void fail(int e1, int e2)
{
	RES[0x124u / 4u] = 0x100u | (uint32_t)e1;          /* stage: loader failed, codes: file / raw */
	RES[0x128u / 4u] = ((uint32_t)e1 << 8) | (uint32_t)e2;
	if (!(RES[0xF0u / 4u] & BK_OK))
		power_off();                                    /* a normal user: the camera switches off */
	wr(TMR2_CTRL, 0u);                                 /* OK held (developer): hand the timer back as found, then into FEL */
	wr(TMR2_INTV, t_intv0);
	wr(TMR2_CTRL, t_ctrl0 & ~1u);
	fel_return(RES[0x64u / 4u]);
}

void loader_main(void)
{
	int e1 = LE_SD, e2 = LE_SD, fok = 0;
	uint32_t fcrc = 0, reason, flags;

	t_ctrl0 = rd(TMR2_CTRL);
	t_intv0 = rd(TMR2_INTV);
	timer_init();
	crash_ev = (*(volatile uint32_t *)CRASH_ADDR == CRASH_MAGIC) || (*(volatile uint32_t *)RUN_ADDR == RUN_MAGIC);
	*(volatile uint32_t *)RUN_ADDR = 0u;                                  /* consumed (the crash block is the OS's to clear: it shows it on the debug screen) */
	flags = RES[0x0Cu / 4u];
	reason = RES[0xB0u / 4u] ? RES[0xB0u / 4u] : RES[0xB4u / 4u];
	counted = (flags & (1u << 19)) || reason == REASON_BUTTON;       /* reason unknown (bit 19) or the button: a normal start */
	if (sd_attach() == 0) {
		int raw_first = (RES[0xF0u / 4u] & BK_SAVE) != 0u;            /* the SPL's last key code: SAVE held at power-on */
		uint32_t thr;

		e1 = LE_NOFILE;
		if (f_mount(&fs, "0:", 1) == FR_OK)
			fok = file_peek(&fcrc) == 0;
		rec_ok = layout_ok();
		bc_load();
		thr = (BC.src & SRC_PROBATION) ? 1u : 2u;                      /* an OS.BIN on probation gets one start only */
		if (crash_ev && rec_ok && ((BC.src >> SRC_CRASH_SHIFT) & 0xFFu) < 0xFFu)
			BC.src += 1u << SRC_CRASH_SHIFT;                           /* R1: the previous session crashed / hung after it was up */
		if ((counted && BC.count >= ((BC.src & 0xFu) == 1u ? thr : 2u)) ||
		    (((BC.src >> SRC_CRASH_SHIFT) & 0xFFu) >= ((BC.src & 0xFu) == 1u ? thr : 2u))) {    /* the previous starts never got healthy / kept crashing */
			if ((BC.src & 0xFu) == 2u) {                                /* the raw copy as well: give up, the camera goes off */
				BC.count = 0u;
				BC.src = 0u;
				bc_store();
				fail(LE_RAW_CRC, LE_RAW_CRC);
			}
			if ((BC.src & 0xFu) == 1u && fok && BC.last_crc == fcrc)
				BC.bad_crc = fcrc;                                     /* this very OS.BIN crashes at start-up: skip it until a raw session ran well */
			BC.count = 0u;
			BC.src &= 0xFu;                                            /* probation and crash evidence start over */
		}
		if (fok && fcrc != BC.bad_crc && !raw_first)
			e1 = load_file();                                          /* only returns when it failed */
		e2 = load_raw();
	}
	fail(e1, e2);
}
