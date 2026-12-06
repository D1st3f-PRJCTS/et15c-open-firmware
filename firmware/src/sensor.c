#include "sensor.h"
#include "soc.h"
#include "gpio.h"
#include "irq.h"
#include "timer.h"
#include "twi.h"
#include "i2cbb.h"
#include "dma.h"
#include "spi1.h"
#include "defe.h"
#include "mmu.h"
#include "at32.h"
#include "lcd.h"
#include "fb.h"

#define SENSOR_I2C_ADDR 0x70u

static struct sensor_state sst;
static volatile uint32_t pe5_frame_ready;
static uint32_t raw_idx;
static uint16_t center_prev_raw;
static uint8_t center_have_prev;

/* ---- I2C transport. m3: GPIO bit-bang engine (i2cbb.c, proven on the device against the
 * module's long SCL stretches). Hardware TWI0 stays available: build with -DM3_HW_TWI. */
#if defined(M3) && !defined(M3_HW_TWI)
#define SENS_BB 1
#else
#define SENS_BB 0
#endif

static int i2c_write(const uint8_t *b, uint32_t n)
{
#if SENS_BB
	int r = i2cbb_write(SENSOR_I2C_ADDR, b, n);
	if (r < 0)
		i2cbb_recover();
	return r;
#else
	return twi0_write(SENSOR_I2C_ADDR, b, n);
#endif
}

static int i2c_read(uint8_t *b, uint32_t n)
{
#if SENS_BB
	int r = i2cbb_read(SENSOR_I2C_ADDR, b, n);
	if (r < 0)
		i2cbb_recover();
	return r;
#else
	return twi0_read(SENSOR_I2C_ADDR, b, n);
#endif
}

static int i2c_idle(void)
{
#if SENS_BB
	if (i2cbb_bus_idle())
		return 1;
	i2cbb_recover();
	return i2cbb_bus_idle();
#else
	return twi0_bus_idle();
#endif
}

/* after a failed transaction: bit-bang clocks only (no TWI soft reset) */
static void i2c_recover(void)
{
#if SENS_BB
	i2cbb_recover();
#else
	twi0_recover();
#endif
}

static void i2c_diag(uint8_t *step, uint8_t *stat)
{
#if SENS_BB
	i2cbb_get_diag(step, stat);
#else
	twi0_get_diag(step, stat);
#endif
}

static void (*idle_hook)(void);

/* delay that keeps the caller's idle work (AT32 polling, HUD) running */
static void sdelay(uint32_t ms)
{
	uint32_t t0 = (uint32_t)timer_ticks_24m();
	while (((uint32_t)timer_ticks_24m() - t0) < ms * 24000u) {
		if (idle_hook)
			idle_hook();
	}
}

static int sensor_cmd(uint8_t cls, uint8_t sub, uint8_t rw, const uint8_t *data, uint8_t len)
{
	uint8_t tx[72];
	uint8_t chk = (uint8_t)(0x36u + cls + sub + rw);
	uint8_t i;

	if (len > 60u)
		return -1;

	tx[0] = 0xAAu;
	tx[1] = 0xF0u;
	tx[2] = (uint8_t)(len + 4u);
	tx[3] = 0x36u;
	tx[4] = cls;
	tx[5] = sub;
	tx[6] = rw;
	for (i = 0u; i < len; i++) {
		tx[7u + i] = data[i];
		chk = (uint8_t)(chk + data[i]);
	}
	tx[7u + len] = chk;
	tx[8u + len] = 0xFFu;

	return i2c_write(tx, (uint32_t)(9u + len));
}

/* expected answer of the command in flight (cls/sub): a late frame of an earlier command that is
 * read instead is discarded and the poll goes on (device: 7D/02 gets no answer, the next command's
 * poll then returns a stale 7D/03 frame). resp_polls: 75 = stock (1.5 s). */
static uint8_t want_cls, want_sub, want_on;
static uint32_t resp_polls = 75u;
static uint8_t resp_quiet;
static uint32_t init_deadline_ms;          /* 0 = none; absolute timer_ms() deadline of the m3 init */

static int init_expired(void)
{
	return init_deadline_ms && (int32_t)(timer_ms() - init_deadline_ms) > 0;
}

/* read one pending frame if the module has one (BB length poll, CC read) and throw it away */
static void sensor_drain(void)
{
	uint8_t cmd_bb = 0xBBu, cmd_cc = 0xCCu, len_buf[2], rx[80];
	uint16_t n;

	if (!i2c_idle())
		return;
	if (i2c_write(&cmd_bb, 1u) < 0 || i2c_read(len_buf, 2u) < 0)
		return;
	n = (uint16_t)(((uint16_t)len_buf[0] << 8) | len_buf[1]);
	if (n >= 4u && n <= sizeof(rx) && i2c_write(&cmd_cc, 1u) >= 0)
		(void)i2c_read(rx, n);
}

