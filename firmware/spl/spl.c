/* spl.c - ET15C SD-card boot0 ("SPL"): clocks + DRAM (fw/stage_a), the stock AT32 handshake (sdboot),
 * FEL-escape key, then the application image from the card (SMHC0 PIO read, fw/sdw), CRC check, jump.
 *
 *   BROM (CPU 24 MHz, APB 6 MHz, PLLs off) -> eGON.BT0 at SRAM 0 -> spl_main:
 *     1. DRAM init + clock raise (408/204/102 MHz) = fw/stage_a/dram_init.c, included verbatim
 *     2. Timer2 time base (stale-CUR safe start, as fw/sdw), UART0 115200
 *     3. stock handshake (sdboot/src/sdboot.c, proven on the device): PE4 high, 0x16, 0x12, 0x14, 0x26,
 *        wait 0x23, 0x25(01), PE4 no pull, 30 ms, 0x21(01), PE4 low 5 ms, PE4 high
 *     4. listen 300 ms for the FEL-escape key (hold OK = key frame with button mask 0x04)
 *     5. SD init (CMD0/8/ACMD41/2/3/9/7/16, 400 kHz -> 12 MHz), header at LBA 64, payload at LBA 65..
 *     6. header + payload CRC32, range checks, jump to the entry
 *   The FEL key returns 0 -> BROM FEL routine (start.S), error code in the results block. Any failure WITHOUT the key switches the camera off (0x21(00) x3, like the OS):
 *   the handshake latched the power, a user must not be left with a dead-looking camera in FEL.
 *
 * Results block (SRAM 0xAC00, 0x880 bytes) = sdboot's `struct res` (same offsets, so
 * sdboot/read_result.py decodes the AT32 part) with the SPL fields in the formerly reserved 0x120..0x17F:
 *   0x120 magic "SPL1"   0x124 stage reached   0x128 error code   0x12C FEL key seen
 *   0x130 app load       0x134 app entry       0x138 app length    0x13C payload CRC computed
 *   0x140 payload CRC in header   0x144 DRAM size MiB (stage A)   0x148 SD OCR   0x14C SD RCA
 *   0x150 SD step reached  0x154 last RINT  0x158 t(us) at handshake end  0x15C t(us) at jump
 * AT32 results for the app: 0xD4 status byte S (valid when flags bit 9), 0xB4 boot reason as latched
 * before the launch, 0xB8 after, 0xD8 AT32 version, 0xDC.. rx counters, 0xF0 last key code.
 *
 * Hard rules: SPI0 (0x01C05000..FFF) never addressed; no .bss before start.S zeroes it; no CP15 except
 * the SCTLR read in start.S; interrupts stay masked.
 */
#include "../stage_a/dram_init.c"

typedef uint8_t u8;
typedef uint32_t u32;

#define FEL_KEY_MASK   0x04u        /* OK button; any key event frame (short/long/hold) with this mask bit */
#define APP_LBA        64u
#define APP_MAX_BLOCKS 1983u        /* LBA 65 .. 2047 (first partition starts at LBA 2048) */
#define APP_LOAD_MIN   0x80010000u
#define APP_LOAD_MAX   0x81800000u  /* load + length must not exceed this */
#define KEY_LISTEN_MS  300u

enum { E_OK = 0, E_DRAM = 1, E_BAUD = 3, E_SD_INIT = 4, E_HDR_READ = 5, E_MAGIC = 6, E_HDR_CRC = 7,
       E_RANGE = 8, E_PAYLOAD = 9, E_CRC = 10, E_FEL_KEY = 11, E_TIMER = 12 };
enum { ST_ENTRY = 1, ST_DRAM, ST_CLK, ST_UART, ST_HS, ST_KEYS, ST_SD, ST_HDR, ST_PAYLOAD, ST_CRC, ST_JUMP };

#define UART0      0x01C25000u
#define U_THR      0x00u
#define U_DLH      0x04u
#define U_FCR      0x08u
#define U_LCR      0x0Cu
#define U_MCR      0x10u
#define U_LSR      0x14u
#define U_USR      0x7Cu
#define CCU_GATE2  0x01C20068u
#define CCU_RST2   0x01C202D0u
#define PE_CFG0    0x01C20890u
#define PE_DATA    0x01C208A0u
#define PE_PULL0   0x01C208ACu
#define TMR2_CTRL  0x01C20C30u
#define TMR2_INTV  0x01C20C34u
#define TMR2_CUR   0x01C20C38u
#define WDT_CTRL   0x01C20CB0u

