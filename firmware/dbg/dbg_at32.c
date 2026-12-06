/* dbg_at32.c - OP_AT32: polled UART0 handshake with the AT32F425 companion MCU.
 *
 * Frame format and parser are the ones of fw/src/at32.c (AA 55 cmd len data.. sumH sumL,
 * sum = 16-bit cmd+len+data, parser accepts AA/5A + 55/A5), but polled, no IRQs.
 * UART0 setup follows the stock bootloader (analysis/hwspec/sec_at32_gpio.md §1,
 * sec_prei2c_audit.md §1.2 row 1.3, and dev/payload/getuid.c, which already talked to this
 * AT32 from FEL): PE0/PE1 func 5, no pull, CCU gate + reset bit 20, FIFO on, 8N1, 115200.
 *
 * Stock bootloader order (sec_prei2c_audit.md §1.2): PE4 out+pull-up=1 (bl:0x80000CC0),
 * 0x16/0x12/0x14 each <=5 tries x <=100 ms waiting for any valid non-0x01/0x23 frame,
 * 0x26 + 01..0F 00 (bl:0x80000678), wait for the unsolicited 0x23 boot reason, then launch
 * (bl:0x80000A00): 0x25(01), PE4 out *no pull* =1, 30 ms, 0x21(01), PE4=0, 5 ms, PE4=1.
 * (The bootloader's delay_ms may really be ~6.8x shorter, sec_prei2c_audit.md §1.5: the gap
 * and the pulse length are therefore parameters.)
 *
 * Arguments (dbg_op.a[]):
 *   a0 steps: bit0 flush (64 x 0x00 then 10 ms), bit1 0x16(00), bit2 0x12(00), bit3 0x14(00),
 *             bit4 0x26(16 bytes), bit5 0x25(01), bit6 0x21(01), bit7 wait for a 0x23 frame
 *             (after the queries, before 0x25). Order is always as listed.
 *   a1 PE4: 0 untouched; 1 drive high (output, pull-up, 1) before the steps;
 *           2 stock: high (pull-up) before the steps + launch sequence for 0x25/0x21;
 *           3 launch sequence only (PE4 untouched until the 0x25 step).
 *   a2 reply timeout per query ms (bits 15:0, default 100, max 1000) | tries << 16 (default 5)
 *   a3 listen before the first step ms (bits 15:0, default 30) | wait-0x23 ms << 16 (def. 500)
 *   a4 listen after the last step, ms (default 200)
 *   a5 flags: bit0 0x26 payload = 16 x 0x00 (as fw/src/at32.c) instead of stock 01..0F 00;
 *             bit1 m2 tail: 100 ms then a second 0x21(01) (fw/src/at32.c, stock sends one);
 *             bit2 keep the PE4 pull-up at launch (stock removes it, bl:0x80000A20);
 *             bit3 after launch: PD0 = output, pull 0, 1 (stock Audio_Thread 0x800835B0);
 *             bit4 after launch: PE3 = input, pull 0 (stock Audio_Thread 0x80083610);
 *             bits31:16 UART divisor override (0 = from the CCU APB clock)
 *   a6 launch timing: bits 7:0 gap 0x25 -> 0x21 in ms (0 = 30), bits 31:8 PE4 low pulse in us
 *      (0 = 5000)
 * 0x21 is only ever sent with data 01 (0x21(00) is the power-off command).
 * PE4 is left as the selected mode configured it: that is the experiment.
 */
#include "mon.h"

#define BAUD 115200u

/* ---- RX logging: every byte with its timestamp, batched into R_UART_RX records ---- */
struct rxent { u32 t_us; u8 b; u8 lsr; u16 z; };
static struct rxent rxbuf[32];
static u32 rxn;

static void rx_flush(void)
{
	u32 i;
	u32 *p;
	if (!rxn)
		return;
	p = log_rec(R_UART_RX, rxn * 8u);
	if (p) {
		for (i = 0; i < rxn; i++) {
			p[2 * i] = rxbuf[i].t_us;
			p[2 * i + 1] = (u32)rxbuf[i].b | ((u32)rxbuf[i].lsr << 8);
		}
	}
	rxn = 0;
}

