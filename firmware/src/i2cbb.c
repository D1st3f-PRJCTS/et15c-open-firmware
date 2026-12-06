#include "i2cbb.h"
#include "soc.h"
#include "gpio.h"
#include "timer.h"

#define SCL_PIN 11u
#define SDA_PIN 12u

static uint32_t half_us;
static uint32_t stretch_ticks;
static uint32_t max_stretch;     /* ticks, per transaction */
static uint32_t recov_cnt;
static uint8_t last_phase;       /* 1 start, 2 address, 3 write data, 4 read data */
static uint8_t last_status;
static void (*idle_fn)(void);

void i2cbb_set_stretch_ms(uint32_t ms)
{
	stretch_ticks = ms * 24000u;
}

void i2cbb_set_idle(void (*fn)(void))
{
	idle_fn = fn;
}

static void scl_lo(void)
{
	pio_clr(PORT_E, SCL_PIN);
	pio_cfg(PORT_E, SCL_PIN, 1u);
}

static void sda_lo(void)
{
	pio_clr(PORT_E, SDA_PIN);
	pio_cfg(PORT_E, SDA_PIN, 1u);
}

static void sda_rel(void)
{
	pio_cfg(PORT_E, SDA_PIN, 0u);
}

static uint32_t sda_in(void)
{
	return pio_get(PORT_E, SDA_PIN);
}

static uint32_t scl_in(void)
{
	return pio_get(PORT_E, SCL_PIN);
}

/* release SCL and wait for it to go high (slave clock stretching); -1 = stuck low */
static int scl_rel(void)
{
	uint32_t t0 = (uint32_t)timer_ticks_24m();
	uint32_t dt = 0u;

	pio_cfg(PORT_E, SCL_PIN, 0u);
	while (!scl_in()) {
		if (idle_fn)
			idle_fn();                    /* UI/AT32 stay alive while the slave stretches */
		dt = (uint32_t)timer_ticks_24m() - t0;
		if (dt >= stretch_ticks) {
			if (dt > max_stretch)
				max_stretch = dt;
			return -1;
		}
	}
	if (dt > max_stretch)
		max_stretch = dt;
	return 0;
}

void i2cbb_set_stretch(uint32_t stretch_ms)
{
	stretch_ticks = stretch_ms * 24000u;
}

void i2cbb_init(uint32_t half, uint32_t stretch_ms)
{
	half_us = half ? half : 10u;
	stretch_ticks = stretch_ms * 24000u;
	recov_cnt = 0u;
	last_phase = 0u;
	last_status = I2CBB_OK;
	pio_pull(PORT_E, SCL_PIN, 1u);
	pio_pull(PORT_E, SDA_PIN, 1u);
	pio_cfg(PORT_E, SCL_PIN, 0u);
	pio_cfg(PORT_E, SDA_PIN, 0u);
}

static uint32_t bb_start(void)
{
	sda_rel();
	if (scl_rel() < 0)
		return I2CBB_SCL_STUCK;
	udelay(half_us);
	if (!sda_in())
		return I2CBB_BUS_BUSY;       /* never generate a START on a busy bus */
	sda_lo();
	udelay(half_us);
	scl_lo();
	udelay(half_us);
	return I2CBB_OK;
}

static void bb_stop(void)
{
	sda_lo();
	udelay(half_us);
	(void)scl_rel();
	udelay(half_us);
	sda_rel();
	udelay(half_us);
}

/* 0 = ACK, 1 = NACK, negative = -I2CBB_* error; *mism = bits that read 0 although released */
static int bb_wbyte(uint8_t v, uint8_t *mism)
{
	int i;
	uint32_t ack;

	*mism = 0u;
	for (i = 7; i >= 0; i--) {
		uint32_t bit = (v >> i) & 1u;
		if (bit)
			sda_rel();
		else
			sda_lo();
		udelay(half_us);
		if (scl_rel() < 0)
			return -(int)I2CBB_SCL_STUCK;
		if (bit && !sda_in())
			*mism |= (uint8_t)(1u << i);
		udelay(half_us);
		scl_lo();
	}
	sda_rel();
	udelay(half_us);
	if (scl_rel() < 0)
		return -(int)I2CBB_SCL_STUCK;
	udelay(half_us);
	ack = sda_in();
	scl_lo();
	udelay(half_us);
	return (int)ack;
}