static int sensor_resp(uint8_t *out, uint32_t max_out)
{
	uint8_t cmd_bb = 0xBBu;
	uint8_t cmd_cc = 0xCCu;
	uint8_t len_buf[2];
	uint8_t rx[80];
	uint16_t n = 0u;
	uint32_t tries;

	for (tries = 0u; tries < resp_polls; tries++) {
		uint8_t L, sum = 0u;
		uint32_t i;

		if (init_expired())
			return -1;

		sdelay(20u);
		if (!i2c_idle()) {
			sst.resp_diag = 1u;
			continue;
		}
		if (i2c_write(&cmd_bb, 1u) < 0) {
			sst.resp_diag = 2u;
			continue;
		}
		if (i2c_read(len_buf, 2u) < 0) {
			sst.resp_diag = 3u;
			continue;
		}
		n = (uint16_t)(((uint16_t)len_buf[0] << 8) | len_buf[1]);
		sst.resp_last_len = n;
		sst.resp_diag = 4u;
		if (n < 4u || n > sizeof(rx))
			continue;                  /* n == 0 polls are normal while the module works */

		if (i2c_write(&cmd_cc, 1u) < 0)
			return -1;
		if (i2c_read(rx, n) < 0)
			return -1;
		if (rx[0] != 0xF0u)
			return -1;
		L = rx[1];
		if ((uint16_t)(L + 4u) != n)
			return -1;
		for (i = 0u; i < L; i++)
			sum = (uint8_t)(sum + rx[2u + i]);
		if (rx[2u + L] != sum)
			return -1;
		if (want_on && L >= 3u && (rx[3] != want_cls || rx[4] != want_sub))
			continue;                  /* stale frame of an earlier command: discard, keep polling */
		if (L <= 4u)
			return -1;                 /* stock validity check */
		{
			uint32_t copy_n = (L < max_out) ? L : max_out;
			for (i = 0u; i < copy_n; i++)
				out[i] = rx[2u + i];
			return (int)L;
		}
	}
	return -1;
}

static int sensor_xfer(uint8_t cls, uint8_t sub, uint8_t rw,
                       const uint8_t *data, uint8_t len, uint8_t *out, uint32_t max_out)
{
	want_cls = cls;
	want_sub = sub;
	want_on = 1u;
	if (sensor_cmd(cls, sub, rw, data, len) < 0) {
		i2c_diag(&sst.twi_fail_step, &sst.twi_fail_stat);
		if (!resp_quiet)
			sst.init_errs++;
		return -1;
	}
	int r = sensor_resp(out, max_out);
	if (r < 0) {
		i2c_diag(&sst.twi_fail_step, &sst.twi_fail_stat);
		if (sst.twi_fail_step == 0u)
			sst.twi_fail_step = 7u;
		if (!resp_quiet)
			sst.init_errs++;
	}
	sdelay(5u);
	return r;
}

static int sensor_read_u8(uint8_t cls, uint8_t sub, uint8_t *val)
{
	uint8_t zero = 0x00u;
	uint8_t out[64];
	int n = sensor_xfer(cls, sub, 1u, &zero, 1u, out, sizeof(out));
	if (n < 5)
		return -1;
	*val = out[4];
	return 0;
}

static int sensor_write_u8(uint8_t cls, uint8_t sub, uint8_t val)
{
	uint8_t out[64];
	return sensor_xfer(cls, sub, 0u, &val, 1u, out, sizeof(out));
}

/* Decode IEEE-754 single-precision float (raw u32) to tenths of deg C without soft-float */
static int32_t f32_to_tenths(uint32_t bits)
{
	uint32_t sign = (bits >> 31) & 1u;
	uint32_t exp_raw = (bits >> 23) & 0xFFu;
	uint32_t mant = bits & 0x7FFFFFu;
	int32_t exp;
	uint64_t val;

	if (exp_raw == 0u || exp_raw == 0xFFu)
		return 0;

	mant |= (1u << 23);
	exp = (int32_t)exp_raw - 127 - 23;
	/* Compute round(mant * 10 * 2^exp) */
	val = (uint64_t)mant * 10ULL;
	if (exp >= 0) {
		if (exp > 16)
			return sign ? -9999 : 9999;
		val <<= (uint32_t)exp;
	} else {
		uint32_t sh = (uint32_t)(-exp);
		if (sh >= 40u)
			return 0;
		val = (val + (1ULL << (sh - 1u))) >> sh;
	}
	return sign ? -(int32_t)val : (int32_t)val;
}

static void pe5_vsync_isr(void)
{
	uint32_t sta = rd(PIO_PE_EINT_STA);
	wr(PIO_PE_EINT_STA, sta);
	if (sta & (1u << 5)) {
		pe5_frame_ready = 1u;
		sst.vsync_irqs++;
	}
}