/* ---- frame parser (fw/src/at32.c at32_poll state machine) ---- */
enum { ST_H0, ST_H1, ST_CMD, ST_LEN, ST_DATA, ST_SUMH, ST_SUML };
static u32 p_step;
static u8 p_h0, p_h1, p_cmd, p_len, p_idx, p_sumh;
static u16 p_sum;
static u8 p_data[64];
static u32 last_cmd, frames, replies;   /* replies = valid frames other than 0x01 / 0x23 */
static u32 n23, n23_at_tx;              /* 0x23 frames received / count at the last TX  */
s32 a32_status;           /* last status byte S from a 0x02 frame, -1 = none yet */
s32 a32_reason;           /* last boot reason from a 0x23 frame, -1 = none yet  */
u32 a32_key;              /* last key code from a 0x01 frame, 0 = none yet       */

static void frame_done(u32 ok)
{
	u8 *p = log_rec(R_AT32_FRAME, 8u + p_len);
	u32 i;
	if (p) {
		p[0] = p_h0;
		p[1] = p_h1;
		p[2] = p_cmd;
		p[3] = p_len;
		p[4] = (u8)ok;
		for (i = 0; i < p_len; i++)
			p[8 + i] = p_data[i];
	}
	if (ok) {
		last_cmd = p_cmd;
		frames++;
		if (p_cmd != 0x01u && p_cmd != 0x23u)
			replies++;
		if (p_cmd == 0x23u)
			n23++;
		if (p_cmd == 0x02u && p_len >= 1u)
			a32_status = p_data[0];
		if (p_cmd == 0x23u && p_len >= 2u)
			a32_reason = ((s32)p_data[0] << 8) | p_data[1];
		if (p_cmd == 0x01u && p_len >= 2u)
			a32_key = ((u32)p_data[0] << 8) | p_data[1];
	}
}

static void parse(u8 b)
{
	switch (p_step) {
	case ST_H0:
		if (b == 0xAAu || b == 0x5Au) {
			p_h0 = b;
			p_step = ST_H1;
		}
		break;
	case ST_H1:
		if (b == 0x55u || b == 0xA5u) {
			p_h1 = b;
			p_step = ST_CMD;
		} else if (b == 0xAAu || b == 0x5Au) {
			p_h0 = b;
		} else {
			p_step = ST_H0;
		}
		break;
	case ST_CMD:
		p_cmd = b;
		p_sum = b;
		p_step = ST_LEN;
		break;
	case ST_LEN:
		p_len = b;
		p_sum = (u16)(p_sum + b);
		p_idx = 0;
		if (p_len > sizeof(p_data))
			p_step = ST_H0;
		else
			p_step = p_len ? ST_DATA : ST_SUMH;
		break;
	case ST_DATA:
		p_data[p_idx++] = b;
		p_sum = (u16)(p_sum + b);
		if (p_idx >= p_len)
			p_step = ST_SUMH;
		break;
	case ST_SUMH:
		p_sumh = b;
		p_step = ST_SUML;
		break;
	default:
		frame_done((((u32)p_sumh << 8) | b) == p_sum);
		p_step = ST_H0;
		break;
	}
}

void a32_poll(void)
{
	u32 lsr, n = 0;
	tl_poll();
	while (((lsr = rd(UART0_BASE + U_LSR)) & 1u) && n++ < 256u) {
		u8 b = (u8)rd(UART0_BASE + U_RBR_THR_DLL);
		rxbuf[rxn].t_us = t_us();
		rxbuf[rxn].b = b;
		rxbuf[rxn].lsr = (u8)lsr;
		if (++rxn >= sizeof(rxbuf) / sizeof(rxbuf[0]))
			rx_flush();
		parse(b);
	}
}

