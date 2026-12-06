#include "at32.h"
#include "soc.h"
#include "uart.h"
#include "gpio.h"
#include "timer.h"
#include "lcd.h"
#include "wdt.h"
#include "irq.h"

#define RX_MAX_DATA 64u
#define KEY_Q_SIZE  64u                  /* power of 2; a long SD write must not lose a short press */

enum parse_step {
	ST_H0 = 0,
	ST_H1,
	ST_CMD,
	ST_LEN,
	ST_DATA,
	ST_SUMH,
	ST_SUML,
};

static struct at32_state st;
static enum parse_step p_step;
static uint8_t p_cmd;
static uint8_t p_len;
static uint8_t p_idx;
static uint8_t p_data[RX_MAX_DATA];
static uint16_t p_sum;
static uint8_t p_sum_hi;

static uint16_t key_q[KEY_Q_SIZE];
static uint8_t key_q_head;
static uint8_t key_q_tail;

void at32_send_frame(uint8_t cmd, const uint8_t *data, uint8_t len)
{
	uint8_t buf[4u + RX_MAX_DATA + 2u];
	uint16_t sum = (uint16_t)cmd + (uint16_t)len;
	uint8_t i;

	if (len > RX_MAX_DATA)
		len = RX_MAX_DATA;

	buf[0] = 0xAAu;
	buf[1] = 0x55u;
	buf[2] = cmd;
	buf[3] = len;
	for (i = 0; i < len; i++) {
		buf[4u + i] = data[i];
		sum = (uint16_t)(sum + data[i]);
	}
	buf[4u + len] = (uint8_t)(sum >> 8);
	buf[5u + len] = (uint8_t)(sum & 0xFFu);

	uart0_write(buf, (uint32_t)(6u + len));
}

static void handle_frame(uint8_t cmd, const uint8_t *data, uint8_t len)
{
	st.rx_frames++;
	if (cmd != AT32_CMD_KEY && cmd != AT32_CMD_BOOT_REASON)
		st.reply_cnt++;

	switch (cmd) {
	case AT32_CMD_KEY:
		if (len >= 2u) {
			uint16_t code = (uint16_t)(((uint16_t)data[0] << 8) | data[1]);
			uint8_t ev = (uint8_t)(code >> 8);
			uint8_t btn = (uint8_t)(code & 0xFFu);
			uint32_t now = timer_ms();
			uint8_t next = (uint8_t)((key_q_head + 1u) & (KEY_Q_SIZE - 1u));

			st.last_key_code = code;
			st.last_key_ms = now;
			if (btn != 0x40u)
				st.key_events++;                             /* Power frames (short, hold, release) are handled by the Power logic, not as "any key wakes" */

			/* Power frames are consumed right here (hold/power-off logic below) */
			if (btn != 0x40u && next != key_q_tail &&
			    !(ev == 0x06u && ((uint8_t)(key_q_head - key_q_tail) & (KEY_Q_SIZE - 1u)) >= 16u)) {      /* hold repeats never crowd out taps */
				key_q[key_q_head] = code;
				key_q_head = next;
			}

			if (btn == 0x40u) {
				/* Power: held while 0x04 / 0x06 frames keep arriving with gaps < 300 ms; 2.0 s of continuous hold = switch off.
				 * Time based on purpose: counting 151 frames (stock) breaks as soon as a few frames are lost. */
				st.pwr_event = code;
				st.pwr_event_ms = now;
				{                                               /* the raw sequence, runs of the same code collapsed */
					uint32_t k = (st.pwr_log_n + 7u) & 7u;

					if (st.pwr_log_n && st.pwr_log_code[k] == code) {
						st.pwr_log_cnt[k]++;
					} else {
						k = st.pwr_log_n & 7u;
						st.pwr_log_code[k] = code;
						st.pwr_log_cnt[k] = 1u;
						st.pwr_log_ms[k] = now;
						st.pwr_log_n++;
					}
				}
				if (ev == 0x04u || ev == 0x06u) {
					if (st.pwr_last_ms == 0u || (now - st.pwr_last_ms) >= 300u)
						st.pwr_since_ms = now;                  /* a new hold run */
					st.pwr_last_ms = now ? now : 1u;
					if (!st.pwr_exempt) {
						st.power_hold_active = 1u;
						if ((now - st.pwr_since_ms) >= 2000u)
							st.power_off_requested = 1u;
					}
				} else if (ev == 0x10u) {
					st.pwr_released = 1u;
					st.pwr_lock |= 2u;                          /* released: the lock opens once 400 ms have passed since the press */
					st.pwr_exempt = 0u;                         /* the boot hold ends at its first release */
					st.power_hold_active = 0u;
					st.pwr_last_ms = 0u;
					st.pwr_since_ms = 0u;
				} else if (ev == 0x01u && !st.pwr_exempt && !(st.pwr_lock & 1u)) {
					st.pwr_short = 1u;                          /* short press: screen off / on, once per physical press */
					st.pwr_lock = 1u;
					st.pwr_lock_ms = now ? now : 1u;
				}
			}
		}
		break;

	case AT32_CMD_BATTERY:
		if (len >= 1u) {
			st.batt_raw = data[0];
			st.batt_level = (uint8_t)(data[0] & 0x0Fu);
			st.batt_charging = (uint8_t)((data[0] & 0x20u) ? 1u : 0u);
			st.batt_valid = 1u;
		}
		break;

	case AT32_CMD_TIME_RX:
		if (len >= 6u) {
			uint32_t i;

			for (i = 0u; i < 6u; i++)
				st.time[i] = data[i];
			st.time_ms = timer_ms();
			st.time_valid = 1u;
			st.time_seq++;
		}
		break;

	case AT32_CMD_VER_RX:
		if (len >= 2u) {
			st.fw_version = (uint16_t)(((uint16_t)data[0] << 8) | data[1]);
			st.ver_valid = 1u;
		}
		break;

	case AT32_CMD_BOOT_REASON:
		st.n23++;
		if (len >= 2u) {
			st.boot_reason = (uint16_t)(((uint16_t)data[0] << 8) | data[1]);
			st.boot_reason_valid = 1u;
		}
		break;

	case AT32_CMD_LED_CTL:
		st.at32_shutdown_seen = 1u;
		break;

	default:
		break;
	}
}

