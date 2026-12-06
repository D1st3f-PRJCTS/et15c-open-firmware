#include "fault.h"
#include "soc.h"
#include "mmu.h"

static struct crash last;
static int have_last;

void fault_collect(void)
{
	volatile struct crash *c = (volatile struct crash *)CRASH_ADDR;

	if (c->magic == CRASH_MAGIC) {
		last.magic = c->magic;
		last.type = c->type;
		last.addr = c->addr;
		last.spsr = c->spsr;
		have_last = 1;
	}
	c->magic = 0u;
	dcache_clean_range(CRASH_ADDR, 32u);                     /* the DRAM is mapped write-back: what the loader should see after a reset must be cleaned out of the cache */
}

/* CRASH_ADDR and RUN_ADDR share one 32-byte cache line */
void fault_run_mark(int on)
{
	*(volatile uint32_t *)RUN_ADDR = on ? RUN_MAGIC : 0u;
	dcache_clean_range(RUN_ADDR, 4u);
}

int fault_last(struct crash *out)
{
	if (have_last && out)
		*out = last;
	return have_last;
}

static void bar(uint32_t base, uint32_t code)
{
	volatile uint32_t *p = (volatile uint32_t *)base;
	uint32_t x, y, i;

	for (y = 0; y < 24u; y++)
		for (x = 0; x < 320u; x++)
			p[y * 320u + x] = 0xFFC00000u;                   /* opaque red */
	for (i = 0; i < 20u; i++) {                              /* 20 bits, msb first: 4 bit type + 16 bit address */
		uint32_t col = (code >> (19u - i)) & 1u ? 0xFFFFFFFFu : 0xFF000000u;

		for (y = 6u; y < 18u; y++)
			for (x = 6u + i * 15u; x < 6u + i * 15u + 12u; x++)
				p[y * 320u + x] = col;
	}
	dcache_clean_range(base, 24u * 320u * 4u);
}

void fault_handler(uint32_t type, uint32_t addr)
{
	volatile struct crash *c = (volatile struct crash *)CRASH_ADDR;
	uint32_t spsr;

	__asm__ volatile("mrs %0, spsr" : "=r"(spsr));
	c->type = type;
	c->addr = addr;
	c->spsr = spsr;
	c->magic = CRASH_MAGIC;
	dcache_clean_range(CRASH_ADDR, 32u);                     /* into the DRAM before anything else: the watchdog reset drops the cache */
	bar(FB_UI0_ADDR, (type << 16) | (addr & 0xFFFFu));
	bar(FB_UI1_ADDR, (type << 16) | (addr & 0xFFFFu));
	wr(WDT_CFG, 1u);                                         /* whole-system reset in 3 s */
	wr(WDT_MODE, (3u << 4) | 1u);
	wr(WDT_CTRL, (0xA57u << 1) | 1u);
	for (;;)
		;
}
