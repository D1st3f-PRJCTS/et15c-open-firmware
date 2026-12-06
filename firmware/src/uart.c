#include "uart.h"
#include "soc.h"
#include "clk.h"
#include "gpio.h"
#include "irq.h"
#include "timer.h"

#define UART0_RX_RING_SIZE 2048u /* power of 2 */

static volatile uint8_t rx_ring[UART0_RX_RING_SIZE];
static volatile uint32_t rx_head;
static volatile uint32_t rx_tail;
static volatile uint32_t st_irqs, st_overrun, st_drops, st_errors, st_polled;     /* shown on the debug screen */

static void uart0_isr(void)
{
	uint32_t lsr;

	(void)rd(UART0_BASE + UART_USR);                       /* L9: clears a DesignWare busy-detect interrupt, which would otherwise re-fire forever */
	lsr = rd(UART0_BASE + UART_LSR);
	st_irqs++;
	if (lsr & 2u)
		st_overrun++;                              /* the hardware FIFO overflowed: bytes (frames) were lost */
	if (lsr & 0x1Cu)
		st_errors++;                               /* parity / framing / break */
	while (lsr & 1u) {
		uint8_t b = (uint8_t)rd(UART0_BASE + UART_RBR_THR_DLL);
		uint32_t next = (rx_head + 1u) & (UART0_RX_RING_SIZE - 1u);
		if (next != rx_tail) {
			rx_ring[rx_head] = b;
			rx_head = next;
		} else {
			st_drops++;                            /* the ring (2 KiB) is full: the main loop is not draining */
		}
		lsr = rd(UART0_BASE + UART_LSR);
		if (lsr & 2u)
			st_overrun++;
	}
}

void uart0_stats(uint32_t *irqs, uint32_t *overruns, uint32_t *drops, uint32_t *errors, uint32_t *polled)
{
	*irqs = st_irqs;
	*overruns = st_overrun;
	*drops = st_drops;
	*errors = st_errors;
	*polled = st_polled;
}

void uart0_init(uint32_t baud)
{
	rx_head = 0u;
	rx_tail = 0u;
	st_irqs = st_overrun = st_drops = st_errors = st_polled = 0u;

	/* PE0 = UART0_RX (func5), PE1 = UART0_TX (func5), no pull */
	pio_cfg(PORT_E, 0u, 5u);
	pio_cfg(PORT_E, 1u, 5u);
	pio_pull(PORT_E, 0u, 0u);
	pio_pull(PORT_E, 1u, 0u);

	/* Enable UART0 clock gate and pulse reset (bit 20) */
	wr(CCU_BUS_GATE2, rd(CCU_BUS_GATE2) | (1u << 20));
	wr(CCU_BUS_RST2, rd(CCU_BUS_RST2) & ~(1u << 20));
	mdelay(2u);
	wr(CCU_BUS_RST2, rd(CCU_BUS_RST2) | (1u << 20));

	uint32_t apb = clk_apb_hz();
	uint32_t div = udiv32(apb + (baud * 8u), baud * 16u);
	if (div == 0u)
		div = 1u;

	wr(UART0_BASE + UART_IER_DLH, 0u);
	wr(UART0_BASE + UART_MCR, 0u);
	wr(UART0_BASE + UART_IIR_FCR, 0x37u); /* FIFO enable + reset RX/TX */
	wr(UART0_BASE + UART_LCR, 0x83u);     /* DLAB=1, 8N1 */
	wr(UART0_BASE + UART_RBR_THR_DLL, div & 0xFFu);
	wr(UART0_BASE + UART_IER_DLH, (div >> 8) & 0xFFu);
	wr(UART0_BASE + UART_LCR, 0x03u);     /* DLAB=0, 8N1 */

	/* Drain stale RX bytes */
	while (rd(UART0_BASE + UART_LSR) & 1u)
		(void)rd(UART0_BASE + UART_RBR_THR_DLL);

	irq_register(IRQ_UART0, uart0_isr);
	irq_enable(IRQ_UART0);
	wr(UART0_BASE + UART_IER_DLH, 0x01u); /* ERBFI: RX data available */
}

void uart0_putc(uint8_t c)
{
	uint32_t n = 200000u;               /* bounded: a stuck TX FIFO must not freeze the firmware */
	while (!(rd(UART0_BASE + UART_USR) & 0x02u) && --n)
		;
	wr(UART0_BASE + UART_RBR_THR_DLL, c);
}

void uart0_write(const uint8_t *buf, uint32_t len)
{
	uint32_t i;
	for (i = 0; i < len; i++)
		uart0_putc(buf[i]);
}

int uart0_getc(uint8_t *out)
{
	if (rx_tail != rx_head) {
		*out = rx_ring[rx_tail];
		rx_tail = (rx_tail + 1u) & (UART0_RX_RING_SIZE - 1u);
		return 1;
	}
	/* Polling fallback if IRQ has not yet drained LSR - with IRQs masked, so the ISR cannot drain the FIFO between the LSR test and the read (L10) */
	{
		uint32_t cpsr, got = 0u;

		__asm__ volatile("mrs %0, cpsr\n\torr r1, %0, #0x80\n\tmsr cpsr_c, r1" : "=&r"(cpsr) : : "r1", "memory");
		if (rd(UART0_BASE + UART_LSR) & 1u) {
			*out = (uint8_t)rd(UART0_BASE + UART_RBR_THR_DLL);
			st_polled++;                                  /* picked up before the interrupt ran */
			got = 1u;
		}
		__asm__ volatile("msr cpsr_c, %0" : : "r"(cpsr) : "memory");
		return (int)got;
	}
}

void uart1_init_tx(uint32_t baud)
{
	/* PA3 = UART1_TX (func5). Never touch PA2 (backlight GPIO/PWM0). */
	pio_cfg(PORT_A, 3u, 5u);
	pio_pull(PORT_A, 3u, 0u);

	wr(CCU_BUS_GATE2, rd(CCU_BUS_GATE2) | (1u << 21));
	wr(CCU_BUS_RST2, rd(CCU_BUS_RST2) & ~(1u << 21));
	udelay(100u);
	wr(CCU_BUS_RST2, rd(CCU_BUS_RST2) | (1u << 21));

	uint32_t apb = clk_apb_hz();
	uint32_t div = udiv32(apb + (baud * 8u), baud * 16u);
	if (div == 0u)
		div = 1u;

	wr(UART1_BASE + UART_IER_DLH, 0u);
	wr(UART1_BASE + UART_MCR, 0u);
	wr(UART1_BASE + UART_IIR_FCR, 0x07u);
	wr(UART1_BASE + UART_LCR, 0x83u);
	wr(UART1_BASE + UART_RBR_THR_DLL, div & 0xFFu);
	wr(UART1_BASE + UART_IER_DLH, (div >> 8) & 0xFFu);
	wr(UART1_BASE + UART_LCR, 0x03u);
}

void uart1_putc(char c)
{
	if (c == '\n')
		uart1_putc('\r');
	uint32_t n = 200000u;               /* bounded */

	while (!(rd(UART1_BASE + UART_USR) & 0x02u) && --n)
		;
	wr(UART1_BASE + UART_RBR_THR_DLL, (uint8_t)c);
}

void uart1_puts(const char *s)
{
	while (*s)
		uart1_putc(*s++);
}

void uart1_put_hex32(uint32_t v)
{
	static const char hex[] = "0123456789ABCDEF";
	int i;
	uart1_puts("0x");
	for (i = 28; i >= 0; i -= 4)
		uart1_putc(hex[(v >> i) & 0xFu]);
}