void sensor_init(void)
{
	uint32_t i;
	uint8_t out[64];
	uint8_t zero = 0x00u;
	uint8_t z4[4] = { 0u, 0u, 0u, 0u };
	uint8_t val = 0u;
	int changed = 0;

	for (i = 0u; i < sizeof(sst); i++)
		((uint8_t *)&sst)[i] = 0u;
	pe5_frame_ready = 0u;
	raw_idx = 0u;
	center_prev_raw = 0u;
	center_have_prev = 0u;
	sst.palette = 9u;
	sst.range = 0u;
	sst.emissivity = 95u;

	/* Sample physical line levels of PE11 (SCL), PE12 (SDA), PE5 (VSYNC) with pull=0 and pull=1 */
	pio_cfg(PORT_E, 11u, 0u);
	pio_pull(PORT_E, 11u, 0u);
	pio_cfg(PORT_E, 12u, 0u);
	pio_pull(PORT_E, 12u, 0u);
	pio_cfg(PORT_E, 5u, 0u);
	pio_pull(PORT_E, 5u, 0u);
	mdelay(1u);
	sst.scl_nopull = (uint8_t)pio_get(PORT_E, 11u);
	sst.sda_nopull = (uint8_t)pio_get(PORT_E, 12u);
	sst.pe5_in = (uint8_t)pio_get(PORT_E, 5u);
	pio_pull(PORT_E, 11u, 1u);
	pio_pull(PORT_E, 12u, 1u);
	mdelay(1u);
	sst.scl_in = (uint8_t)pio_get(PORT_E, 11u);
	sst.sda_in = (uint8_t)pio_get(PORT_E, 12u);

	/* Match stock Device_Thread: hold PE5 low as output while buses + sensor power up */
	pio_clr(PORT_E, 5u);
	pio_cfg(PORT_E, 5u, 1u);

	twi0_init(400000u);
	sst.twi_lcr = (uint8_t)rd(TWI_LCR);
	dma_init();
	spi1_init();
	defe_init();

	/* Sensor takes ~1-3 s after power-on (bl 2000ms + app 1000ms); retry 74/20 ID probe */
	mdelay(1500u);
	int n = -1;
	uint32_t probe;
	for (probe = 0u; probe < 4u; probe++) {
		n = sensor_xfer(0x74u, 0x20u, 1u, &zero, 1u, out, sizeof(out));
		if (n > 4)
			break;
		mdelay(200u);
	}
	/* If hardware TWI0 failed, switch to open-drain bit-bang I2C on PE11/PE12 */
	if (n <= 4) {
		twi0_use_bitbang(1);
		for (probe = 0u; probe < 4u; probe++) {
			n = sensor_xfer(0x74u, 0x20u, 1u, &zero, 1u, out, sizeof(out));
			if (n > 4)
				break;
			mdelay(200u);
		}
	}
	if (n > 4) {
		/* Discard transient probe failures while sensor was still booting */
		sst.init_errs = 0u;
		uint32_t slen = (uint32_t)(n - 4);
		if (slen > sizeof(sst.id_str) - 1u)
			slen = sizeof(sst.id_str) - 1u;
		for (i = 0u; i < slen; i++) {
			uint8_t c = out[4u + i];
			sst.id_str[i] = (c >= 0x20u && c <= 0x7Eu) ? (char)c : ' ';
		}
		sst.id_str[slen] = '\0';
	} else {
		uint32_t a;
		sst.id_str[0] = 'N'; sst.id_str[1] = '/'; sst.id_str[2] = 'A'; sst.id_str[3] = '\0';
		for (a = 0x08u; a <= 0x77u; a++) {
			if (twi0_probe((uint8_t)a)) {
				if (sst.i2c_found_cnt < 4u)
					sst.i2c_found[sst.i2c_found_cnt++] = (uint8_t)a;
			}
		}
	}

	/* Probe remaining version info only if initial ID succeeded to avoid slow boot when unplugged */
	if (n > 4) {
		(void)sensor_xfer(0x74u, 0x03u, 1u, &zero, 1u, out, sizeof(out));
		(void)sensor_xfer(0x74u, 0x04u, 1u, &zero, 1u, out, sizeof(out));
		(void)sensor_xfer(0x74u, 0x05u, 1u, &zero, 1u, out, sizeof(out));
		(void)sensor_xfer(0x74u, 0x06u, 1u, &zero, 1u, out, sizeof(out));

		(void)sensor_write_u8(0x78u, 0x1Au, 0x00u);
		(void)sensor_xfer(0x7Du, 0x03u, 0u, z4, 4u, out, sizeof(out));

		if (sensor_read_u8(0x7Du, 0x01u, &val) == 0 && val != 1u)
			(void)sensor_write_u8(0x7Du, 0x01u, 0x01u);

		(void)sensor_write_u8(0x7Du, 0x02u, 0x01u);
		(void)sensor_write_u8(0x7Du, 0x0Cu, 0x01u);
		(void)sensor_write_u8(0x7Du, 0x08u, sst.emissivity);
		(void)sensor_write_u8(0x78u, 0x10u, 0x3Cu);
		(void)sensor_write_u8(0x78u, 0x02u, 0x28u);
		(void)sensor_write_u8(0x78u, 0x03u, 0x41u);
		(void)sensor_write_u8(0x7Du, 0x0Eu, 0x55u);

		if (sensor_read_u8(0x7Du, 0x16u, &val) == 0 && val != 8u) {
			(void)sensor_write_u8(0x7Du, 0x16u, 0x08u);
			changed = 1;
		}
		if (sensor_read_u8(0x70u, 0x11u, &val) == 0 && val != 0u) {
			(void)sensor_write_u8(0x70u, 0x11u, 0x00u);
			changed = 1;
		}
		if (sensor_read_u8(0x7Du, 0x18u, &val) == 0 && val != 1u) {
			(void)sensor_write_u8(0x7Du, 0x18u, 0x01u);
			changed = 1;
		}
		mdelay(50u);
		if (changed) {
			(void)sensor_write_u8(0x74u, 0x10u, 0x00u);
			mdelay(50u);
		}

		sensor_set_palette(sst.palette);
		sensor_set_range(sst.range);
		{
			uint8_t dist[3] = { 0x02u, 0x00u, 30u };
			(void)sensor_xfer(0x7Du, 0x09u, 0u, dist, 3u, out, sizeof(out));
		}
	}

	mdelay(500u);

	/* PE5 = PE_EINT5 (func6), rising edge, debounce 24 MHz, IRQ 39 */
	pio_cfg(PORT_E, 5u, 6u);
	pio_pull(PORT_E, 5u, 0u);
	wr(PIO_PE_EINT_CFG0, rd(PIO_PE_EINT_CFG0) & ~(0xFu << 20)); /* mode 0 = positive edge */
	wr(PIO_PE_EINT_DEB, rd(PIO_PE_EINT_DEB) | 1u);
	wr(PIO_PE_EINT_STA, (1u << 5));
	irq_register(IRQ_PIOE, pe5_vsync_isr);
	irq_enable(IRQ_PIOE);
	wr(PIO_PE_EINT_CTL, rd(PIO_PE_EINT_CTL) | (1u << 5));

	sst.init_done = 1u;
}

#ifndef M3_CMD_GAP_MS
#define M3_CMD_GAP_MS 400u
#endif

#ifdef M3
/* ---------------------------------------------------------------------------------------
 * m3 runtime: interrupt-driven frame capture + asynchronous module commands
 * -------------------------------------------------------------------------------------
 * Stock (sec_sensor.md 1.7): the PE5 ISR (0x8008717C) releases a semaphore, the IR thread reads the
 * frame at once, DEFE runs from the TCON VBlank ISR (0x800870DC -> 0x800ADF1C) and the UI is a separate
 * thread. Here:
 *   PE5 ISR      finish the previous capture if it is done, then CS low + 32-byte header (PIO,
 *                ~10 us) + start NDMA/SPI payload and return;
 *   VBlank ISR   finish a capture that completed meanwhile (invalidate cache, snapshot stats), then
 *                run DEFE for the newest frame into the back thermal buffer, point layer 0 at it
 *                (latched at the next VBlank) and swap the buffers;
 *   main loop    only UI and the command queue; it never starts or waits for a frame.
 */