void at32_poll(void)
{
	uint8_t b;
	while (uart0_getc(&b)) {
		switch (p_step) {
		case ST_H0:
			if (b == 0xAAu || b == 0x5Au)
				p_step = ST_H1;
			break;
		case ST_H1:
			if (b == 0x55u || b == 0xA5u)
				p_step = ST_CMD;
			else if (b == 0xAAu || b == 0x5Au)
				p_step = ST_H1;
			else
				p_step = ST_H0;
			break;
		case ST_CMD:
			p_cmd = b;
			p_sum = b;
			p_step = ST_LEN;
			break;
		case ST_LEN:
			p_len = b;
			p_sum = (uint16_t)(p_sum + b);
			p_idx = 0u;
			if (p_len > RX_MAX_DATA)
				p_step = ST_H0;
			else if (p_len == 0u)
				p_step = ST_SUMH;
			else
				p_step = ST_DATA;
			break;
		case ST_DATA:
			p_data[p_idx++] = b;
			p_sum = (uint16_t)(p_sum + b);
			if (p_idx >= p_len)
				p_step = ST_SUMH;
			break;
		case ST_SUMH:
			p_sum_hi = b;
			p_step = ST_SUML;
			break;
		case ST_SUML: {
			uint16_t got = (uint16_t)(((uint16_t)p_sum_hi << 8) | b);
			if (got == p_sum)
				handle_frame(p_cmd, p_data, p_len);
			else
				st.bad_checksums++;
			p_step = ST_H0;
			break;
		}
		}
	}
	if (st.pwr_exempt) {
		uint32_t ref = st.pwr_last_ms ? st.pwr_last_ms : st.pwr_boot_ms;

		if ((timer_ms() - ref) > 400u)
			st.pwr_exempt = 0u;
	}
	if ((st.pwr_lock & 3u) == 3u && (timer_ms() - st.pwr_lock_ms) >= 400u)
		st.pwr_lock = 0u;                                       /* released and 400 ms passed: the next short press counts */
	if (st.power_hold_active && st.pwr_last_ms && (timer_ms() - st.pwr_last_ms) >= 300u) {
		st.power_hold_active = 0u;                              /* hold frames stopped (button released, frames lost) */
		st.pwr_since_ms = 0u;
		st.pwr_last_ms = 0u;
	}
}

int at32_pop_key(uint16_t *code)
{
	if (key_q_tail == key_q_head)
		return 0;
	*code = key_q[key_q_tail];
	key_q_tail = (uint8_t)((key_q_tail + 1u) & (KEY_Q_SIZE - 1u));
	return 1;
}

void at32_poll_battery(void)
{
	uint8_t zero = 0x00u;
	at32_send_frame(AT32_CMD_POLL_BATT, &zero, 1u);
}