void a32_listen(u32 ms)
{
	u32 t0 = t_now(), ticks = ms * 24000u;
	u32 guard = ms * 200000u + 1000u;
	while ((t_now() - t0) < ticks && --guard)
		a32_poll();
	rx_flush();
}

/* ---- TX ---- */
static void tx_byte(u8 b)
{
	u32 t0 = t_now();
	u32 guard = 200000u;
	while (!(rd(UART0_BASE + U_LSR) & 0x20u) && --guard) {   /* THRE */
		a32_poll();
		if (t_now() - t0 > 2u * 24000u) {
			log_event(EV_TX_STUCK, rd(UART0_BASE + U_LSR));
			break;
		}
	}
	wr(UART0_BASE + U_RBR_THR_DLL, b);
}

static void tx_raw(const u8 *buf, u32 len)
{
	u32 i, t0, guard = 200000u;
	u8 *p = log_rec(R_UART_TX, len);
	if (p)
		for (i = 0; i < len; i++)
			p[i] = buf[i];
	for (i = 0; i < len; i++)
		tx_byte(buf[i]);
	t0 = t_now();
	while (!(rd(UART0_BASE + U_LSR) & 0x40u) && --guard) {    /* TEMT */
		a32_poll();
		if (t_now() - t0 > 20u * 24000u)
			break;
	}
}

void a32_send(u8 cmd, const u8 *data, u32 len)
{
	n23_at_tx = n23;
	u8 buf[6 + 16];
	u32 sum = cmd + len, i;
	if (len > 16u)
		len = 16u;
	buf[0] = 0xAAu;
	buf[1] = 0x55u;
	buf[2] = cmd;
	buf[3] = (u8)len;
	for (i = 0; i < len; i++) {
		buf[4 + i] = data[i];
		sum += data[i];
	}
	buf[4 + len] = (u8)(sum >> 8);
	buf[5 + len] = (u8)sum;
	tx_raw(buf, 6u + len);
}

/* send a query, wait for any non-unsolicited reply frame (0x01 key / 0x23 boot reason are
 * unsolicited, like the stock ISR), keep at least 20 ms between commands (fw/src/at32.c). */
int a32_query(u8 cmd, const u8 *data, u32 len, u32 timeout_ms, u32 tries)
{
	u32 t, k;
	log_event(EV_AT32_STEP, cmd);
	tl_mark(TL_AT32_BEFORE | cmd);
	for (k = 0; k < tries; k++) {
		u32 r0;
		if (!budget_left_ms(timeout_ms + 5u))
			break;
		r0 = replies;
		a32_send(cmd, data, len);
		t = t_now();
		while ((t_now() - t) < timeout_ms * 24000u) {
			a32_poll();
			if (replies != r0)
				break;
		}
		rx_flush();
		if (replies != r0) {
			tl_mark(TL_AT32_AFTER | cmd);
			return 1;
		}
		log_event(EV_AT32_TIMEOUT, cmd);
	}
	tl_mark(TL_AT32_AFTER | cmd);
	return 0;
}

void a32_pe4(u32 level, u32 pull)
{
	pio_out(PORT_E, 4u, level);
	pio_pull(PORT_E, 4u, pull);
	pio_cfg(PORT_E, 4u, 1u);
	log_event(EV_PE4_SET, level);
	tl_mark(TL_PE4 | level);
}

static void uart0_setup(u32 div);

/* UART0 + parser setup; div 0 = from the CCU APB clock. Returns the divisor or 0. */
u32 a32_begin(u32 div)
{
	rxn = 0;
	p_step = ST_H0;
	frames = 0;
	replies = 0;
	n23 = n23_at_tx = 0;
	last_cmd = 0;
	a32_status = -1;
	a32_reason = -1;
	a32_key = 0u;
	if (!div) {
		u32 apb = clk_apb_hz();
		div = udiv(apb + 8u * BAUD, 16u * BAUD);
	}
	if (div == 0u || div > 0xFFFFu)
		return 0;
	log_event(EV_UART_DIV, div);
	uart0_setup(div);
	return div;
}

