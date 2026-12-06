#include "twi.h"
#include "soc.h"
#include "clk.h"
#include "gpio.h"
#include "timer.h"

#define TWI_CNTR_ACK  (1u << 2)
#define TWI_CNTR_INT  (1u << 3)
#define TWI_CNTR_STP  (1u << 4)
#define TWI_CNTR_STA  (1u << 5)
#define TWI_CNTR_EN   (1u << 6)

#define TWI_LCR_SCL_STATE (1u << 5)

/* Time-based waits. Stock polls 500 000 CNTR reads per phase (tens of ms) and the sensor
 * module STRETCHES SCL after a read address byte while it prepares the reply (3 ms seen on
 * the BB length read, > 5 ms after "E0 CC" before the 44-byte read; device logs
 * fw/dbg/session/234707_006/_007). A fixed 5 ms wait is what broke the monitor's read. */
#define TWI_INT_WAIT_MS   80u
#define TWI_FLAG_WAIT_MS  50u
#define TWI_SCL_WAIT_MS   20u

static uint8_t last_fail_step;
static uint8_t last_fail_stat;
static uint8_t last_fail_to;
static uint8_t use_bitbang;
static uint8_t auto_recover;
static uint32_t saved_ccr;
static uint32_t recover_cnt;

/* 32-bit tick stamps (wrap every 178 s), compared with wrap-safe subtraction */
static uint32_t wait_start(void)
{
	return (uint32_t)timer_ticks_24m();
}

static int wait_expired(uint32_t t0, uint32_t ms)
{
	return ((uint32_t)timer_ticks_24m() - t0) > ms * 24000u;
}

#define BB_SCL_PIN 11u
#define BB_SDA_PIN 12u

static void bb_scl_lo(void)
{
	pio_clr(PORT_E, BB_SCL_PIN);
	pio_cfg(PORT_E, BB_SCL_PIN, 1u);
}

static void bb_scl_hi(void)
{
	uint32_t n = 200u;
	pio_cfg(PORT_E, BB_SCL_PIN, 0u);
	pio_pull(PORT_E, BB_SCL_PIN, 1u);
	while (!pio_get(PORT_E, BB_SCL_PIN) && --n)
		udelay(2u);
}

static void bb_sda_lo(void)
{
	pio_clr(PORT_E, BB_SDA_PIN);
	pio_cfg(PORT_E, BB_SDA_PIN, 1u);
}

static void bb_sda_hi(void)
{
	pio_cfg(PORT_E, BB_SDA_PIN, 0u);
	pio_pull(PORT_E, BB_SDA_PIN, 1u);
}

static void bb_start(void)
{
	bb_sda_hi();
	bb_scl_hi();
	udelay(20u);
	bb_sda_lo();
	udelay(20u);
	bb_scl_lo();
	udelay(20u);
}

static void bb_stop(void)
{
	bb_sda_lo();
	udelay(20u);
	bb_scl_hi();
	udelay(20u);
	bb_sda_hi();
	udelay(20u);
}

static int bb_write_byte(uint8_t v)
{
	int i;
	uint32_t ack;
	for (i = 7; i >= 0; i--) {
		if ((v >> i) & 1u)
			bb_sda_hi();
		else
			bb_sda_lo();
		udelay(15u);
		bb_scl_hi();
		udelay(25u);
		bb_scl_lo();
		udelay(15u);
	}
	bb_sda_hi();
	udelay(20u);
	bb_scl_hi();
	udelay(25u);
	ack = pio_get(PORT_E, BB_SDA_PIN);
	bb_scl_lo();
	udelay(20u);
	return (ack == 0u) ? 0 : -1;
}

static uint8_t bb_read_byte(int send_ack)
{
	int i;
	uint8_t v = 0u;
	bb_sda_hi();
	for (i = 7; i >= 0; i--) {
		udelay(15u);
		bb_scl_hi();
		udelay(25u);
		if (pio_get(PORT_E, BB_SDA_PIN))
			v |= (uint8_t)(1u << i);
		bb_scl_lo();
		udelay(15u);
	}
	if (send_ack)
		bb_sda_lo();
	else
		bb_sda_hi();
	udelay(15u);
	bb_scl_hi();
	udelay(25u);
	bb_scl_lo();
	bb_sda_hi();
	udelay(20u);
	return v;
}