/* ---- results block: sdboot struct res, trimmed of its logging tables (offsets unchanged) ---- */
#define RES_ADDR  0xAC00u
struct res {
	u32 magic, version, status, flags;                           /* 0x00 */
	u32 variant, policy, timing_pm, reason_wait_ms;              /* 0x10 */
	u32 cpu_hz, ahb_hz, apb_hz, divisor;                         /* 0x20 */
	u32 baud_err_ppm;                                            /* 0x30 */
	u32 r_pll_cpu, r_pll_periph, r_cpu_cfg;                      /* 0x34 */
	u32 r_ahb_apb, r_gate2, r_rst2, r_pe_cfg0;                   /* 0x40 */
	u32 r_pe_pull0, r_pe_data, r_wdt_ctrl, r_wdt_cfg;            /* 0x50 */
	u32 r_wdt_mode, e_sp, e_lr, e_cpsr;                          /* 0x60 */
	u32 e_sctlr, x_fel_target, t_total, rsv_70;                  /* 0x70 */
	u32 marks[12];                                               /* 0x80 */
	u32 reason_first, reason_pre, reason_post, reason_count;     /* 0xB0 */
	u32 t_reason_first, t_reason_last, reason_int_min, reason_int_max; /* 0xC0 */
	u32 branch, stat_byte, ver_u16, rx_bytes;                    /* 0xD0 */
	u32 rx_frames, rx_badsum, lsr_err, key_frames;               /* 0xE0 */
	u32 last_key, tx_bytes, tx_frames, ev_total;                 /* 0xF0 */
	u32 txlog_total, frames_total, ev_rx_dropped, rsv_10c;       /* 0x100 */
	u32 p_pll_cpu, p_pll_periph, p_cpu_cfg, p_ahb_apb;           /* 0x110 */
	u32 spl_magic, spl_stage, spl_error, spl_fel_key;            /* 0x120 */
	u32 app_load, app_entry, app_len, crc_calc;                  /* 0x130 */
	u32 crc_hdr, dram_mb, sd_ocr, sd_rca;                        /* 0x140 */
	u32 sd_step, sd_rint, t_hs_us, t_jump_us;                    /* 0x150 */
	u32 rsv_160[8];                                              /* 0x160 */
	u32 rest[(0x880 - 0x180) / 4];
};
_Static_assert(sizeof(struct res) == 0x880, "layout");
_Static_assert(__builtin_offsetof(struct res, branch) == 0xD0, "layout");
_Static_assert(__builtin_offsetof(struct res, spl_magic) == 0x120, "layout");
#define R ((volatile struct res *)RES_ADDR)

/* flags (same bits as sdboot) */
#define F_STATUS_VALID (1u << 9)
#define F_LAUNCHED     (1u << 15)
#define F_NO_REASON    (1u << 19)
#define F_CLK_RAISED   (1u << 20)

struct ctx {
	u32 t0;
	u32 p_state, p_len, p_idx, p_sum, p_hi, p_cmd;
	u8 p_buf[0x30];
	u32 reply_ready, reply_len, reply_sum;
	u8 reply[0x30];
	u32 reason_cur, reason_seen;
	u32 fel_key;
};
static struct ctx C;

/* ---- time: Timer2 at 24 MHz; g_t0 only accepted from two consecutive decreasing reads near the reload
 * value (a stale CUR right after enable wrapped every wait; see fw/sdw 16ee16b) ---- */
static u32 now(void)
{
	return C.t0 - rd(TMR2_CUR);
}

static int timer_up(void)
{
	u32 i, a, b;
	wr(TMR2_CTRL, 0u);
	wr(TMR2_INTV, 0xFFFFFFFFu);
	wr(TMR2_CTRL, (1u << 2) | (1u << 1));
	for (i = 0; i < 100000u && (rd(TMR2_CTRL) & 2u); i++)
		;
	wr(TMR2_CTRL, (1u << 2) | 1u);
	for (i = 0; i < 200000u; i++) {
		a = rd(TMR2_CUR);
		b = rd(TMR2_CUR);
		if (a > 0xF0000000u && b < a && (a - b) < 0x1000u) {
			C.t0 = b;
			return 1;
		}
	}
	return 0;
}