/* stock bootloader app-launch path (bl:0x80000A00..0x80000A60) */
void a32_launch(u32 gap_ms, u32 pulse_us, u32 pull)
{
	static const u8 one = 1u;
	log_event(EV_AT32_STEP, 0x25u);
	tl_mark(TL_AT32_BEFORE | 0x25u);
	a32_send(0x25u, &one, 1u);
	tl_mark(TL_AT32_AFTER | 0x25u);
	a32_pe4(1u, pull);                      /* bl:0x80000A20: pull removed */
	a32_listen(gap_ms);
	log_event(EV_AT32_STEP, 0x21u);
	tl_mark(TL_AT32_BEFORE | 0x21u);
	a32_send(0x21u, &one, 1u);
	tl_mark(TL_AT32_AFTER | 0x21u);
	a32_pe4(0u, pull);
	{
		u32 t0 = t_now();
		while ((t_now() - t0) < pulse_us * TICKS_PER_US)
			a32_poll();
	}
	a32_pe4(1u, pull);
}

static void uart0_setup(u32 div)
{
	pio_cfg(PORT_E, 0u, 5u);
	pio_cfg(PORT_E, 1u, 5u);
	pio_pull(PORT_E, 0u, 0u);
	pio_pull(PORT_E, 1u, 0u);
	wr(CCU_BUS_GATE2, rd(CCU_BUS_GATE2) | GATE2_UART0);
	wr(CCU_BUS_RST2, rd(CCU_BUS_RST2) & ~GATE2_UART0);
	mdelay(2u);
	wr(CCU_BUS_RST2, rd(CCU_BUS_RST2) | GATE2_UART0);
	udelay(100u);
	wr(UART0_BASE + U_IER_DLH, 0u);         /* polled */
	wr(UART0_BASE + U_MCR, 0u);
	wr(UART0_BASE + U_IIR_FCR, 0x07u);      /* FIFO enable, reset RX/TX FIFOs */
	wr(UART0_BASE + U_LCR, 0x83u);          /* DLAB, 8N1 */
	wr(UART0_BASE + U_RBR_THR_DLL, div & 0xFFu);
	wr(UART0_BASE + U_IER_DLH, (div >> 8) & 0xFFu);
	wr(UART0_BASE + U_LCR, 0x03u);
	{
		u32 n = 0;
		while ((rd(UART0_BASE + U_LSR) & 1u) && n++ < 256u)
			(void)rd(UART0_BASE + U_RBR_THR_DLL);
	}
}

/* wait up to ms for an unsolicited 0x23 frame (boot reason) */
int a32_wait23(u32 ms)
{
	/* any 0x23 received since the last command we sent counts (it often arrives right
	 * behind the 0x26 reply); otherwise wait for one */
	u32 t0 = t_now();
	log_event(EV_AT32_STEP, 0x23u);
	tl_mark(TL_AT32_BEFORE | 0x23u);
	while (n23 == n23_at_tx && (t_now() - t0) < ms * 24000u)
		a32_poll();
	rx_flush();
	tl_mark(TL_AT32_AFTER | 0x23u);
	if (n23 == n23_at_tx) {
		log_event(EV_AT32_TIMEOUT, 0x23u);
		return 0;
	}
	return 1;
}