struct frame_snap {
	int32_t center_x10, min_x10, max_x10;
	uint16_t min_x, min_y, max_x, max_y;
	uint8_t probe[6];          /* YUV plane pixel 0 (Y,U) of rows 255, 224, 128 */
};

static volatile uint8_t cap_state;      /* 0 idle, 1 SPI/NDMA payload running */
static volatile uint8_t disp_pending;
static uint8_t cap_idx, disp_idx;
static uint32_t cap_t0_ms;
static struct frame_snap snap;
static uint32_t last_frames_seen;
static uint8_t rt_async;                /* runtime commands are queued instead of run inline */
static void rt_enqueue(uint8_t cls, uint8_t sub, const uint8_t *data, uint8_t len);

static int32_t f32_to_tenths(uint32_t bits);
static uint16_t clamp_u16(int32_t v, int32_t lo, int32_t hi);

static void snap_frame(uint32_t buf_addr, struct frame_snap *o)
{
	const uint8_t *raw = (const uint8_t *)(uintptr_t)buf_addr;
	const uint8_t *tp = raw + 0x1600u;
	uint32_t s = 0u;
	uint16_t avg;

	s += (uint32_t)(tp[0xBF40u] | ((uint16_t)tp[0xBF41u] << 8));
	s += (uint32_t)(tp[0xBF42u] | ((uint16_t)tp[0xBF43u] << 8));
	s += (uint32_t)(tp[0xC0C0u] | ((uint16_t)tp[0xC0C1u] << 8));
	s += (uint32_t)(tp[0xC0C2u] | ((uint16_t)tp[0xC0C3u] << 8));
	avg = (uint16_t)(s >> 2);
	if (center_have_prev)
		avg = (uint16_t)(((uint32_t)center_prev_raw + avg) >> 1);
	center_prev_raw = avg;
	center_have_prev = 1u;
	{
		int32_t d = (int32_t)avg - 3200;
		int32_t num = d * 10 + (d >= 0 ? 32 : -32);
		o->center_x10 = num / 64;
	}
	{
		const volatile uint32_t *hdr32 = (const volatile uint32_t *)(uintptr_t)buf_addr;
		int32_t xb = (int32_t)hdr32[0x047Cu / 4u];
		int32_t yb = (int32_t)hdr32[0x0480u / 4u];
		int32_t xa = (int32_t)hdr32[0x0484u / 4u];
		int32_t ya = (int32_t)hdr32[0x0488u / 4u];
		o->min_x10 = f32_to_tenths(hdr32[0x0470u / 4u]);
		o->max_x10 = f32_to_tenths(hdr32[0x0474u / 4u]);
		o->min_x = clamp_u16((xa * (int32_t)THERM_W) / 1000, 4, (int32_t)THERM_W - 5);
		o->min_y = clamp_u16(1 + (ya * (int32_t)THERM_H) / 1000, 8, 412);
		o->max_x = clamp_u16((xb * (int32_t)THERM_W) / 1000, 4, (int32_t)THERM_W - 5);
		o->max_y = clamp_u16(1 + (yb * (int32_t)THERM_H) / 1000, 8, 412);
	}
	{
		const uint8_t *yuv = raw + 0x19600u;
		o->probe[0] = yuv[255u * 384u];
		o->probe[1] = yuv[255u * 384u + 1u];
		o->probe[2] = yuv[224u * 384u];
		o->probe[3] = yuv[224u * 384u + 1u];
		o->probe[4] = yuv[128u * 384u];
		o->probe[5] = yuv[128u * 384u + 1u];
	}
}

static uint32_t raw_addr(uint32_t idx)
{
	return idx ? RAW_FRAME1_ADDR : RAW_FRAME0_ADDR;
}

/* complete (or abort) the running capture; safe to call from both ISRs */
static void capture_finish(void)
{
	int done;

	if (!cap_state)
		return;
	done = spi1_rx_dma_done();
	if (!done && (timer_ms() - cap_t0_ms) < 100u)
		return;
	spi1_rx_dma_end(done);
	spi1_cs_high();
	cap_state = 0u;
	if (!done) {
		struct spi1_diag d;
		spi1_get_diag(&d);
		sst.dma_errs++;
		sst.frm_stage = (uint8_t)d.stage;
		sst.frm_dma_pend = d.dma_pend;
		sst.frm_cfg = d.ndma_cfg;
		sst.frm_bc = d.ndma_bc;
		sst.frm_fsr = d.fsr;
		sst.frm_isr = d.isr;
		sst.frm_tcr = d.tcr;
		sst.frm_fcr = d.fcr;
		return;
	}
	dcache_inv_range(raw_addr(cap_idx), SENSOR_FRAME_SZ);
	snap_frame(raw_addr(cap_idx), &snap);
	disp_idx = cap_idx;
	disp_pending = 1u;
	sst.captured++;
}