static void wait_us(u32 us)
{
	u32 t = now();
	while (now() - t < us * 24u)
		;
}

static int within(u32 t, u32 ms)
{
	return (now() - t) < ms * 24000u;
}

/* ---- PIO ---- */
static void pe_cfg(u32 pin, u32 func, u32 pull)
{
	u32 a = PE_CFG0 + (pin >> 3) * 4u, sh = (pin & 7u) * 4u;
	u32 pa = PE_PULL0 - 0x10u + (pin >> 4) * 4u + 0x10u, ps = (pin & 15u) * 2u;
	wr(a, (rd(a) & ~(0xFu << sh)) | ((func & 0xFu) << sh));
	wr(pa, (rd(pa) & ~(3u << ps)) | ((pull & 3u) << ps));
}

/* ---- AT32 frames (parser of sdboot / ISR bl:0x80003C94) ---- */
static void frame_done(void)
{
	u32 i, len = C.p_len, cmd = C.p_cmd;
	R->rx_frames++;
	if (cmd == 0x01u) {                       /* key event */
		u32 k = (len >= 2u) ? (((u32)C.p_buf[0] << 8) | C.p_buf[1]) : 0;
		u32 ev = k >> 8;
		R->key_frames++;
		R->last_key = k;
		if ((ev == 0x01u || ev == 0x04u || ev == 0x06u) && (k & FEL_KEY_MASK))
			C.fel_key = 1;
	} else if (cmd == 0x23u) {                /* boot reason */
		u32 v = (len >= 2u) ? (((u32)C.p_buf[0] << 8) | C.p_buf[1]) : 0;
		if (R->reason_count == 0)
			R->reason_first = v;
		R->reason_count++;
		C.reason_cur = v;
		C.reason_seen = 1;
	} else {                                  /* solicited reply */
		C.reply_ready = 1;
		C.reply_len = len;
		C.reply_sum = C.p_sum & 0xFFFFu;
		for (i = 0; i < 0x30u; i++)
			C.reply[i] = (i < len && i < 0x2Au) ? C.p_buf[i] : 0;
	}
}

static void parse_byte(u32 b)
{
	switch (C.p_state) {
	case 0:
		if (b == 0xAAu)
			C.p_state = 1;
		break;
	case 1:
		if (b == 0x55u)
			C.p_state = 2;
		else if (b != 0xAAu)
			C.p_state = 0;
		break;
	case 2:
		C.p_cmd = b;
		C.p_sum = b;
		C.p_state = 3;
		break;
	case 3:
		C.p_len = b;
		C.p_sum += b;
		C.p_idx = 0;
		C.p_state = (b == 0) ? 5 : 4;
		if (b > 0x2Au) {
			C.p_state = 0;
			R->rx_badsum++;
		}
		break;
	case 4:
		C.p_buf[C.p_idx++] = (u8)b;
		C.p_sum += b;
		if (C.p_idx >= C.p_len)
			C.p_state = 5;
		break;
	case 5:
		C.p_hi = b;
		C.p_state = 6;
		break;
	default:
		if (((C.p_hi << 8) | b) == (C.p_sum & 0xFFFFu))
			frame_done();
		else
			R->rx_badsum++;
		C.p_state = 0;
		break;
	}
}

static void rx_poll(void)
{
	u32 lsr;
	while ((lsr = rd(UART0 + U_LSR)) & 1u) {
		u32 b = rd(UART0 + U_THR) & 0xFFu;
		R->rx_bytes++;
		if (lsr & 0x1Eu)
			R->lsr_err++;
		parse_byte(b);
	}
}

static void delay_ms(u32 ms)               /* stock delay_ms(n) at nominal scale, polling the UART */
{
	u32 t = now();
	while (now() - t < ms * 24000u)
		rx_poll();
}

static void tx_byte(u32 b)
{
	u32 i;
	for (i = 0; i < 400000u && !(rd(UART0 + U_USR) & 2u); i++)
		rx_poll();
	if (!(rd(UART0 + U_USR) & 2u))
		return;
	wr(UART0 + U_THR, b);
	R->tx_bytes++;
}