s32 op_at32(const struct dbg_op *op, const struct dbg_params *par)
{
	static const u8 z64[64] = { 0 };
	static const u8 chal_stock[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0 };
	static const u8 z16[16] = { 0 };
	u32 steps = op->a[0], pe4 = op->a[1];
	u32 tmo = (op->a[2] & 0xFFFFu) ? (op->a[2] & 0xFFFFu) : 100u;
	u32 tries = (op->a[2] >> 16) ? (op->a[2] >> 16) : 5u;
	u32 pre = (op->a[3] & 0xFFFFu) ? (op->a[3] & 0xFFFFu) : 30u;
	u32 w23 = (op->a[3] >> 16) ? (op->a[3] >> 16) : 500u;
	u32 listen = op->a[4] ? op->a[4] : 200u;
	u32 flags = op->a[5];
	u32 gap = (op->a[6] & 0xFFu) ? (op->a[6] & 0xFFu) : 30u;
	u32 pulse = (op->a[6] >> 8) ? (op->a[6] >> 8) : 5000u;
	u32 div = flags >> 16;
	u32 launch_pull = (flags & 4u) ? 1u : 0u;
	u8 zero = 0u, one = 1u;
	(void)par;

	if (pe4 > 3u || tmo > 1000u || tries > 5u || listen > DBG_BUDGET_MAX ||
	    pre > DBG_BUDGET_MAX || w23 > DBG_BUDGET_MAX || pulse > 100000u)
		return RES_BAD_ARGS;
	if (!a32_begin(div))
		return RES_BAD_ARGS;
	log_event(EV_PE4_MODE, pe4);

	if (!budget_left_ms(pre))
		return RES_BUDGET;
	a32_listen(pre);

	if (pe4 == 1u || pe4 == 2u)
		a32_pe4(1u, 1u);                 /* bl:0x80000CC0: out, pull-up, 1 */

	if (steps & 0x01u) {
		log_event(EV_AT32_STEP, 0x100u);
		tl_mark(TL_AT32_BEFORE | 0x100u);
		tx_raw(z64, sizeof(z64));
		a32_listen(10u);
		tl_mark(TL_AT32_AFTER | 0x100u);
	}
	if (steps & 0x02u)
		a32_query(0x16u, &zero, 1u, tmo, tries);
	if (steps & 0x04u)
		a32_query(0x12u, &zero, 1u, tmo, tries);
	if (steps & 0x08u)
		a32_query(0x14u, &zero, 1u, tmo, tries);
	if (steps & 0x10u)
		a32_query(0x26u, (flags & 1u) ? z16 : chal_stock, 16u, tmo, tries);
	if (steps & 0x80u) {
		if (!budget_left_ms(w23 + 50u)) {
			rx_flush();
			return RES_BUDGET;
		}
		a32_wait23(w23);
	}
	if (!budget_left_ms(gap + udiv(pulse, 1000u) + 50u)) {
		rx_flush();
		return RES_BUDGET;
	}
	if (pe4 >= 2u) {
		a32_launch(gap, pulse, launch_pull);
	} else {
		if (steps & 0x20u) {
			log_event(EV_AT32_STEP, 0x25u);
			tl_mark(TL_AT32_BEFORE | 0x25u);
			a32_send(0x25u, &one, 1u);
			a32_listen(gap);
			tl_mark(TL_AT32_AFTER | 0x25u);
		}
		if (steps & 0x40u) {
			log_event(EV_AT32_STEP, 0x21u);
			tl_mark(TL_AT32_BEFORE | 0x21u);
			a32_send(0x21u, &one, 1u);
			tl_mark(TL_AT32_AFTER | 0x21u);
		}
	}
	if (flags & 2u) {
		a32_listen(100u);
		log_event(EV_AT32_STEP, 0x21u);
		tl_mark(TL_AT32_BEFORE | 0x21u);
		a32_send(0x21u, &one, 1u);
		tl_mark(TL_AT32_AFTER | 0x21u);
	}
	if (flags & 8u) {                          /* PD0 = 1, output, no pull */
		pio_out(PORT_D, 0u, 1u);
		pio_pull(PORT_D, 0u, 0u);
		pio_cfg(PORT_D, 0u, 1u);
		tl_mark(TL_PINSET | 0xD0u);
	}
	if (flags & 16u) {                         /* PE3 = input, no pull */
		pio_pull(PORT_E, 3u, 0u);
		pio_cfg(PORT_E, 3u, 0u);
		tl_mark(TL_PINSET | 0xE3u);
	}
	if (!budget_left_ms(listen))
		listen = 1u;
	a32_listen(listen);
	return RES_OK;
}