static void pe5_capture_isr(void)
{
	uint32_t sta = rd(PIO_PE_EINT_STA);
	static const uint8_t cmd_e1[32] = { 0xE1u };

	wr(PIO_PE_EINT_STA, sta);
	if (!(sta & (1u << 5)))
		return;
	sst.vsync_irqs++;
	capture_finish();
	if (cap_state) {
		sst.skipped++;
		return;
	}
	cap_idx ^= 1u;
	if (disp_pending && cap_idx == disp_idx)
		cap_idx ^= 1u;                       /* never overwrite the frame DEFE has not taken yet */
	spi1_cs_low();
	if (spi1_tx_pio(cmd_e1, sizeof(cmd_e1)) < 0) {
		struct spi1_diag d;
		spi1_cs_high();
		spi1_get_diag(&d);
		sst.dma_errs++;
		sst.frm_stage = (uint8_t)d.stage;
		sst.frm_fsr = d.fsr;
		sst.frm_tcr = d.tcr;
		return;
	}
	cap_t0_ms = timer_ms();
	cap_state = 1u;
	spi1_rx_dma_begin(raw_addr(cap_idx), SENSOR_FRAME_SZ);
}

/* TCON VBlank ISR hook (lcd_set_vblank_hook) */
static void sensor_vblank_isr(void)
{
	capture_finish();
	if (!disp_pending)
		return;
	disp_pending = 0u;
	{
		uint32_t dst = fb_therm_back_addr();
		struct frame_snap *o = &snap;

		defe_scale_yuv422_to_argb(raw_addr(disp_idx) + 0x19600u, dst, THERM_W, THERM_H);
		lcd_show_therm(dst);
		fb_therm_swap();
		sst.center_x10 = o->center_x10;
		sst.min_x10 = o->min_x10;
		sst.max_x10 = o->max_x10;
		sst.min_x = o->min_x;
		sst.min_y = o->min_y;
		sst.max_x = o->max_x;
		sst.max_y = o->max_y;
		{
			uint32_t i;
			for (i = 0u; i < 6u; i++)
				sst.raw_probe[i] = o->probe[i];
		}
		sst.frames++;
		sst.frame_valid = 1u;
	}
}

int sensor_poll_frame(uint32_t dst_therm_fb)
{
	(void)dst_therm_fb;
	if (sst.frames != last_frames_seen) {
		last_frames_seen = sst.frames;
		return 1;
	}
	return 0;
}

/* ---- asynchronous module commands (stock: send only, 0x8009E8E4 / 0x8009F0A0, no response read) */
#define RT_QN 8u
struct rt_cmd {
	uint8_t cls, sub, len, data[3];
};
static struct rt_cmd rt_q[RT_QN];
static uint8_t rt_qh, rt_qn;
static uint32_t rt_next_ms, rt_drain_due_ms;

static void rt_idle(void)
{
	at32_poll();
}

static void rt_enqueue(uint8_t cls, uint8_t sub, const uint8_t *data, uint8_t len)
{
	uint32_t i, k;

	/* a newer value for the same setting replaces the queued one (key auto-repeat) */
	for (i = 0u; i < rt_qn; i++) {
		struct rt_cmd *c = &rt_q[(rt_qh + i) & (RT_QN - 1u)];
		if (c->cls == cls && c->sub == sub) {
			for (k = 0u; k < len && k < 3u; k++)
				c->data[k] = data[k];
			return;
		}
	}
	if (rt_qn >= RT_QN)
		return;
	{
		struct rt_cmd *c = &rt_q[(rt_qh + rt_qn) & (RT_QN - 1u)];
		c->cls = cls;
		c->sub = sub;
		c->len = len > 3u ? 3u : len;
		for (k = 0u; k < c->len; k++)
			c->data[k] = data[k];
		rt_qn++;
	}
	sst.rt_pending = rt_qn;
}

/* called from the main loop every iteration: at most one command (or one drain) per call, 400 ms apart */
void sensor_m3_service(void)
{
	uint32_t now;

	if (!rt_async || sst.init_state == 1u)
		return;
	now = timer_ms();
	if (rt_qn) {
		const struct rt_cmd *c = &rt_q[rt_qh];
		if ((int32_t)(now - rt_next_ms) < 0)
			return;
		sensor_drain();
		if (sensor_cmd(c->cls, c->sub, 0u, c->data, c->len) < 0)
			sst.rt_fail++;
		else
			sst.rt_sent++;
		rt_qh = (uint8_t)((rt_qh + 1u) & (RT_QN - 1u));
		rt_qn--;
		sst.rt_pending = rt_qn;
		rt_next_ms = timer_ms() + M3_CMD_GAP_MS;
		rt_drain_due_ms = timer_ms() + 300u;
		return;
	}
	if (rt_drain_due_ms && (int32_t)(now - rt_drain_due_ms) >= 0) {
		rt_drain_due_ms = 0u;
		sensor_drain();
	}
}

#endif

/* ---------------------------------------------------------------------------------------
 * m3: staged bring-up. Hardware TWI0 only, PE5 never driven, bus recovery after any failed
 * transaction (done by the driver, twi0_set_autorecover), retries per command.
 * ------------------------------------------------------------------------------------- */

static uint32_t m3_consec_fail;

void sensor_m3_hw_init(void)
{
	uint32_t i;

	for (i = 0u; i < sizeof(sst); i++)
		((uint8_t *)&sst)[i] = 0u;
	pe5_frame_ready = 0u;
	raw_idx = 0u;
	center_prev_raw = 0u;
	center_have_prev = 0u;
	sst.palette = 9u;
	sst.range = 0u;
	sst.emissivity = 95u;

#if SENS_BB
	/* bit-bang master on PE11/PE12: half period 10 us (~50 kHz), SCL stretch timeout 100 ms: exactly
	 * the monitor setup that answered all 19 steps on the device (3 s tolerance froze the UI) */
	i2cbb_init(10u, 1000u);
#else
	twi0_init(100000u);
	twi0_set_autorecover(1);
#endif
	dma_init();
	spi1_init();
	defe_init();
}

