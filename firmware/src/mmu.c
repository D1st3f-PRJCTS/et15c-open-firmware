#include "mmu.h"
#include "soc.h"

#define SEC_NCNB 0x00000C12u
#define SEC_WB   0x00000C1Eu

void dcache_clean_all(void)
{
	__asm__ volatile(
		"1: mrc p15, 0, r15, c7, c10, 3\n"
		"   bne 1b\n"
		"   mov r0, #0\n"
		"   mcr p15, 0, r0, c7, c10, 4\n"
		:
		:
		: "r0", "cc", "memory"
	);
}

/* write back every dirty line, then the whole D-cache is invalid (ARM926 "test, clean and invalidate"): cheaper than a range
 * invalidate of a big DMA buffer (512 lines instead of one operation per 32 bytes) */
void dcache_flush_all(void)
{
	__asm__ volatile(
		"1: mrc p15, 0, r15, c7, c14, 3\n"
		"   bne 1b\n"
		"   mov r0, #0\n"
		"   mcr p15, 0, r0, c7, c10, 4\n"
		:
		:
		: "r0", "cc", "memory"
	);
}

void dcache_clean_range(uint32_t addr, uint32_t len)
{
	uint32_t end = addr + len;
	uint32_t line = addr & ~31u;
	while (line < end) {
		__asm__ volatile("mcr p15, 0, %0, c7, c10, 1" : : "r"(line) : "memory");
		line += 32u;
	}
	__asm__ volatile("mcr p15, 0, %0, c7, c10, 4" : : "r"(0) : "memory");
}

void dcache_inv_range(uint32_t addr, uint32_t len)
{
	uint32_t end = addr + len;
	uint32_t line = addr & ~31u;

	/* L7: a partial first / last line may hold dirty data of its neighbours (write-back cache): clean those two lines before they are dropped */
	if (addr & 31u)
		__asm__ volatile("mcr p15, 0, %0, c7, c10, 1" : : "r"(addr & ~31u) : "memory");
	if (end & 31u)
		__asm__ volatile("mcr p15, 0, %0, c7, c10, 1" : : "r"(end & ~31u) : "memory");
	__asm__ volatile("mcr p15, 0, %0, c7, c10, 4" : : "r"(0) : "memory");
	while (line < end) {
		__asm__ volatile("mcr p15, 0, %0, c7, c6, 1" : : "r"(line) : "memory");
		line += 32u;
	}
	__asm__ volatile("mcr p15, 0, %0, c7, c10, 4" : : "r"(0) : "memory");
}

void mmu_init_enable(void)
{
	volatile uint32_t *ttb = (volatile uint32_t *)MMU_TTB_ADDR;
	uint32_t i;

	for (i = 0; i < 4096u; i++) {
		uint32_t base = i << 20;
		if (base >= 0x80000000u && base < 0x82000000u)
			ttb[i] = base | SEC_WB;
		else
			ttb[i] = base | SEC_NCNB;
	}

	__asm__ volatile(
		"mcr p15, 0, %0, c7, c10, 4\n"
		"mcr p15, 0, %1, c2, c0, 0\n"
		"mcr p15, 0, %2, c3, c0, 0\n"
		"mcr p15, 0, %0, c7, c7, 0\n"
		"mcr p15, 0, %0, c8, c7, 0\n"
		"mrc p15, 0, r1, c1, c0, 0\n"
		"orr r1, r1, #0x1000\n"
		"orr r1, r1, #0x0005\n"
		"mcr p15, 0, r1, c1, c0, 0\n"
		:
		: "r"(0), "r"(MMU_TTB_ADDR), "r"(0x55555555u)
		: "r1", "memory"
	);
}
