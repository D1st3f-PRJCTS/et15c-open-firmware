#include "irq.h"
#include "soc.h"

#define NUM_IRQS 64u

static irq_fn_t irq_table[NUM_IRQS];

static void irq_spurious(void)
{
}

void irq_init(void)
{
	uint32_t i;
	for (i = 0; i < NUM_IRQS; i++)
		irq_table[i] = irq_spurious;

	wr(INTC_EN0, 0u);
	wr(INTC_EN1, 0u);
	wr(INTC_MASK0, 0u);
	wr(INTC_MASK1, 0u);
	wr(INTC_PEND0, 0xFFFFFFFFu);
	wr(INTC_PEND1, 0xFFFFFFFFu);
	wr(INTC_VTADDR, (uint32_t)(uintptr_t)irq_table);
}

void irq_register(uint32_t irq, irq_fn_t fn)
{
	if (irq < NUM_IRQS)
		irq_table[irq] = fn ? fn : irq_spurious;
}

void irq_enable(uint32_t irq)
{
	if (irq < 32u)
		wr(INTC_EN0, rd(INTC_EN0) | (1u << irq));
	else if (irq < NUM_IRQS)
		wr(INTC_EN1, rd(INTC_EN1) | (1u << (irq - 32u)));
}

void irq_disable(uint32_t irq)
{
	if (irq < 32u)
		wr(INTC_EN0, rd(INTC_EN0) & ~(1u << irq));
	else if (irq < NUM_IRQS)
		wr(INTC_EN1, rd(INTC_EN1) & ~(1u << (irq - 32u)));
}

void irq_global_enable(void)
{
	__asm__ volatile(
		"mrs r0, cpsr\n"
		"bic r0, r0, #0x80\n"
		"msr cpsr_c, r0\n"
		:
		:
		: "r0", "memory"
	);
}

void irq_global_disable(void)
{
	__asm__ volatile(
		"mrs r0, cpsr\n"
		"orr r0, r0, #0x80\n"
		"msr cpsr_c, r0\n"
		:
		:
		: "r0", "memory"
	);
}

void irq_dispatch(void)
{
	uint32_t vec = rd(INTC_VECTOR);
	uint32_t base = (uint32_t)(uintptr_t)irq_table;
	if (vec >= base && vec < base + sizeof(irq_table) && ((vec & 3u) == 0u)) {
		irq_fn_t fn = *(irq_fn_t *)(uintptr_t)vec;
		if (fn == irq_spurious) {                       /* L9: an enabled source nobody handles would livelock the CPU: switch it off */
			irq_disable((vec - base) / 4u);
			return;
		}
		if (fn)
			fn();
		return;
	}

	/* Fallback: scan pending & enabled bits */
	uint32_t p0 = rd(INTC_PEND0) & rd(INTC_EN0);
	uint32_t i;
	for (i = 0; i < 32u && p0; i++) {
		if (p0 & (1u << i)) {
			irq_table[i]();
			p0 &= ~(1u << i);
		}
	}
	uint32_t p1 = rd(INTC_PEND1) & rd(INTC_EN1);
	for (i = 0; i < 32u && p1; i++) {
		if (p1 & (1u << i)) {
			irq_table[32u + i]();
			p1 &= ~(1u << i);
		}
	}
}