static void m3_note_fail(void)
{
	i2c_diag(&sst.init_ftep, &sst.init_stat);
#if SENS_BB
	sst.init_to = (sst.init_stat == I2CBB_SCL_STUCK) ? 1u : 0u;
	sst.twi_lcr = i2cbb_lines();
	sst.init_recov = i2cbb_recover_count();
#else
	sst.init_to = (uint8_t)twi0_last_timeout();
	sst.twi_lcr = (uint8_t)rd(TWI_LCR);
	sst.init_recov = twi0_recover_count();
#endif
	sst.twi_fail_step = sst.init_ftep;
	sst.twi_fail_stat = sst.init_stat;
}

static void m3_mark(uint8_t res)
{
	uint8_t k = sst.init_step;
	if (k < sizeof(sst.step_res) && res > sst.step_res[k])
		sst.step_res[k] = res;
}

/* one command with up to 3 attempts. Every attempt first drains a pending/stale frame, as the
 * monitor flow proven on the device does (each failure already recovered the bus). */
static int m3_xfer(uint8_t cls, uint8_t sub, uint8_t rw, const uint8_t *data, uint8_t len,
                   uint8_t *out, uint32_t max_out)
{
	uint32_t a;
	int r = -1;
	for (a = 1u; a <= 3u && !init_expired(); a++) {
		sst.init_attempt = (uint8_t)a;
		sensor_drain();
		r = sensor_xfer(cls, sub, rw, data, len, out, max_out);
		if (r >= 0) {
			m3_consec_fail = 0u;
			m3_mark(1u);
			return r;
		}
		m3_note_fail();
		sdelay(50u);
	}
	m3_consec_fail++;
	m3_mark(3u);
	return r;
}

/* command that the module may legitimately not answer (device: 7D/02 W 01): one attempt, 12 polls,
 * no error counting; a late answer is drained before the next command */
static int m3_xfer_nr(uint8_t cls, uint8_t sub, uint8_t val)
{
	uint8_t out[64];
	int r;

	sst.init_attempt = 1u;
	sensor_drain();
	resp_polls = 12u;
	resp_quiet = 1u;
	r = sensor_xfer(cls, sub, 0u, &val, 1u, out, sizeof(out));
	resp_polls = 75u;
	resp_quiet = 0u;
	m3_mark(r >= 0 ? 1u : 2u);
	return 0;
}

static int m3_read_u8(uint8_t cls, uint8_t sub, uint8_t *val)
{
	uint8_t zero = 0u, out[64];
	int n = m3_xfer(cls, sub, 1u, &zero, 1u, out, sizeof(out));
	if (n < 5)
		return -1;
	*val = out[4];
	return 0;
}

static int m3_write_u8(uint8_t cls, uint8_t sub, uint8_t val)
{
	uint8_t out[64];
	return m3_xfer(cls, sub, 0u, &val, 1u, out, sizeof(out));
}

/* sec_sensor.md 1.5: returns 0 when the module answered the ID probe and the 19 steps ran */
static int m3_init_body(void)
{
	uint8_t out[64], zero = 0u, z4[4] = { 0u, 0u, 0u, 0u }, val = 0u;
	int changed = 0, n = -1;
	uint32_t i, probe;

	init_deadline_ms = timer_ms() + 45000u;      /* the whole init is bounded: FAIL screen after 45 s */

	m3_consec_fail = 0u;
	sst.init_errs = 0u;
	sst.init_state = 1u;
	sst.init_step = 1u;
	for (i = 0u; i < sizeof(sst.step_res); i++)
		sst.step_res[i] = 0u;
	resp_polls = 75u;
	resp_quiet = 0u;
	sst.init_done = 0u;
	sst.id_str[0] = '\0';

	/* 1: 74/20 R (ID string). The module may still be settling: probe up to 10 times */
	for (probe = 0u; probe < 10u && !init_expired(); probe++) {
		sst.init_attempt = (uint8_t)(probe + 1u);
		sensor_drain();
		n = sensor_xfer(0x74u, 0x20u, 1u, &zero, 1u, out, sizeof(out));
		if (n > 4)
			break;
		m3_note_fail();
		sdelay(300u);
	}
	if (n <= 4) {
		m3_mark(3u);
		sst.init_state = 3u;
		return -1;
	}
	m3_mark(1u);
	sst.init_errs = 0u;
	{
		uint32_t slen = (uint32_t)(n - 4);
		if (slen > sizeof(sst.id_str) - 1u)
			slen = sizeof(sst.id_str) - 1u;
		for (i = 0u; i < slen; i++) {
			uint8_t c = out[4u + i];
			sst.id_str[i] = (c >= 0x20u && c <= 0x7Eu) ? (char)c : ' ';
		}
		sst.id_str[slen] = '\0';
	}

#ifndef M3_CMD_GAP_MS
#define M3_CMD_GAP_MS 400u
#endif
#define M3_STEP(k, expr)                                  \
	do {                                                  \
		sst.init_step = (k);                              \
		sdelay(M3_CMD_GAP_MS); /* device: back-to-back cmds made the module hold SCL; the monitor's ~0.5 s gaps worked */ \
		(void)(expr);                                     \
		if (m3_consec_fail >= 3u || init_expired()) { \
			sst.init_state = 3u;                          \
			return -1;                                    \
		}                                                 \
	} while (0)

	M3_STEP(2, m3_xfer(0x74u, 0x03u, 1u, &zero, 1u, out, sizeof(out)));
	M3_STEP(3, m3_xfer(0x74u, 0x04u, 1u, &zero, 1u, out, sizeof(out)));
	M3_STEP(4, m3_xfer(0x74u, 0x05u, 1u, &zero, 1u, out, sizeof(out)));
	M3_STEP(5, m3_xfer(0x74u, 0x06u, 1u, &zero, 1u, out, sizeof(out)));
	M3_STEP(6, m3_write_u8(0x78u, 0x1Au, 0x00u));
	M3_STEP(7, m3_xfer(0x7Du, 0x03u, 0u, z4, 4u, out, sizeof(out)));
	M3_STEP(8, (m3_read_u8(0x7Du, 0x01u, &val) == 0 && val != 1u) ? m3_write_u8(0x7Du, 0x01u, 0x01u) : 0);
	M3_STEP(9, m3_xfer_nr(0x7Du, 0x02u, 0x01u));
	M3_STEP(10, m3_write_u8(0x7Du, 0x0Cu, 0x01u));
	M3_STEP(11, m3_write_u8(0x7Du, 0x08u, sst.emissivity));
	M3_STEP(12, m3_write_u8(0x78u, 0x10u, 0x3Cu));
	M3_STEP(13, m3_write_u8(0x78u, 0x02u, 0x28u));
	M3_STEP(14, m3_write_u8(0x78u, 0x03u, 0x41u));
	M3_STEP(15, m3_write_u8(0x7Du, 0x0Eu, 0x55u));
	M3_STEP(16, (m3_read_u8(0x7Du, 0x16u, &val) == 0 && val != 8u) ?
	            (changed = 1, m3_write_u8(0x7Du, 0x16u, 0x08u)) : 0);
	M3_STEP(17, (m3_read_u8(0x70u, 0x11u, &val) == 0 && val != 0u) ?
	            (changed = 1, m3_write_u8(0x70u, 0x11u, 0x00u)) : 0);
	M3_STEP(18, (m3_read_u8(0x7Du, 0x18u, &val) == 0 && val != 1u) ?
	            (changed = 1, m3_write_u8(0x7Du, 0x18u, 0x01u)) : 0);
	sst.init_step = 19u;
	m3_mark(1u);
	sdelay(100u);
	if (changed) {
		(void)m3_write_u8(0x74u, 0x10u, 0x00u);
		sdelay(100u);
	}
#undef M3_STEP

	/* 0x80086F80: palette, range, distance (50 ms apart) */
	sst.init_step = 20u;
	sensor_drain();
	sensor_set_palette(sst.palette);
	sdelay(50u);
	sensor_drain();
	sensor_set_range(sst.range);
	sdelay(50u);
	{
		uint8_t dist[3] = { 0x02u, 0x00u, 30u };
		sensor_drain();
		m3_mark(sensor_xfer(0x7Du, 0x09u, 0u, dist, 3u, out, sizeof(out)) >= 0 ? 1u : 2u);
	}
	sdelay(500u);

	sst.init_state = 2u;
	return 0;
}

