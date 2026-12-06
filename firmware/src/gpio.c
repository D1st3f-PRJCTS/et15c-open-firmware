#include "gpio.h"
#include "soc.h"

#define PORT_BASE(p) (PIO_BASE + (p) * 0x24u)

void pio_cfg(uint32_t port, uint32_t pin, uint32_t func)
{
	uint32_t a = PORT_BASE(port) + (pin >> 3) * 4u;
	uint32_t sh = (pin & 7u) * 4u;
	wr(a, (rd(a) & ~(0xFu << sh)) | ((func & 0xFu) << sh));
}

void pio_pull(uint32_t port, uint32_t pin, uint32_t pull)
{
	uint32_t a = PORT_BASE(port) + 0x1Cu + (pin >> 4) * 4u;
	uint32_t sh = (pin & 15u) * 2u;
	wr(a, (rd(a) & ~(3u << sh)) | ((pull & 3u) << sh));
}

void pio_drv(uint32_t port, uint32_t pin, uint32_t drv)
{
	uint32_t a = PORT_BASE(port) + 0x14u + (pin >> 4) * 4u;
	uint32_t sh = (pin & 15u) * 2u;
	wr(a, (rd(a) & ~(3u << sh)) | ((drv & 3u) << sh));
}

void pio_set(uint32_t port, uint32_t pin)
{
	uint32_t a = PORT_BASE(port) + 0x10u;
	wr(a, rd(a) | (1u << pin));
}

void pio_clr(uint32_t port, uint32_t pin)
{
	uint32_t a = PORT_BASE(port) + 0x10u;
	wr(a, rd(a) & ~(1u << pin));
}

void pio_write(uint32_t port, uint32_t pin, uint32_t val)
{
	if (val)
		pio_set(port, pin);
	else
		pio_clr(port, pin);
}

uint32_t pio_get(uint32_t port, uint32_t pin)
{
	return (rd(PORT_BASE(port) + 0x10u) >> pin) & 1u;
}