void twi0_use_bitbang(int en)
{
	uint32_t i;
	use_bitbang = en ? 1u : 0u;
	if (use_bitbang) {
		/* Switch PE11/PE12 to open-drain GPIO + flush up to 9 SCL clocks */
		bb_sda_hi();
		bb_scl_hi();
		udelay(10u);
		for (i = 0u; i < 9u; i++) {
			bb_scl_lo();
			udelay(5u);
			bb_scl_hi();
			udelay(5u);
		}
		bb_stop();
	}
}

static int twi_wait_int(void)
{
	uint32_t t0 = wait_start();
	while (!(rd(TWI_CNTR) & TWI_CNTR_INT)) {
		if (wait_expired(t0, TWI_INT_WAIT_MS)) {
			last_fail_to = 1u;
			return -1;
		}
	}
	return (int)rd(TWI_STAT);
}

/* wait for the slave to release SCL (TWI_LCR bit5 = SCL line state); 1 = released */
static int twi_wait_scl_release(uint32_t ms)
{
	uint32_t t0 = wait_start();
	while (!(rd(TWI_LCR) & TWI_LCR_SCL_STATE)) {
		if (wait_expired(t0, ms))
			return 0;
	}
	return 1;
}

static int twi_start(void)
{
	wr(TWI_CNTR, rd(TWI_CNTR) | TWI_CNTR_STA);
	wr(TWI_CNTR, rd(TWI_CNTR) & ~TWI_CNTR_INT);
	uint32_t t0 = wait_start();
	while (rd(TWI_CNTR) & TWI_CNTR_STA) {
		if (wait_expired(t0, TWI_FLAG_WAIT_MS)) {
			last_fail_step = 20u;
			last_fail_stat = (uint8_t)rd(TWI_STAT);
			last_fail_to = 1u;
			return -1;
		}
	}
	int st = twi_wait_int();
	if (st == 0x08 || st == 0x10)
		return 0;
	last_fail_step = 21u;
	last_fail_stat = (uint8_t)rd(TWI_STAT);
	return -1;
}

/* returns 1 when the STOP condition completed */
static int twi_stop(void)
{
	uint32_t t0;
	/* a slave that is still stretching SCL must be given time to release it first, queuing
	 * the STOP onto a held clock leaves the module mid-transmit */
	if (!(rd(TWI_LCR) & TWI_LCR_SCL_STATE))
		(void)twi_wait_scl_release(TWI_SCL_WAIT_MS);
	wr(TWI_CNTR, rd(TWI_CNTR) | TWI_CNTR_STP);
	wr(TWI_CNTR, rd(TWI_CNTR) & ~TWI_CNTR_INT);
	t0 = wait_start();
	while (rd(TWI_CNTR) & TWI_CNTR_STP) {
		if (wait_expired(t0, TWI_FLAG_WAIT_MS))
			return 0;
	}
	return 1;
}

static void bb_scl_hi_wait(uint32_t ms)
{
	uint32_t t0 = wait_start();
	pio_cfg(PORT_E, BB_SCL_PIN, 0u);
	pio_pull(PORT_E, BB_SCL_PIN, 1u);
	while (!pio_get(PORT_E, BB_SCL_PIN) && !wait_expired(t0, ms))
		;
}

/* Bus recovery: controller soft reset, then SCL/SDA as GPIO: 9 SCL pulses (the slave may
 * stretch each of them) and a STOP, then pins back to TWI0 (func 3) and the controller
 * re-enabled with the same divider. */
void twi0_recover(void)
{
	uint32_t i, t0;

	recover_cnt++;
	wr(TWI_SRST, 1u);
	t0 = wait_start();
	while ((rd(TWI_SRST) & 1u) && !wait_expired(t0, 2u))
		;

	bb_sda_hi();
	bb_scl_hi_wait(TWI_SCL_WAIT_MS);
	udelay(10u);
	for (i = 0u; i < 9u; i++) {
		bb_scl_lo();
		udelay(6u);
		bb_scl_hi_wait(TWI_SCL_WAIT_MS);
		udelay(6u);
	}
	bb_sda_lo();
	udelay(6u);
	bb_scl_hi_wait(TWI_SCL_WAIT_MS);
	udelay(6u);
	bb_sda_hi();
	udelay(10u);

	pio_cfg(PORT_E, 11u, 3u);
	pio_pull(PORT_E, 11u, 1u);
	pio_cfg(PORT_E, 12u, 3u);
	pio_pull(PORT_E, 12u, 1u);

	wr(TWI_CNTR, TWI_CNTR_EN);
	wr(TWI_CCR, saved_ccr);
	wr(TWI_EFR, 0u);
	last_fail_to = 0u;
	t0 = wait_start();
	while (rd(TWI_STAT) != 0xF8u && !wait_expired(t0, 10u))
		;
}