static void tx_frame(u32 cmd, const u8 *data, u32 len)
{
	u32 sum = cmd + len, i;
	R->tx_frames++;
	tx_byte(0xAAu);
	tx_byte(0x55u);
	tx_byte(cmd);
	tx_byte(len);
	for (i = 0; i < len; i++) {
		tx_byte(data[i]);
		sum += data[i];
	}
	sum &= 0xFFFFu;
	tx_byte(sum >> 8);
	tx_byte(sum & 0xFFu);
}

/* query with stock retry semantics (sdboot do_query): <= tries, 102 ms window, ok_mode 0: value > 0 */
static void do_query(u32 cmd, const u8 *pl, u32 plen, u32 tries, u32 pre_ms, u32 ok_mode)
{
	u32 k;
	for (k = 1; k <= tries; k++) {
		u32 t, val;
		C.reply_ready = 0;
		tx_frame(cmd, pl, plen);
		if (pre_ms)
			delay_ms(pre_ms);
		t = now();
		while (!C.reply_ready && now() - t < 102u * 24000u)
			rx_poll();
		if (!C.reply_ready)
			continue;
		val = (cmd == 0x16u) ? (((u32)C.reply[0] << 8) | C.reply[1]) : C.reply[0];
		if (cmd == 0x16u)
			R->ver_u16 = val;
		if (cmd == 0x12u && C.reply_len > 0) {
			R->stat_byte = val;
			R->flags |= F_STATUS_VALID;
		}
		if (C.reply_len > 0 && (ok_mode == 1 || val > 0))
			break;
	}
}

static void uart_up(void)
{
	pe_cfg(0, 5, 0);
	pe_cfg(1, 5, 0);
	wr(CCU_GATE2, rd(CCU_GATE2) | (1u << 20));
	wr(CCU_RST2, rd(CCU_RST2) & ~(1u << 20));
	wait_us(10000u);
	wr(CCU_RST2, rd(CCU_RST2) | (1u << 20));
	wr(UART0 + U_DLH, 0);                                 /* IER = 0 (polled) */
	wr(UART0 + U_FCR, 0x37u);
	wr(UART0 + U_MCR, 0);
	wr(UART0 + U_LCR, rd(UART0 + U_LCR) | 0x80u);
	wr(UART0 + U_THR, 55u);                               /* DLL: 102 MHz / (16 * 55) = 115.9 kHz (+0.6 %) */
	wr(UART0 + U_DLH, 0);
	wr(UART0 + U_LCR, rd(UART0 + U_LCR) & ~0x80u);
	wr(UART0 + U_LCR, (rd(UART0 + U_LCR) & ~0x1Fu) | 3u);
	while (rd(UART0 + U_LSR) & 1u)
		(void)rd(UART0 + U_THR);
}

static void at32_handshake(void)
{
	static const u8 challenge[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0 }; /* bl:0x80012E9C */
	static const u8 zero1[1] = { 0 };
	static const u8 one1[1] = { 1 };

	pe_cfg(4, 1, 1);                                  /* bl:0x80000CAC: PE4 out, pull-up, high */
	wr(PE_DATA, rd(PE_DATA) | (1u << 4));
	do_query(0x16u, zero1, 1, 5, 0, 0);
	do_query(0x12u, zero1, 1, 5, 0, 0);
	do_query(0x14u, zero1, 1, 5, 0, 1);
	do_query(0x26u, challenge, 16, 1, 10, 1);
	{
		u32 t = now();                            /* wait (sdboot addition) for the unsolicited 0x23, <= 500 ms */
		while (!C.reason_seen && now() - t < 500u * 24000u)
			rx_poll();
	}
	R->reason_pre = C.reason_cur;
	if (!C.reason_seen)
		R->flags |= F_NO_REASON;
	C.reason_cur = 0;
	delay_ms(50);
	R->reason_post = C.reason_cur;
	/* sdboot REASON_POLICY 1: launch whatever the reason is, never send 0x21(00) */
	tx_frame(0x25u, one1, 1);                         /* bl:0x80000A08 */
	pe_cfg(4, 1, 0);                                  /* bl:0x80000A20 PE4 out, pull removed */
	wr(PE_DATA, rd(PE_DATA) | (1u << 4));
	delay_ms(30);
	tx_frame(0x21u, one1, 1);                         /* bl:0x80000A40 */
	wr(PE_DATA, rd(PE_DATA) & ~(1u << 4));
	delay_ms(5);
	wr(PE_DATA, rd(PE_DATA) | (1u << 4));
	R->flags |= F_LAUNCHED;
}