int sensor_m3_run_init(void (*idle)(void))
{
	int r;
	idle_hook = idle;
#if SENS_BB
	i2cbb_set_idle(idle);
	i2cbb_set_stretch_ms(1000u);
#endif
#ifdef M3
	rt_async = 0u;
#endif
	r = m3_init_body();
	init_deadline_ms = 0u;
	idle_hook = 0;
#if SENS_BB
	i2cbb_set_idle(0);
#endif
	return r;
}

void sensor_m3_recover(void)
{
	i2c_recover();
}

uint32_t sensor_m3_recover_count(void)
{
#if SENS_BB
	return i2cbb_recover_count();
#else
	return twi0_recover_count();
#endif
}

void sensor_m3_arm_frames(void)
{
	/* PE5 = PE_EINT5 (func6), rising edge, debounce 24 MHz, IRQ 39 */
	pio_cfg(PORT_E, 5u, 6u);
	pio_pull(PORT_E, 5u, 0u);
	wr(PIO_PE_EINT_CFG0, rd(PIO_PE_EINT_CFG0) & ~(0xFu << 20));
	wr(PIO_PE_EINT_DEB, rd(PIO_PE_EINT_DEB) | 1u);
	wr(PIO_PE_EINT_STA, (1u << 5));
#ifdef M3
	irq_register(IRQ_PIOE, pe5_capture_isr);
#else
	irq_register(IRQ_PIOE, pe5_vsync_isr);
#endif
	irq_enable(IRQ_PIOE);
	wr(PIO_PE_EINT_CTL, rd(PIO_PE_EINT_CTL) | (1u << 5));
#ifdef M3
	lcd_set_vblank_hook(sensor_vblank_isr);
	rt_qn = 0u;
	rt_qh = 0u;
	rt_next_ms = timer_ms() + M3_CMD_GAP_MS;
#if SENS_BB
	i2cbb_set_idle(rt_idle);
	i2cbb_set_stretch_ms(300u);       /* runtime: bound a stuck transaction to 0.3 s (init uses 1 s) */
#endif
	rt_async = 1u;
#endif
	sst.init_done = 1u;
}

void sensor_set_palette(uint8_t idx)
{
	uint8_t out[64];
	if (idx >= SENSOR_NUM_PALETTES)
		idx = 0u;
	sst.palette = idx;
#ifdef M3
	if (rt_async) {
		rt_enqueue(0x78u, 0x20u, &idx, 1u);
		return;
	}
#endif
	(void)sensor_xfer(0x78u, 0x20u, 0u, &idx, 1u, out, sizeof(out));
}

void sensor_set_range(uint8_t idx)
{
	static const uint8_t code_map[3] = { 4u, 2u, 3u };
	uint8_t out[64];
	if (idx >= SENSOR_NUM_RANGES)
		idx = 0u;
	sst.range = idx;
	uint8_t c = code_map[idx];
#ifdef M3
	if (rt_async) {
		/* stock 0x8009F088..0x8009F0A0: 7D/05 W {4, 2, 3}[idx], sensor_cmd only (send, no response read).
		 * The module may re-calibrate and pause the frame strobe for a while (index 2 = Auto). */
		sst.rt_range_until_ms = timer_ms() + 5000u;
		rt_enqueue(0x7Du, 0x05u, &c, 1u);
		return;
	}
#endif
	(void)sensor_xfer(0x7Du, 0x05u, 0u, &c, 1u, out, sizeof(out));
}