void twi0_set_autorecover(int en)
{
	auto_recover = en ? 1u : 0u;
}

uint32_t twi0_recover_count(void)
{
	return recover_cnt;
}

int twi0_last_timeout(void)
{
	return last_fail_to;
}

/* common failure exit of a transaction: finish/abort the bus cycle, recover the bus */
static int twi_abort(void)
{
	int stopped = twi_stop();
	if (auto_recover || !stopped || last_fail_to)
		twi0_recover();
	return -1;
}

void twi0_init(uint32_t target_hz)
{
	last_fail_step = 0u;
	last_fail_stat = 0xF8u;
	last_fail_to = 0u;
	use_bitbang = 0u;

	/* PE11 = TWI0_SCK (func3), PE12 = TWI0_SDA (func3), pull-up */
	pio_cfg(PORT_E, 11u, 3u);
	pio_pull(PORT_E, 11u, 1u);
	pio_cfg(PORT_E, 12u, 3u);
	pio_pull(PORT_E, 12u, 1u);

	/* Enable TWI0 clock gate and reset (bit 16) */
	wr(CCU_BUS_GATE2, rd(CCU_BUS_GATE2) | (1u << 16));
	wr(CCU_BUS_RST2, rd(CCU_BUS_RST2) & ~(1u << 16));
	mdelay(1u);
	wr(CCU_BUS_RST2, rd(CCU_BUS_RST2) | (1u << 16));

	/* Soft reset + bus enable */
	wr(TWI_CNTR, TWI_CNTR_EN);
	wr(TWI_SRST, 1u);
	{
		uint32_t n = 100000u;
		while ((rd(TWI_SRST) & 1u) && --n)
			;
	}
	wr(TWI_CNTR, TWI_CNTR_EN);

	/* Set clock divider matching app 0x80086864:
	 *   f = apb / (10 * (CLK_M + 1) * 2^CLK_N) <= target_hz
	 *   TWI_CCR[6:3] = CLK_M (0..15), TWI_CCR[2:0] = CLK_N (0..7) */
	uint32_t apb = clk_apb_hz();
	uint32_t best_f = 0u, best_n = 2u, best_m = 15u;
	uint32_t n, m;
	for (n = 0u; n <= 7u; n++) {
		for (m = 0u; m <= 15u; m++) {
			uint32_t div = 10u * (m + 1u) * (1u << n);
			uint32_t f = udiv32(apb, div);
			if (f <= target_hz && f > best_f) {
				best_f = f;
				best_n = n;
				best_m = m;
			}
		}
	}
	saved_ccr = (best_m << 3) | best_n;
	wr(TWI_CCR, saved_ccr);
	wr(TWI_EFR, 0u);
}

int twi0_bus_idle(void)
{
	if (use_bitbang)
		return (pio_get(PORT_E, BB_SCL_PIN) && pio_get(PORT_E, BB_SDA_PIN)) ? 1 : 0;
	uint32_t t0 = wait_start();
	while (rd(TWI_STAT) != 0xF8u) {
		if (wait_expired(t0, TWI_FLAG_WAIT_MS)) {
			last_fail_step = 1u;
			last_fail_stat = (uint8_t)rd(TWI_STAT);
			if (auto_recover) {
				twi0_recover();
				if (rd(TWI_STAT) == 0xF8u)
					return 1;
			}
			return 0;
		}
	}
	return 1;
}

