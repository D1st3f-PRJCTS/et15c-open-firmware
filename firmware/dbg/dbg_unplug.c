/* dbg_unplug.c - OP_UNPLUG: get the AT32 out of its USB/charging state, then do exactly what
 * the stock bootloader does before launching the app, and look for the thermal module.
 *
 * Why: running the stock bootloader over FEL with USB plugged in (as every FEL session is)
 * makes the AT32 report charging (S & 0x20) and boot reason 0x0108 (USB mode), and the stock
 * bootloader then never launches the app (sec_prei2c_audit.md §1.2 rows 1.15/1.16,
 * sec_lcd_sd_cfg_boot.md §7.3). The module is probably unpowered in that state.
 *
 * Sequence (each phase logged; mon_progress() lets the LCD build draw it):
 *  1. UART0 up; 0x12 status query, listen for a 0x23 boot-reason frame.
 *  2. Wait (a0 seconds) for a trigger, polling 0x12 every a4 ms and logging every frame:
 *     - S & 0x20 cleared (USB unplugged)                         [default]
 *     - Power key held (0x01 frame, button 0x40, event 0x04/0x06) [flag UF_KEY]
 *  3. PE4 out + pull-up = 1, 0x16/0x12/0x14/0x26 (5 tries x 100 ms), wait 0x23, stock launch
 *     (0x25(01), PE4 no pull = 1, gap, 0x21(01), PE4 = 0 pulse, PE4 = 1).
 *  4. Line timeline: PE11/PE12/PE5 as GPIO inputs (no pull), R_TL every 100 ms for a2 ms,
 *     plus every change in between.
 *  5. Hardware TWI late retry of 0x70 (OP_TWI_RETRY, no bit-bang), a3 = attempts | ival << 16.
 *  6. On ACK: module ID (74/20 R) read in the payload.
 *  7. PE5 watch for 1 s (input, never driven).
 *  R_UNPLUG summary at the end.
 *
 * Arguments: a0 wait for trigger, s (default 90, max 150); a1 flags UF_*; a2 timeline ms
 * (default 3000, max 20000); a3 TWI attempts (bits 15:0, default 40) | interval ms << 16
 * (default 500); a4 0x12 poll period ms (default 500); a5 TWI Hz (default 100000);
 * a6 launch timing as OP_AT32 a6.
 * The whole op may take up to ~165 s: over FEL it outlives sunxi-fel's 10 s USB timeout, so
 * use it from the standalone LCD build (dbg_lcd.c) unless UF_STOP_AFTER_LAUNCH keeps it short.
 */
#include "mon.h"

#define UF_NO_HANDSHAKE   (1u << 0)  /* launch without 0x16/0x12/0x14/0x26 first          */
#define UF_NO_WAIT        (1u << 1)  /* launch immediately (no trigger)                    */
#define UF_ABORT_TMO      (1u << 2)  /* on trigger timeout stop instead of launching anyway */
#define UF_KEEP_PULL      (1u << 3)  /* keep PE4 pull-up at launch                          */
#define UF_APP_PINS       (1u << 4)  /* PD0 = 1 output, PE3 input after launch (stock app)  */
#define UF_IFLG_W1        (1u << 5)  /* TWI INT_FLAG write-1-to-clear                       */
#define UF_KEY            (1u << 6)  /* Power-key hold is also a trigger                    */
#define UF_NO_UNPLUG      (1u << 7)  /* S & 0x20 clearing is NOT a trigger (key only)       */
#define UF_STOP_AFTER_LAUNCH (1u << 8) /* stop after phase 3 (FEL-friendly, host continues) */

static u32 ms_now(void)
{
	return udiv(t_now(), 24000u);
}

static void put_sum(struct unplug_sum *u)
{
	u32 *p = log_rec(R_UNPLUG, sizeof(*u));
	u32 i;
	if (p)
		for (i = 0; i < sizeof(*u) / 4u; i++)
			p[i] = ((u32 *)u)[i];
}

