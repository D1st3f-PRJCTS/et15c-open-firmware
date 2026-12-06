/* mon.h - internal helpers for the ET15C FEL debug monitor (registers, timer, log).
 *
 * Register semantics used here and where they were checked:
 *  - PIO bank n at 0x01C20800 + n*0x24: CFG0..3 +0x00..0x0C (4 bit/pin), DATA +0x10,
 *    DRV0/1 +0x14/0x18 (2 bit/pin), PULL0/1 +0x1C/0x20 (2 bit/pin, 1 = up, 2 = down).
 *    Linux drivers/pinctrl/sunxi/pinctrl-sunxi.h (BANK_MEM_SIZE 0x24, DATA_REGS_OFFSET 0x10,
 *    DLEVEL_REGS_OFFSET 0x14, PULL_REGS_OFFSET 0x1c), xboot mach-f1c100s/driver/gpio-f1c100s.c
 *    (GPIO_PUL0 = 0x1c, pull up = 1, down = 2).
 *  - PE11 func 3 = i2c0 SCK, PE12 func 3 = i2c0 SDA; PD12/PD0 func 3 are the *other* i2c0
 *    SCK/SDA pins; PE0/PE1 func 5 = uart0 RX/TX. Linux pinctrl-suniv-f1c100s.c.
 *  - CCU 0x068 (BUS_CLK_GATING2): bit16 i2c0, bit20 uart0; 0x2D0 (BUS_SOFT_RST2): same bits,
 *    1 = reset de-asserted. Linux drivers/clk/sunxi-ng/ccu-suniv-f1c100s.c.
 *  - Timer2 at 0x01C20C30/34/38 (CTRL/INTV/CUR), CTRL bit0 enable, bit1 reload,
 *    bits3:2 = 1 -> OSC24M; CUR counts down at 24 MHz. Same layout as fw/src/timer.c and
 *    Linux drivers/clocksource/timer-sun4i.c (TIMER_CTL_REG(2) = 0x30 ...).
 */
#ifndef ET15C_MON_H
#define ET15C_MON_H

#include <stdint.h>
#include "dbg.h"

typedef uint32_t u32;
typedef uint16_t u16;
typedef uint8_t u8;
typedef int32_t s32;

#define rd(a)      (*(volatile u32 *)(uintptr_t)(a))
#define wr(a, v)   (*(volatile u32 *)(uintptr_t)(a) = (u32)(v))

/* CCU */
#define CCU_BASE        0x01C20000u
#define CCU_PLL_CPU     (CCU_BASE + 0x000u)
#define CCU_PLL_PERIPH  (CCU_BASE + 0x028u)
#define CCU_CPU_CFG     (CCU_BASE + 0x050u)
#define CCU_AHB_APB     (CCU_BASE + 0x054u)
#define CCU_BUS_GATE2   (CCU_BASE + 0x068u)
#define CCU_BUS_RST2    (CCU_BASE + 0x2D0u)
#define GATE2_TWI0      (1u << 16)
#define GATE2_UART0     (1u << 20)

/* PIO */
#define PIO_BASE        0x01C20800u
#define PORT_A          0u
#define PORT_D          3u
#define PORT_E          4u
#define PORT_F          5u
#define PORT_REG(p)     (PIO_BASE + (p) * 0x24u)
#define PE_CFG0         (PORT_REG(PORT_E) + 0x00u)
#define PE_CFG1         (PORT_REG(PORT_E) + 0x04u)
#define PE_DAT          (PORT_REG(PORT_E) + 0x10u)
#define PE_PULL0        (PORT_REG(PORT_E) + 0x1Cu)

/* Timer2 (24 MHz down counter) */
#define TMR2_CTRL       0x01C20C30u
#define TMR2_INTV       0x01C20C34u
#define TMR2_CUR        0x01C20C38u

/* UART0 (DW 16550) */
#define UART0_BASE      0x01C25000u
#define U_RBR_THR_DLL   0x00u
#define U_IER_DLH       0x04u
#define U_IIR_FCR       0x08u
#define U_LCR           0x0Cu
#define U_MCR           0x10u
#define U_LSR           0x14u
#define U_USR           0x7Cu