void at32_request_time(void)
{
	uint8_t zero = 0x00u;

	at32_send_frame(0x13u, &zero, 1u);
}

void at32_set_time(const uint8_t t[6])
{
	at32_send_frame(0x24u, t, 6u);
}

void at32_set_led(uint8_t on)
{
	uint8_t val = on ? 100u : 0u;
	st.led_on = on ? 1u : 0u;
	at32_send_frame(AT32_CMD_LED_CTL, &val, 1u);
}

void at32_init(void)
{
	uint32_t i;
	uint8_t one = 0x01u;
	uint8_t zero = 0x00u;

	for (i = 0; i < sizeof(st); i++)
		((uint8_t *)&st)[i] = 0u;
	p_step = ST_H0;
	key_q_head = 0u;
	key_q_tail = 0u;

	uart0_init(115200u);

	/* Match Device_Thread (0x800859E4): flush AT32 UART parser with 64x 0x00 */
	{
		static const uint8_t z64[64] = { 0 };
		uart0_write(z64, sizeof(z64));
	}
	mdelay(10u);

	pio_cfg(PORT_E, 4u, 1u);
	pio_pull(PORT_E, 4u, 1u);
	pio_set(PORT_E, 4u);

	/* Match bootloader sequence before 0x25(01)/0x21(01) */
	at32_send_frame(AT32_CMD_POLL_VER, &zero, 1u);
	mdelay(20u);
	at32_poll_battery();
	mdelay(20u);
	at32_send_frame(0x14u, &zero, 1u);
	mdelay(20u);
	{
		static const uint8_t z16[16] = { 0 };
		at32_send_frame(0x26u, z16, sizeof(z16));
		mdelay(20u);
	}

	at32_send_frame(AT32_CMD_BOOT_ACK, &one, 1u);
	mdelay(30u);
	at32_send_frame(AT32_CMD_POWER_CTL, &one, 1u);
	pio_clr(PORT_E, 4u);
	mdelay(5u);
	pio_set(PORT_E, 4u);

	mdelay(100u);
	at32_send_frame(AT32_CMD_POWER_CTL, &one, 1u);
	at32_poll();
}

/* ---- m3: stock handshake, polled with reply waits (sequence/payloads of dbg/dbg_at32.c,
 * which was proven on the device; deliberately NOT at32_init() above) ---- */

static void m3_wait(uint32_t ms, void (*idle)(void))
{
	uint32_t t0 = timer_ms();
	while ((timer_ms() - t0) < ms) {
		at32_poll();
		if (idle)
			idle();
	}
}

void at32_m3_begin(void)
{
	uint32_t i;

	for (i = 0; i < sizeof(st); i++)
		((uint8_t *)&st)[i] = 0u;
	p_step = ST_H0;
	key_q_head = 0u;
	key_q_tail = 0u;

	uart0_init(115200u);
	/* the hold that powers the unit up must never count as the power-off gesture: exempt until its first release or until
	 * 400 ms pass without hold frames (see at32_poll) */
	st.pwr_exempt = 1u;
	st.pwr_boot_ms = timer_ms() ? timer_ms() : 1u;
}

/* bl:0x80000CC0: PE4 = output, pull-up, 1 (no 64 x 0x00 flush); after a short listen */
void at32_m3_pe4_init(void)
{
	pio_set(PORT_E, 4u);
	pio_pull(PORT_E, 4u, 1u);
	pio_cfg(PORT_E, 4u, 1u);
}

void at32_m3_import(uint32_t stat, int stat_valid, uint32_t reason, int reason_valid, uint32_t ver)
{
	if (stat_valid) {
		st.batt_raw = (uint8_t)stat;
		st.batt_level = (uint8_t)(stat & 0x0Fu);
		st.batt_charging = (uint8_t)((stat & 0x20u) ? 1u : 0u);
		st.batt_valid = 1u;
		st.reply_cnt++;
	}
	if (reason_valid) {
		st.boot_reason = (uint16_t)reason;
		st.boot_reason_valid = 1u;
		st.n23 = 1u;
	}
	if (ver) {
		st.fw_version = (uint16_t)ver;
		st.ver_valid = 1u;
	}
}

/* send a query, wait for any valid reply frame other than 0x01/0x23; 1 = got one */
int at32_m3_query(uint8_t cmd, const uint8_t *data, uint8_t len, uint32_t timeout_ms, uint32_t tries,
                  void (*idle)(void))
{
	uint32_t k;
	for (k = 0u; k < tries; k++) {
		uint32_t r0 = st.reply_cnt;
		uint32_t t0;
		at32_send_frame(cmd, data, len);
		t0 = timer_ms();
		while ((timer_ms() - t0) < timeout_ms) {
			at32_poll();
			if (st.reply_cnt != r0)
				return 1;
			if (idle)
				idle();
		}
	}
	return 0;
}