void sensor_set_emissivity(uint8_t pct)
{
	uint8_t out[64];
	if (pct < 1u)
		pct = 1u;
	if (pct > 100u)
		pct = 100u;
	sst.emissivity = pct;
#ifdef M3
	if (rt_async) {
		rt_enqueue(0x7Du, 0x08u, &pct, 1u);
		return;
	}
#endif
	(void)sensor_xfer(0x7Du, 0x08u, 0u, &pct, 1u, out, sizeof(out));
}

static uint16_t clamp_u16(int32_t v, int32_t lo, int32_t hi)
{
	if (v < lo) return (uint16_t)lo;
	if (v > hi) return (uint16_t)hi;
	return (uint16_t)v;
}

#ifndef M3
int sensor_poll_frame(uint32_t dst_therm_fb)
{
	static const uint8_t cmd_e1[32] = { 0xE1u };
	uint32_t buf_addr;
	const uint8_t *raw;
	int rc;

	if (!pe5_frame_ready)
		return 0;
	pe5_frame_ready = 0u;

	buf_addr = (raw_idx & 1u) ? RAW_FRAME1_ADDR : RAW_FRAME0_ADDR;
	raw_idx++;

	spi1_cs_low();
	if (spi1_tx_pio(cmd_e1, sizeof(cmd_e1)) < 0)
		rc = -2;
	else
		rc = spi1_rx_dma(buf_addr, SENSOR_FRAME_SZ, 150u);
	spi1_cs_high();

	if (rc < 0) {
		struct spi1_diag d;
		spi1_get_diag(&d);
		sst.dma_errs++;
		sst.frm_stage = (uint8_t)d.stage;
		sst.frm_dma_pend = d.dma_pend;
		sst.frm_cfg = d.ndma_cfg;
		sst.frm_bc = d.ndma_bc;
		sst.frm_fsr = d.fsr;
		sst.frm_isr = d.isr;
		sst.frm_tcr = d.tcr;
		sst.frm_fcr = d.fcr;
		return 0;
	}

	dcache_inv_range(buf_addr, SENSOR_FRAME_SZ);
	raw = (const uint8_t *)(uintptr_t)buf_addr;

	/* Center 2x2 temperature plane (+0x1600): rows 127/128, cols 96/97 */
	{
		const uint8_t *tp = raw + 0x1600u;
		uint32_t s = 0u;
		uint16_t avg;
		s += (uint32_t)(tp[0xBF40u] | ((uint16_t)tp[0xBF41u] << 8));
		s += (uint32_t)(tp[0xBF42u] | ((uint16_t)tp[0xBF43u] << 8));
		s += (uint32_t)(tp[0xC0C0u] | ((uint16_t)tp[0xC0C1u] << 8));
		s += (uint32_t)(tp[0xC0C2u] | ((uint16_t)tp[0xC0C3u] << 8));
		avg = (uint16_t)(s >> 2);
		if (center_have_prev)
			avg = (uint16_t)(((uint32_t)center_prev_raw + avg) >> 1);
		center_prev_raw = avg;
		center_have_prev = 1u;

		/* T = (raw - 3200) / 64 -> tenths = ((raw - 3200) * 10 + 32) / 64 */
		{
			int32_t d = (int32_t)avg - 3200;
			int32_t num = d * 10 + (d >= 0 ? 32 : -32);
			sst.center_x10 = num / 64;
		}
	}

	/* Header min/max temperatures & normalized 0..1000 coordinates (0x0470..0x048B) */
	{
		const volatile uint32_t *hdr32 = (const volatile uint32_t *)(uintptr_t)buf_addr;
		int32_t ta = f32_to_tenths(hdr32[0x0470u / 4u]);
		int32_t tb = f32_to_tenths(hdr32[0x0474u / 4u]);
		int32_t xb = (int32_t)hdr32[0x047Cu / 4u];
		int32_t yb = (int32_t)hdr32[0x0480u / 4u];
		int32_t xa = (int32_t)hdr32[0x0484u / 4u];
		int32_t ya = (int32_t)hdr32[0x0488u / 4u];

		sst.min_x10 = ta;
		sst.max_x10 = tb;
		sst.min_x = clamp_u16((xa * (int32_t)THERM_W) / 1000, 4, (int32_t)THERM_W - 5);
		sst.min_y = clamp_u16(1 + (ya * (int32_t)THERM_H) / 1000, 8, 412);
		sst.max_x = clamp_u16((xb * (int32_t)THERM_W) / 1000, 4, (int32_t)THERM_W - 5);
		sst.max_y = clamp_u16(1 + (yb * (int32_t)THERM_H) / 1000, 8, 412);
	}

	/* Hardware-scale YUV422 (+0x19600, 192x256) -> ARGB8888 (320x427) via DEFE */
	defe_scale_yuv422_to_argb(buf_addr + 0x19600u, dst_therm_fb, THERM_W, THERM_H);

	sst.frames++;
	sst.frame_valid = 1u;
	return 1;
}

#endif

const struct sensor_state *sensor_get_state(void)
{
	return &sst;
}

const char *sensor_palette_name(uint8_t idx)
{
	static const char *const names[SENSOR_NUM_PALETTES] = {
		"WHITEHOT", "BLACKHOT", "FUSION  ", "RAINBOW ", "GLOBOW  ",
		"IRONBOW1", "IRONBOW2", "SEPIA   ", "COLOR1  ", "COLOR2  ",
		"ICEFIRE ", "RAIN    ", "REDHOT  ", "GREENHOT", "DEEPBLUE",
	};
	return (idx < SENSOR_NUM_PALETTES) ? names[idx] : "PAL?    ";
}

const char *sensor_range_name(uint8_t idx)
{
	static const char *const names[SENSOR_NUM_RANGES] = {
		"-20~150C", "100~550C", "AUTO    ",
	};
	return (idx < SENSOR_NUM_RANGES) ? names[idx] : "?       ";
}