/* TWI0 (Allwinner mv64xxx-derivative, Linux i2c-mv64xxx.c mv64xxx_i2c_regs_sun4i) */
#define TWI0_BASE       0x01C27000u
#define TWI_ADDR        (TWI0_BASE + 0x00u)
#define TWI_XADDR       (TWI0_BASE + 0x04u)
#define TWI_DATA        (TWI0_BASE + 0x08u)
#define TWI_CNTR        (TWI0_BASE + 0x0Cu)
#define TWI_STAT        (TWI0_BASE + 0x10u)
#define TWI_CCR         (TWI0_BASE + 0x14u)
#define TWI_SRST        (TWI0_BASE + 0x18u)
#define TWI_EFR         (TWI0_BASE + 0x1Cu)
#define TWI_LCR         (TWI0_BASE + 0x20u)

#define TICKS_PER_US    24u

/* ---- pins (port/pin packed as (port << 5) | pin) ---- */
#define PIN(port, pin)  ((u8)(((port) << 5) | (pin)))
#define PIN_PORT(p)     ((u32)(p) >> 5)
#define PIN_NUM(p)      ((u32)(p) & 31u)

void pio_cfg(u32 port, u32 pin, u32 func);
void pio_pull(u32 port, u32 pin, u32 pull);
void pio_out(u32 port, u32 pin, u32 val);
u32  pio_in(u32 port, u32 pin);
u32  pio_get_cfg(u32 port, u32 pin);
u32  pio_get_pull(u32 port, u32 pin);
u32  pio_get_dat(u32 port, u32 pin);

/* ---- time ---- */
u32  t_now(void);                      /* ticks (24 MHz) since entry, wraps after 178 s */
u32  t_us(void);                       /* microseconds since entry */
void udelay(u32 us);
void mdelay(u32 ms);
void wait_until(u32 t_start, u32 ticks);  /* busy-wait until t_now() - t_start >= ticks */
int  budget_left_ms(u32 need_ms);      /* 1 if need_ms more milliseconds fit in the budget */

/* ---- log ---- */
void *log_rec(u32 type, u32 len);      /* reserve a record, returns payload ptr or 0 if full */
void log_info(u32 key, u32 val);
void log_event(u32 ev, u32 val);
void log_err(u32 code, u32 a, u32 b);
void log_regblk(u32 base, u32 count);

/* ---- clocks (computed from CCU registers, same maths as fw/src/clk.c) ---- */
u32 clk_cpu_hz(void);
u32 clk_apb_hz(void);
u32 udiv(u32 n, u32 d);

/* ---- ops ---- */
s32 op_snapshot(const struct dbg_op *op);
s32 op_at32(const struct dbg_op *op, const struct dbg_params *p);
s32 op_lines(const struct dbg_op *op, const struct dbg_params *p);
s32 op_watch(const struct dbg_op *op);
s32 op_pinset(const struct dbg_op *op, const struct dbg_params *p);

/* ---- AT32 link (dbg_at32.c) ---- */
extern s32 a32_status, a32_reason;     /* last 0x02 status byte / 0x23 reason, -1 = none */
extern u32 a32_key;                    /* last 0x01 key code (u16), 0 = none */
extern u32 watch_edges[13];
u32  a32_begin(u32 div);
void a32_poll(void);
void a32_listen(u32 ms);
void a32_send(u8 cmd, const u8 *data, u32 len);
int  a32_query(u8 cmd, const u8 *data, u32 len, u32 timeout_ms, u32 tries);
int  a32_wait23(u32 ms);
void a32_pe4(u32 level, u32 pull);
void a32_launch(u32 gap_ms, u32 pulse_us, u32 pull);

/* ---- I2C helpers for OP_UNPLUG (dbg_i2c.c) ---- */
extern u32 twr_attempts, twr_ack_attempt, twr_last_start, twr_last_addr;
int  i2c_sensor_id(u8 *out, u32 max);  /* 74/20 R over hardware TWI; returns n or < 0 */

/* ---- progress hook: no-op in the FEL build, LCD drawing in the standalone build ---- */
void mon_progress(u32 what, u32 a, u32 b);
#define PROG_UNPLUG_WAIT  1u   /* a = seconds left, b = S (or 0xFFFF) */
#define PROG_LAUNCH       2u
#define PROG_TIMELINE     3u   /* a = ms since launch, b = PE_DAT */
#define PROG_TWI_TRY      4u   /* a = attempt, b = start << 8 | addr status */
#define PROG_DONE         5u