/* ================================================================== SMHC0 PIO read (fw/sdw/sdw.c) */
#define CCU_SMHC0_CLK  0x01C20088u
#define PF_CFG0        0x01C208B4u
#define PF_PULL0       0x01C208D0u
#define SD_BASE   0x01C0F000u
#define SD_GCTL   (SD_BASE + 0x00u)
#define SD_CKCR   (SD_BASE + 0x04u)
#define SD_TMOR   (SD_BASE + 0x08u)
#define SD_BWDR   (SD_BASE + 0x0Cu)
#define SD_BKSR   (SD_BASE + 0x10u)
#define SD_BYCR   (SD_BASE + 0x14u)
#define SD_CMDR   (SD_BASE + 0x18u)
#define SD_CAGR   (SD_BASE + 0x1Cu)
#define SD_RESP0  (SD_BASE + 0x20u)
#define SD_IMKR   (SD_BASE + 0x30u)
#define SD_RISR   (SD_BASE + 0x38u)
#define SD_STAR   (SD_BASE + 0x3Cu)
#define SD_FIFO   (SD_BASE + 0x200u)

#define CMD_START   (1u << 31)
#define CMD_UPCLK   ((1u << 21) | (1u << 13))
#define CMD_INITSEQ (1u << 15)
#define CMD_AUTOSTP (1u << 12)
#define CMD_DATA    ((1u << 9) | (1u << 13))
#define R_R1        ((1u << 6) | (1u << 8))
#define R_R2        ((1u << 6) | (1u << 7) | (1u << 8))
#define R_R3        (1u << 6)
#define RI_DONE     (1u << 2)
#define RI_DATA     (1u << 3)
#define RI_AUTO     (1u << 14)
#define RI_RESPTMO  (1u << 8)
#define RI_ERRORS   ((1u << 1) | (1u << 6) | (1u << 7) | (1u << 8) | (1u << 9) | (1u << 11) | (1u << 12) | (1u << 13) | (1u << 15))

static u32 sd_ccs, sd_rca_g;

static int upclk(void)
{
	u32 t = now();
	wr(SD_RISR, 0xFFFFFFFFu);
	wr(SD_CMDR, CMD_START | CMD_UPCLK);
	while (rd(SD_CMDR) & CMD_START)
		if (!within(t, 200u))
			return -1;
	wr(SD_RISR, 0xFFFFFFFFu);
	return 0;
}

/* 0 ok, else the RINT (never 0) */
static u32 sd_cmd(u32 idx, u32 arg, u32 flags, u32 *resp, int busy)
{
	u32 t = now(), rint;
	wr(SD_RISR, 0xFFFFFFFFu);
	wr(SD_CAGR, arg);
	wr(SD_CMDR, CMD_START | flags | idx);
	do {
		rint = rd(SD_RISR);
		if (rint & (RI_DONE | RI_ERRORS))
			break;
	} while (within(t, 300u));
	R->sd_rint = rint;
	if (!(rint & (RI_DONE | RI_ERRORS)))
		return 0x80000000u;
	if (resp && (flags & (1u << 6))) {
		if (flags & (1u << 7)) {
			resp[0] = rd(SD_RESP0 + 12u);
			resp[1] = rd(SD_RESP0 + 8u);
			resp[2] = rd(SD_RESP0 + 4u);
			resp[3] = rd(SD_RESP0);
		} else {
			resp[0] = rd(SD_RESP0);
		}
	}
	if (rint & RI_ERRORS)
		return rint;
	wr(SD_RISR, rint & ~RI_DATA);
	if (busy) {
		t = now();
		while (rd(SD_STAR) & (1u << 9))
			if (!within(t, 1500u))
				return 0x40000000u;
	}
	return 0;
}

static int sd_reset_ctl(void)
{
	u32 t = now();
	wr(SD_GCTL, 7u);
	while (rd(SD_GCTL) & 7u)
		if (!within(t, 20u))
			return -1;
	return 0;
}

#define SD_FAIL(step)  do { R->sd_step = (step); return -1; } while (0)