s32 op_unplug(const struct dbg_op *op, const struct dbg_params *par)
{
	static const u8 chal[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0 };
	static struct unplug_sum u;
	static u8 idbuf[64];
	u32 wait_s = op->a[0] ? op->a[0] : 90u;
	u32 fl = op->a[1];
	u32 settle = op->a[2] ? op->a[2] : 3000u;
	u32 tries = (op->a[3] & 0xFFFFu) ? (op->a[3] & 0xFFFFu) : 40u;
	u32 ival = (op->a[3] >> 16) ? (op->a[3] >> 16) : 500u;
	u32 poll = op->a[4] ? op->a[4] : 500u;
	u32 hz = op->a[5] ? op->a[5] : 100000u;
	u32 gap = (op->a[6] & 0xFFu) ? (op->a[6] & 0xFFu) : 30u;
	u32 pulse = (op->a[6] >> 8) ? (op->a[6] >> 8) : 5000u;
	u8 zero = 0u;
	u32 i, total;

	if (wait_s > 150u || settle > 20000u || tries > 200u || ival < 100u || ival > 5000u ||
	    poll < 100u || poll > 5000u || hz < 1000u || hz > 400000u || pulse > 100000u)
		return RES_BAD_ARGS;
	total = wait_s * 1000u + 4000u;
	if (!(fl & UF_STOP_AFTER_LAUNCH))
		total += settle + tries * ival + 6000u;
	if (ms_now() + total > 165000u)
		return RES_BAD_ARGS;
	budget_extend_ms(ms_now() + total);

	for (i = 0; i < sizeof(u); i++)
		((u8 *)&u)[i] = 0u;
	u.t_ack_ms = 0xFFFFFFFFu;
	u.id_len = -100;

	/* 1. current AT32 state */
	if (!a32_begin(0u))
		return RES_BAD_ARGS;
	a32_listen(30u);
	(void)a32_query(0x12u, &zero, 1u, 100u, 3u);
	(void)a32_wait23(300u);
	u.s_first = a32_status;
	u.r_first = a32_reason;

	/* 2. wait for the trigger */
	if (!(fl & UF_NO_WAIT)) {
		u32 t0 = ms_now();
		for (;;) {
			u32 el = ms_now() - t0, it0;
			s32 s;
			if (el >= wait_s * 1000u) {
				u.trigger = 3u;
				u.flags |= 2u;
				break;
			}
			mon_progress(PROG_UNPLUG_WAIT, wait_s - udiv(el, 1000u),
				     a32_status < 0 ? 0xFFFFu : (u32)a32_status);
			it0 = ms_now();
			(void)a32_query(0x12u, &zero, 1u, 100u, 1u);
			s = a32_status;
			if (!(fl & UF_NO_UNPLUG) && s >= 0 && !(s & 0x20)) {
				u.trigger = 1u;
				break;
			}
			if ((fl & UF_KEY) && (a32_key & 0xFFu) == 0x40u &&
			    ((a32_key >> 8) == 0x04u || (a32_key >> 8) == 0x06u)) {
				u.trigger = 2u;
				break;
			}
			el = ms_now() - it0;
			if (el < poll)
				a32_listen(poll - el);
		}
		if (u.trigger != 3u)
			u.flags |= 1u;
		u.t_trigger_ms = ms_now();
		log_event(EV_UNPLUG, u.trigger);
		if (u.trigger == 3u && (fl & UF_ABORT_TMO))
			goto done;
	}

	/* 3. stock handshake + launch */
	mon_progress(PROG_LAUNCH, 0u, 0u);
	a32_pe4(1u, 1u);                               /* bl:0x80000CC0 */
	if (!(fl & UF_NO_HANDSHAKE)) {
		(void)a32_query(0x16u, &zero, 1u, 100u, 5u);
		(void)a32_query(0x12u, &zero, 1u, 100u, 5u);
		(void)a32_query(0x14u, &zero, 1u, 100u, 5u);
		(void)a32_query(0x26u, chal, 16u, 100u, 5u);
		(void)a32_wait23(500u);
	}
	a32_launch(gap, pulse, (fl & UF_KEEP_PULL) ? 1u : 0u);
	u.t_launch_ms = ms_now();
	u.flags |= 4u;
	if (fl & UF_APP_PINS) {
		pio_out(PORT_D, 0u, 1u);
		pio_pull(PORT_D, 0u, 0u);
		pio_cfg(PORT_D, 0u, 1u);
		pio_pull(PORT_E, 3u, 0u);
		pio_cfg(PORT_E, 3u, 0u);
		tl_mark(TL_PINSET | 0xD0u);
	}
	if (fl & UF_STOP_AFTER_LAUNCH) {
		a32_listen(200u);
		goto done;
	}

	/* 4. line timeline with PE11/PE12/PE5 as plain inputs */
	pio_pull(PORT_E, 11u, 0u);
	pio_pull(PORT_E, 12u, 0u);
	pio_pull(PORT_E, 5u, 0u);
	pio_cfg(PORT_E, 11u, 0u);
	pio_cfg(PORT_E, 12u, 0u);
	pio_cfg(PORT_E, 5u, 0u);
	tl_auto(1u, TL_MASK_DEF);
	for (i = 0; i * 100u < settle; i++) {
		tl_mark(TL_UNPLUG | (i & 0xFFu));
		mon_progress(PROG_TIMELINE, ms_now() - u.t_launch_ms, rd(PE_DAT));
		a32_listen(100u);
	}
	tl_auto(0u, 0u);
	u.lines_end = rd(PE_DAT);

	/* 5. hardware-only late retry */
	{
		struct dbg_op r;
		r.id = OP_TWI_RETRY;
		r.a[0] = (1u << 9) | ((fl & UF_IFLG_W1) ? (1u << 5) : 0u);   /* keep pins, iflg */
		r.a[1] = hz;
		r.a[2] = 0x70u;
		r.a[3] = ival;
		r.a[4] = tries;
		r.a[5] = 0u;
		r.a[6] = 0u;
		(void)op_twi_retry(&r, par);
		u.attempts = twr_attempts;
		u.last_start = twr_last_start;
		u.last_addr = twr_last_addr;
		if (twr_ack_attempt != 0xFFFFFFFFu) {
			u.flags |= 8u;
			u.t_ack_ms = ms_now() - u.t_launch_ms;
		}
	}

	/* 6. module ID */
	if (u.flags & 8u) {
		u.id_len = i2c_sensor_id(idbuf, sizeof(idbuf));
		if (u.id_len > 0) {
			u32 n = (u32)u.id_len - 8u;            /* F0 L 36 cls sub rw | data | CHK FF */
			u.flags |= 16u;
			if (n > sizeof(u.id))
				n = sizeof(u.id);
			for (i = 0; i < n; i++)
				u.id[i] = idbuf[6 + i];
		}
	}

	/* 7. PE5 frame sync */
	{
		struct dbg_op w;
		w.id = OP_WATCH;
		w.a[0] = 1000u;
		w.a[1] = 0u;
		w.a[2] = 1u << 5;
		w.a[3] = 0u;
		w.a[4] = 64u;
		w.a[5] = w.a[6] = 0u;
		(void)op_watch(&w);
		u.pe5_edges = watch_edges[5];
	}

done:
	u.s_last = a32_status;
	u.r_last = a32_reason;
	put_sum(&u);
	mon_progress(PROG_DONE, (u32)&u, 0u);
	return RES_OK;
}