/* unsolicited 0x23 boot reason (never sent while USB/charging); 1 = received */
int at32_m3_wait_boot_reason(uint32_t ms, void (*idle)(void))
{
	uint32_t t0 = timer_ms();
	while (!st.n23 && (timer_ms() - t0) < ms) {
		at32_poll();
		if (idle)
			idle();
	}
	return st.n23 ? 1 : 0;
}

/* bl:0x80000A00: 0x25(01), PE4 out no pull =1, 30 ms, 0x21(01), PE4=0 5 ms, PE4=1;
 * then Audio_Thread: PD0 = output 1, PE3 = input (no pull) */
void at32_m3_launch(void (*idle)(void))
{
	static const uint8_t one = 1u;

	at32_send_frame(AT32_CMD_BOOT_ACK, &one, 1u);
	pio_set(PORT_E, 4u);
	pio_pull(PORT_E, 4u, 0u);
	pio_cfg(PORT_E, 4u, 1u);
	m3_wait(30u, idle);
	at32_send_frame(AT32_CMD_POWER_CTL, &one, 1u);
	pio_clr(PORT_E, 4u);
	pio_pull(PORT_E, 4u, 0u);
	pio_cfg(PORT_E, 4u, 1u);
	m3_wait(5u, idle);
	pio_set(PORT_E, 4u);
	pio_pull(PORT_E, 4u, 0u);
	pio_cfg(PORT_E, 4u, 1u);

	pio_set(PORT_D, 0u);
	pio_pull(PORT_D, 0u, 0u);
	pio_cfg(PORT_D, 0u, 1u);
	pio_pull(PORT_E, 3u, 0u);
	pio_cfg(PORT_E, 3u, 0u);
}

int at32_power_held_ms(uint32_t ms)
{
	uint32_t now = timer_ms();
	return st.pwr_last_ms != 0u && (now - st.pwr_last_ms) <= 150u && (now - st.pwr_since_ms) >= ms;
}

int at32_take_power_short(void)
{
	int r = st.pwr_short;

	st.pwr_short = 0u;
	return r;
}

void at32_power_ignore(int active, int noexpire)
{
	(void)noexpire;
	st.pwr_exempt = active ? 1u : 0u;
	st.pwr_boot_ms = timer_ms() ? timer_ms() : 1u;
	st.power_hold_active = 0u;
	st.power_hold_count = 0u;
	st.power_off_requested = 0u;
	if (active && !noexpire && st.pwr_last_ms == 0u)
		st.pwr_last_ms = timer_ms() ? timer_ms() : 1u;
}

void at32_power_off(void)
{
	uint8_t zero = 0x00u;
	uint32_t i;

	lcd_set_backlight(0u);
	st.pwr_released = 0u;
	for (i = 0; i < 3u; i++) {
		at32_send_frame(AT32_CMD_POWER_CTL, &zero, 1u);
		mdelay(20u);
	}
	{
		uint32_t t0 = timer_ms();                              /* stock: on the release frame 0x1040 two more 0x21(00), or after 1 s */
		while (!st.pwr_released && (timer_ms() - t0) < 1000u)
			at32_poll();
	}
	for (i = 0; i < 2u; i++) {
		at32_send_frame(AT32_CMD_POWER_CTL, &zero, 1u);
		mdelay(20u);
	}
	mdelay(300u);
	wdt_reset_now();
	irq_global_disable();
	for (;;)
		;
}

const struct at32_state *at32_get_state(void)
{
	return &st;
}

const char *at32_key_event_name(uint16_t code)
{
	switch (code >> 8) {
	case 0x01u: return "SHORT";
	case 0x04u: return "LONG ";
	case 0x06u: return "HOLD ";
	case 0x10u: return "REL  ";
	default:    return "UNK  ";
	}
}

const char *at32_key_button_name(uint16_t code)
{
	switch (code & 0xFFu) {
	case 0x01u: return "UP   ";
	case 0x02u: return "DOWN ";
	case 0x04u: return "OK   ";
	case 0x08u: return "BACK ";
	case 0x10u: return "LEFT ";
	case 0x20u: return "RIGHT";
	case 0x40u: return "POWER";
	default:    return "NONE ";
	}
}