static int sd_init(void)
{
	u32 r, resp[4], t, pin, v2 = 0;

	for (pin = 0; pin < 6u; pin++) {                      /* PF0-PF5: function 2, pull-up */
		wr(PF_CFG0, (rd(PF_CFG0) & ~(0xFu << (pin * 4u))) | (2u << (pin * 4u)));
		wr(PF_PULL0, (rd(PF_PULL0) & ~(3u << (pin * 2u))) | (1u << (pin * 2u)));
	}
	wr(CCU_BUS_GATE0, rd(CCU_BUS_GATE0) | (1u << 8));
	wr(CCU_BUS_RST0, rd(CCU_BUS_RST0) & ~(1u << 8));
	wait_us(100u);
	wr(CCU_BUS_RST0, rd(CCU_BUS_RST0) | (1u << 8));
	wait_us(100u);
	wr(CCU_SMHC0_CLK, 0x8002000Eu);                       /* OSC24M / 4 / 15 = 400 kHz */
	wait_us(100u);
	if (sd_reset_ctl() < 0)
		SD_FAIL(1);
	wr(SD_GCTL, 0u);
	wr(SD_IMKR, 0u);
	wr(SD_TMOR, 0xFFFFFFFFu);
	wr(SD_BWDR, 0u);
	wr(SD_BKSR, 512u);
	wr(SD_CKCR, (1u << 16) | (1u << 17));
	if (upclk() < 0)
		SD_FAIL(2);
	if (sd_cmd(0u, 0u, CMD_INITSEQ, 0, 0))
		SD_FAIL(3);
	wait_us(2000u);
	r = sd_cmd(8u, 0x1AAu, R_R1, resp, 0);
	if (!r && (resp[0] & 0xFFFu) == 0x1AAu)
		v2 = 1;
	else if (r && !(r & RI_RESPTMO))
		SD_FAIL(4);
	t = now();
	for (;;) {                                            /* ACMD41 until ready, <= 1.5 s */
		if (sd_cmd(55u, 0u, R_R1, resp, 0))
			SD_FAIL(5);
		if (sd_cmd(41u, (v2 ? (1u << 30) : 0u) | 0x00FF8000u, R_R3, resp, 0))
			SD_FAIL(5);
		if (resp[0] & 0x80000000u) {
			sd_ccs = (resp[0] >> 30) & 1u;
			R->sd_ocr = resp[0];
			break;
		}
		if (!within(t, 1500u))
			SD_FAIL(6);
		wait_us(5000u);
	}
	if (sd_cmd(2u, 0u, R_R2, resp, 0))
		SD_FAIL(7);
	if (sd_cmd(3u, 0u, R_R1, resp, 0))
		SD_FAIL(8);
	sd_rca_g = resp[0] >> 16;
	R->sd_rca = sd_rca_g;
	if (sd_cmd(9u, sd_rca_g << 16, R_R2, resp, 0))
		SD_FAIL(9);
	if (sd_cmd(7u, sd_rca_g << 16, R_R1, resp, 1))
		SD_FAIL(10);
	if (sd_cmd(16u, 512u, R_R1, resp, 0))
		SD_FAIL(11);
	wr(SD_CKCR, rd(SD_CKCR) & ~(1u << 16));               /* 12 MHz data clock (stock 0x80500001) */
	if (upclk() < 0)
		SD_FAIL(12);
	wr(CCU_SMHC0_CLK, 0x80500001u);
	wait_us(100u);
	wr(SD_CKCR, rd(SD_CKCR) | (1u << 16) | (1u << 17));
	if (upclk() < 0)
		SD_FAIL(13);
	return 0;
}