static int bb_rbyte(uint32_t send_ack, uint8_t *out)
{
	int i;
	uint8_t v = 0u;

	sda_rel();
	for (i = 7; i >= 0; i--) {
		udelay(half_us);
		if (scl_rel() < 0)
			return -(int)I2CBB_SCL_STUCK;
		udelay(half_us);
		if (sda_in())
			v |= (uint8_t)(1u << i);
		scl_lo();
	}
	if (send_ack)
		sda_lo();
	else
		sda_rel();
	udelay(half_us);
	if (scl_rel() < 0)
		return -(int)I2CBB_SCL_STUCK;
	udelay(half_us);
	scl_lo();
	sda_rel();
	*out = v;
	return 0;
}

static int bb_xfer(uint8_t addr7, uint32_t rw, uint8_t *buf, uint32_t n)
{
	uint8_t mism;
	int r;
	uint32_t i;
	uint32_t st;

	max_stretch = 0u;
	last_status = I2CBB_OK;
	last_phase = 1u;
	st = bb_start();
	if (st != I2CBB_OK) {
		last_status = (uint8_t)st;
		return -1;
	}
	last_phase = 2u;
	r = bb_wbyte((uint8_t)((addr7 << 1) | rw), &mism);
	if (r < 0) {
		last_status = (uint8_t)(-r);
	} else if (mism) {
		last_status = I2CBB_MISMATCH;
	} else if (r) {
		last_status = I2CBB_ADDR_NACK;
	} else {
		last_phase = rw ? 4u : 3u;
		for (i = 0u; i < n; i++) {
			if (!rw) {
				r = bb_wbyte(buf[i], &mism);
				if (r < 0) {
					last_status = (uint8_t)(-r);
					break;
				}
				if (mism) {
					last_status = I2CBB_MISMATCH;
					break;
				}
				if (r) {
					last_status = I2CBB_DATA_NACK;
					break;
				}
			} else {
				r = bb_rbyte(i + 1u < n, &buf[i]);
				if (r < 0) {
					last_status = (uint8_t)(-r);
					break;
				}
			}
		}
	}
	bb_stop();
	return last_status == I2CBB_OK ? 0 : -1;
}

int i2cbb_write(uint8_t addr7, const uint8_t *buf, uint32_t len)
{
	return bb_xfer(addr7, 0u, (uint8_t *)(uintptr_t)buf, len);
}

int i2cbb_read(uint8_t addr7, uint8_t *buf, uint32_t len)
{
	return bb_xfer(addr7, 1u, buf, len);
}

int i2cbb_bus_idle(void)
{
	uint32_t t0 = (uint32_t)timer_ticks_24m();

	pio_cfg(PORT_E, SCL_PIN, 0u);
	pio_cfg(PORT_E, SDA_PIN, 0u);
	while (!(scl_in() && sda_in())) {
		if (((uint32_t)timer_ticks_24m() - t0) > 20u * 24000u) {
			last_phase = 1u;
			last_status = scl_in() ? I2CBB_BUS_BUSY : I2CBB_SCL_STUCK;
			return 0;
		}
	}
	return 1;
}

void i2cbb_recover(void)
{
	uint32_t i;

	recov_cnt++;
	sda_rel();
	if (scl_rel() < 0)
		return;      /* SCL held low by the slave for the whole stretch timeout: no clocks possible */
	udelay(half_us);
	/* always 9 clocks (the monitor stops early once SDA is high): a slave that is mid-byte with
	 * a 1 on SDA still needs its byte + ACK slot completed before the STOP. Bounded: a clock
	 * that cannot be released (stretch timeout) ends the recovery. */
	for (i = 0u; i < 9u; i++) {
		scl_lo();
		udelay(half_us);
		if (scl_rel() < 0)
			return;
		udelay(half_us);
	}
	bb_stop();
}

uint32_t i2cbb_recover_count(void)
{
	return recov_cnt;
}

void i2cbb_get_diag(uint8_t *phase, uint8_t *status)
{
	if (phase)
		*phase = last_phase;
	if (status)
		*status = last_status;
}

uint32_t i2cbb_max_stretch_us(void)
{
	return max_stretch / 24u;
}

uint8_t i2cbb_lines(void)
{
	return (uint8_t)((scl_in() << 1) | sda_in());
}