/* R_UNPLUG payload (OP_UNPLUG summary; also handed to mon_progress(PROG_DONE, &sum)) */
struct unplug_sum {
	u32 flags;          /* bit0 trigger seen, bit1 trigger timeout, bit2 launched, bit3 ACK,
	                     * bit4 ID read OK */
	u32 trigger;        /* 1 S&0x20 cleared, 2 Power key, 3 timeout, 0 none (UF_NO_WAIT) */
	s32 s_first, s_last, r_first, r_last;
	u32 t_trigger_ms, t_launch_ms, t_ack_ms;   /* ack: ms after launch, 0xFFFFFFFF = none */
	u32 attempts, last_start, last_addr;
	u32 lines_end;      /* PE_DAT at the end of the timeline (pins were GPIO inputs) */
	u32 pe5_edges;
	s32 id_len;         /* sensor reply length, or negative failing step */
	u8 id[48];          /* reply data bytes (ID string) */
};
_Static_assert(sizeof(struct unplug_sum) == 108, "R_UNPLUG layout");

void budget_extend_ms(u32 ms);
int  mon_begin(u32 entry_cpsr, u32 entry_sp, u32 entry_lr, u32 seq, u32 log_max);
s32  mon_run_op(u32 idx, const struct dbg_op *op, const struct dbg_params *p);
void mon_set_status(u32 st);         /* OP_UNPLUG only: up to 170 s (Timer2 wraps at 178 s) */
s32 op_unplug(const struct dbg_op *op, const struct dbg_params *p);

/* ---- timeline (dbg_pins.c) ---- */
void tl_mark(u32 tag);                 /* R_TL record: PE regs + TWI LCR right now          */
void tl_auto(u32 on, u32 mask);        /* record PE_DAT changes inside every wait loop      */
void tl_poll(void);                    /* called from wait loops                            */
void tl_flush(void);
s32 op_twi(const struct dbg_op *op, const struct dbg_params *p);
s32 op_bb(const struct dbg_op *op, const struct dbg_params *p);
s32 op_twi_retry(const struct dbg_op *op, const struct dbg_params *p);
s32 op_spiframe(const struct dbg_op *op);
s32 op_sensorinit(const struct dbg_op *op);

/* op result codes (negative = error) */
#define RES_OK          0
#define RES_BAD_ARGS   (-1)
#define RES_BUDGET     (-2)
#define RES_LOG_FULL   (-3)
#define RES_FAIL       (-4)

/* event ids for R_EVENT (decoded by dbg.py) */
#define EV_PE4_SET        0x01u  /* val = level driven (0/1) */
#define EV_PE4_MODE       0x02u
#define EV_AT32_STEP      0x03u  /* val = step id (cmd byte or 0x100 flush) */
#define EV_AT32_TIMEOUT   0x04u  /* val = cmd that got no reply within timeout */
#define EV_UART_DIV       0x05u
#define EV_BUDGET_STOP    0x06u
#define EV_TX_STUCK       0x07u
#define EV_BB_RECOVER     0x10u  /* val = (sda_before << 8) | sda_after */
#define EV_DELAY          0x20u
#define EV_UNPLUG         0x30u  /* val = trigger: 1 S&0x20 cleared, 2 Power key, 3 timeout */

/* timeline mark tags for R_TL (decoded by dbg.py) */
#define TL_OP_BEGIN       0x0100u  /* | op index */
#define TL_OP_END         0x0200u  /* | op index */
#define TL_AT32_BEFORE    0x0300u  /* | cmd (0x100 = flush) */
#define TL_AT32_AFTER     0x0400u  /* | cmd */
#define TL_PE4            0x0500u  /* | level */
#define TL_PINSET         0x0600u  /* | entry index */
#define TL_TWI            0x0700u  /* | twi step */
#define TL_UNPLUG         0x0800u  /* | sample index (100 ms apart after launch) */

/* info keys for R_INFO */
#define INFO_CPU_HZ   1u
#define INFO_APB_HZ   2u
#define INFO_TWI_HZ   3u
#define INFO_TWI_CCR  4u
#define INFO_BB_HALF  5u

/* get a pointer into the parameter data area, or 0 if out of range */
const u8 *pdata(const struct dbg_params *p, u32 off, u32 len);

#endif