/* read n blocks (n <= 2048) with CMD17/CMD18 and PIO from the FIFO; 0 ok */
static int sd_read(u32 lba, u32 n, u32 dst)
{
	u32 resp[4], i, t, words = n * 128u, rint;
	volatile u32 *d = (volatile u32 *)dst;

	wr(SD_GCTL, (1u << 31) | 2u);
	t = now();
	while (rd(SD_GCTL) & 2u)
		if (!within(t, 20u))
			return -1;
	wr(SD_BKSR, 512u);
	wr(SD_BYCR, n * 512u);
	if (sd_cmd((n > 1u) ? 18u : 17u, sd_ccs ? lba : lba << 9,
	           R_R1 | CMD_DATA | ((n > 1u) ? CMD_AUTOSTP : 0u), resp, 0))
		goto fail;
	for (i = 0; i < words; i++) {
		t = now();
		while (rd(SD_STAR) & 4u) {                    /* FIFO empty */
			rint = rd(SD_RISR);
			if ((rint & RI_ERRORS) || !within(t, 500u))
				goto fail;
		}
		d[i] = rd(SD_FIFO);
	}
	t = now();
	while (!(rd(SD_RISR) & RI_DATA)) {
		if ((rd(SD_RISR) & RI_ERRORS) || !within(t, 1000u))
			goto fail;
	}
	if (n > 1u) {
		t = now();
		while (!(rd(SD_RISR) & RI_AUTO)) {
			if ((rd(SD_RISR) & RI_ERRORS) || !within(t, 500u))
				goto fail;
		}
	}
	wr(SD_RISR, 0xFFFFFFFFu);
	return 0;
fail:
	R->sd_rint = rd(SD_RISR);
	return -1;
}

/* CRC32 (zlib polynomial) with a 16-entry nibble table: the bitwise version took ~1 s for a 200 KB payload with the caches off */
static const u32 crc_nib[16] = { 0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu, 0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu, 0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu, 0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu };

static u32 crc32(const volatile u8 *p, u32 n, u32 crc)
{
	u32 i;
	crc = ~crc;
	for (i = 0; i < n; i++) {
		crc ^= p[i];
		crc = (crc >> 4) ^ crc_nib[crc & 15u];
		crc = (crc >> 4) ^ crc_nib[crc & 15u];
	}
	return ~crc;
}

/* app header, 512 bytes at LBA 64 (see fw/spl/README.md) */
struct app_hdr {
	char magic[8];            /* "ET15APP1" */
	u32 hdr_version;          /* 1 */
	u32 load, entry, length;  /* 0x0C .. */
	u32 crc;                  /* CRC32 of the payload (zlib polynomial, init 0, final xor as zlib.crc32) */
	u32 hdr_crc;              /* 0x1C: CRC32 of bytes 0x00..0x1B and 0x20..0x3F */
	char build[32];           /* 0x20 */
};

static void fail(u32 stage, u32 err)
{
	R->spl_stage = stage;
	R->spl_error = err;
}

