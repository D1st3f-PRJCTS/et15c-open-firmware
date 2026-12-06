#include "timer.h"
#include "soc.h"

static uint32_t last_cur;
static uint64_t total_ticks;
static uint64_t ms_base_ticks;   /* tick count of the last whole-millisecond checkpoint */
static uint32_t ms_total;        /* milliseconds since timer_init, advanced lazily in timer_ms */

void timer_init(void)
{
	uint32_t i;
	wr(TMR2_CTRL, 0u);
	wr(TMR2_INTV, 0xFFFFFFFFu);
	wr(TMR2_CTRL, (1u << 2) | (1u << 1)); /* OSC24M, reload */
	for (i = 0; i < 100000u && (rd(TMR2_CTRL) & 2u); i++)
		;
	wr(TMR2_CTRL, (1u << 2) | 1u);        /* OSC24M, continuous, enable */
	/* A CUR sample taken before the reload has taken effect is stale (anything): the first delta would then wrap by 2^32
	 * ticks = 178.9 s (device debug screen: every timeline mark ~177 s, see fw/sdw 16ee16b). Accept the base only from two
	 * consecutive, strictly decreasing reads close to the reload value. */
	last_cur = 0xFFFFFFFFu;
	for (i = 0; i < 200000u; i++) {
		uint32_t a = rd(TMR2_CUR), b = rd(TMR2_CUR);

		if (a > 0xF0000000u && b < a && (a - b) < 0x1000u) {
			last_cur = b;
			break;
		}
	}
	total_ticks = 0u;
	ms_base_ticks = 0u;
	ms_total = 0u;
}

/* The tick accumulator is shared between main code and ISRs (frame capture / DEFE run from the PE5
 * and TCON interrupts): an ISR in the middle of the read-modify-write made delta wrap by 2^32 ticks
 * (a 178 s jump). Mask IRQ around it. */
static inline uint32_t irq_save(void)
{
	uint32_t cpsr;
	__asm__ volatile("mrs %0, cpsr\n\torr r1, %0, #0x80\n\tmsr cpsr_c, r1" : "=&r"(cpsr) : : "r1", "memory");
	return cpsr;
}

static inline void irq_restore(uint32_t cpsr)
{
	__asm__ volatile("msr cpsr_c, %0" : : "r"(cpsr) : "memory");
}

static uint64_t ticks_locked(void)
{
	uint32_t cur = rd(TMR2_CUR);
	/* Down-counter: delta = (last_cur - cur) mod 2^32 */
	uint32_t delta = last_cur - cur;
	if (delta >= 0x80000000u)                       /* L9: a stale / bogus CUR sample (the device showed +178 s jumps): ignore it, keep the base */
		return total_ticks;
	last_cur = cur;
	total_ticks += (uint64_t)delta;
	return total_ticks;
}

uint64_t timer_ticks_24m(void)
{
	uint32_t f = irq_save();
	uint64_t t = ticks_locked();
	irq_restore(f);
	return t;
}

uint32_t timer_us(void)
{
	/* Approximate /24 via 64-bit math avoids overflow for ~24k years,
	 * keep 32-bit udiv for hot paths when delta < 178 s. */
	uint64_t t = timer_ticks_24m();
	return (uint32_t)(t / 24u);
}

uint32_t timer_ms(void)
{
	/* incremental: avoids a 64-bit software division on every call of the many wait loops */
	uint32_t f = irq_save();
	uint64_t dt = ticks_locked() - ms_base_ticks;
	if (dt >= 24000u) {
		uint32_t q = ((dt >> 32) == 0u) ? udiv32((uint32_t)dt, 24000u) : (uint32_t)(dt / 24000u);
		ms_base_ticks += (uint64_t)q * 24000u;
		ms_total += q;
	}
	{
		uint32_t r = ms_total;
		irq_restore(f);
		return r;
	}
}

void udelay(uint32_t us)
{
	uint64_t start = timer_ticks_24m();
	uint64_t wait = (uint64_t)us * 24u;
	while ((timer_ticks_24m() - start) < wait)
		;
}

void mdelay(uint32_t ms)
{
	while (ms--)
		udelay(1000u);
}