int twi0_write(uint8_t addr7, const uint8_t *buf, uint32_t len)
{
	uint32_t i;
	if (use_bitbang) {
		bb_start();
		if (bb_write_byte((uint8_t)(addr7 << 1)) < 0) {
			last_fail_step = 33u;
			last_fail_stat = 0x20u;
			bb_stop();
			return -1;
		}
		for (i = 0u; i < len; i++) {
			if (bb_write_byte(buf[i]) < 0) {
				last_fail_step = 34u;
				last_fail_stat = 0x30u;
				bb_stop();
				return -1;
			}
		}
		bb_stop();
		return 0;
	}
	last_fail_to = 0u;
	if (!twi0_bus_idle())
		return -1;
	if (twi_start() < 0) {
		return twi_abort();
	}
	wr(TWI_DATA, (uint32_t)(addr7 << 1));
	wr(TWI_CNTR, rd(TWI_CNTR) & ~TWI_CNTR_INT);
	{
		int st = twi_wait_int();
		if (st != 0x18) {
			last_fail_step = 3u;
			last_fail_stat = (uint8_t)rd(TWI_STAT);
			return twi_abort();
		}
	}
	for (i = 0; i < len; i++) {
		wr(TWI_DATA, buf[i]);
		wr(TWI_CNTR, rd(TWI_CNTR) & ~TWI_CNTR_INT);
		int st = twi_wait_int();
		if (st != 0x28) {
			last_fail_step = 4u;
			last_fail_stat = (uint8_t)rd(TWI_STAT);
			return twi_abort();
		}
	}
	if (!twi_stop() && auto_recover)
		twi0_recover();
	return 0;
}

int twi0_read(uint8_t addr7, uint8_t *buf, uint32_t len)
{
	uint32_t i;
	if (use_bitbang) {
		bb_start();
		if (bb_write_byte((uint8_t)((addr7 << 1) | 1u)) < 0) {
			last_fail_step = 35u;
			last_fail_stat = 0x48u;
			bb_stop();
			return -1;
		}
		for (i = 0u; i < len; i++)
			buf[i] = bb_read_byte(i + 1u < len);
		bb_stop();
		return 0;
	}
	last_fail_to = 0u;
	if (!twi0_bus_idle())
		return -1;
	if (twi_start() < 0) {
		return twi_abort();
	}
	wr(TWI_DATA, (uint32_t)((addr7 << 1) | 1u));
	wr(TWI_CNTR, rd(TWI_CNTR) & ~TWI_CNTR_INT);
	{
		int st = twi_wait_int();
		if (st != 0x40) {
			last_fail_step = 5u;
			last_fail_stat = (uint8_t)rd(TWI_STAT);
			return twi_abort();
		}
	}
	if (len > 0u) {
		wr(TWI_CNTR, rd(TWI_CNTR) | TWI_CNTR_ACK);
		for (i = 0; i < len; i++) {
			int expect = (i + 1u == len) ? 0x58 : 0x50;
			int st;
			if (i + 1u == len)
				wr(TWI_CNTR, rd(TWI_CNTR) & ~TWI_CNTR_ACK);
			wr(TWI_CNTR, rd(TWI_CNTR) & ~TWI_CNTR_INT);
			st = twi_wait_int();
			if (st != expect) {
				last_fail_step = 6u;
				last_fail_stat = (uint8_t)rd(TWI_STAT);
				return twi_abort();
			}
			buf[i] = (uint8_t)rd(TWI_DATA);
		}
	}
	if (!twi_stop() && auto_recover)
		twi0_recover();
	return 0;
}

int twi0_probe(uint8_t addr7)
{
	if (use_bitbang) {
		int ok;
		bb_start();
		ok = (bb_write_byte((uint8_t)(addr7 << 1)) == 0) ? 1 : 0;
		bb_stop();
		return ok;
	}
	if (!twi0_bus_idle())
		return 0;
	if (twi_start() < 0) {
		twi_stop();
		return 0;
	}
	wr(TWI_DATA, (uint32_t)(addr7 << 1));
	wr(TWI_CNTR, rd(TWI_CNTR) & ~TWI_CNTR_INT);
	int st = twi_wait_int();
	twi_stop();
	return (st == 0x18) ? 1 : 0;
}

void twi0_get_diag(uint8_t *step_out, uint8_t *stat_out)
{
	if (step_out)
		*step_out = last_fail_step;
	if (stat_out)
		*stat_out = last_fail_stat;
}