u32 spl_main(u32 e_sp, u32 e_lr)
{
	struct dram_para para = {
		.base = DRAM_BASE_ADDR, .size = 0u, .clk = 156u, .access_mode = 1u, .cs_num = 1u, .ddr8_remap = 0u,
		.sdr_ddr = 1u, .bwidth = 16u, .col_width = 10u, .row_width = 13u, .bank_size = 4u, .cas = 3u,
	};
	u32 i, ok, t, t_ctrl, t_intv;
	u32 buf[128];
	volatile struct app_hdr *h = (volatile struct app_hdr *)buf;

	for (i = 0; i < 0x880u / 4u; i++)
		((volatile u32 *)RES_ADDR)[i] = 0;
	R->magic = 0x31424453u;                               /* "SDB1": sdboot-compatible block */
	R->version = 2;
	R->status = 0xAAu;
	R->e_sp = e_sp;
	R->e_lr = e_lr;
	R->spl_magic = 0x314C5053u;                           /* "SPL1" */
	R->r_pll_cpu = rd(CCU_PLL_CPU);
	R->r_cpu_cfg = rd(CCU_CPU_CFG);
	R->r_ahb_apb = rd(CCU_AHB_APB);
	R->spl_stage = ST_ENTRY;

	/* 1. DRAM + clocks: stage A, in stage A's order (stock boot0: DRAM first, then the clock raise) */
	ok = stock_dram_init(&para);
	R->dram_mb = para.size;
	R->spl_stage = ST_DRAM;
	if (ok) {
		wr(0x80080000u, 0xCAFEBABEu);
		wr(0x80080004u, 0x55AA1234u);
		if (rd(0x80080000u) != 0xCAFEBABEu || rd(0x80080004u) != 0x55AA1234u)
			ok = 0u;
	}
	stock_clock_init_408m();
	R->spl_stage = ST_CLK;
	R->flags |= F_CLK_RAISED;
	R->p_pll_cpu = rd(CCU_PLL_CPU);
	R->p_pll_periph = rd(CCU_PLL_PERIPH);
	R->p_cpu_cfg = rd(CCU_CPU_CFG);
	R->p_ahb_apb = rd(CCU_AHB_APB);
	R->cpu_hz = 408000000u;
	R->ahb_hz = 204000000u;
	R->apb_hz = 102000000u;
	R->divisor = 55u;
	if (!ok) {
		fail(ST_DRAM, E_DRAM);
		return 0;
	}

	t_ctrl = rd(TMR2_CTRL);
	t_intv = rd(TMR2_INTV);
	if (!timer_up()) {
		fail(ST_CLK, E_TIMER);
		return 0;
	}

	/* 2/3. UART + stock handshake */
	uart_up();
	R->spl_stage = ST_UART;
	at32_handshake();
	R->t_hs_us = now() / 24u;
	R->spl_stage = ST_HS;

	/* 4. FEL-escape key: any key frame with the OK bit during the handshake or the next 300 ms */
	t = now();
	while (now() - t < KEY_LISTEN_MS * 24000u)
		rx_poll();
	R->spl_stage = ST_KEYS;
	R->spl_fel_key = C.fel_key;
	if (C.fel_key) {
		fail(ST_KEYS, E_FEL_KEY);
		goto to_fel;
	}

	/* 5. SD card, header */
	R->spl_stage = ST_SD;
	if (sd_init() < 0) {
		fail(ST_SD, E_SD_INIT);
		goto to_fel;
	}
	R->spl_stage = ST_HDR;
	if (sd_read(APP_LBA, 1u, (u32)buf) < 0) {
		fail(ST_HDR, E_HDR_READ);
		goto to_fel;
	}
	{
		static const char magic[8] = "ET15APP1";
		for (i = 0; i < 8u; i++)
			if (h->magic[i] != magic[i]) {
				fail(ST_HDR, E_MAGIC);
				goto to_fel;
			}
	}
	{
		u32 c = crc32((const volatile u8 *)buf, 0x1Cu, 0u);
		c = crc32((const volatile u8 *)buf + 0x20u, 0x20u, c);
		if (c != h->hdr_crc || h->hdr_version != 1u) {
			fail(ST_HDR, E_HDR_CRC);
			goto to_fel;
		}
	}
	{
		u32 load = h->load, entry = h->entry, len = h->length, blocks = (len + 511u) >> 9;
		R->app_load = load;
		R->app_entry = entry;
		R->app_len = len;
		R->crc_hdr = h->crc;
		if (len == 0u || blocks > APP_MAX_BLOCKS || (load & 3u) || load < APP_LOAD_MIN ||
		    load + len > APP_LOAD_MAX || entry < load || entry >= load + len || (entry & 3u)) {
			fail(ST_HDR, E_RANGE);
			goto to_fel;
		}
		/* 6. payload */
		R->spl_stage = ST_PAYLOAD;
		if (sd_read(APP_LBA + 1u, blocks, load) < 0) {
			fail(ST_PAYLOAD, E_PAYLOAD);
			goto to_fel;
		}
		R->spl_stage = ST_CRC;
		R->crc_calc = crc32((const volatile u8 *)load, len, 0u);
		if (R->crc_calc != h->crc) {
			fail(ST_CRC, E_CRC);
			goto to_fel;
		}
		R->spl_stage = ST_JUMP;
		R->spl_error = E_OK;
		R->status = 1u;
		R->t_jump_us = now() / 24u;
		R->t_total = now();
		/* hand the timer back as found; the app starts its own */
		wr(TMR2_CTRL, 0u);
		wr(TMR2_INTV, t_intv);
		wr(TMR2_CTRL, t_ctrl & ~1u);
		((void (*)(void))entry)();
		for (;;)
			;
	}

to_fel:
	R->status = 2u;
	R->t_total = now();
	if (!C.fel_key) {                                     /* R2: a normal user never sits in FEL with the power latched (0x21(01) went out in the handshake):
	                                                       * the camera switches itself off like the OS does; FEL stays for the OK key (a developer) */
		static const u8 zero1[1] = { 0 };
		for (i = 0; i < 3u; i++) {
			tx_frame(0x21u, zero1, 1);
			delay_ms(20);
		}
		delay_ms(300);
		for (;;)
			;
	}
	wr(TMR2_CTRL, 0u);
	wr(TMR2_INTV, t_intv);
	wr(TMR2_CTRL, t_ctrl & ~1u);
	return 0;
}
