/* dbg.h - ET15C FEL-resident debug monitor: memory map, parameter block and log format.
 *
 * Shared contract between the payload (fw/dbg/dbg_*.c) and the host tool (fw/dbg/dbg.py).
 * dbg.py keeps its own copy of these numbers; tests/emu_dbg.py parses this header and
 * fails if the two disagree.
 *
 * Everything lives in DRAM, so Stage A (out/dram_init.bin) must have run first.
 *   0x80100000 .. 0x8013FFFF  payload code + rodata + bss (DBG_CODE_BASE .. DBG_CODE_LIMIT)
 *   0x80140000 .. 0x80140FFF  parameter block, written by the host before every `exe`
 *   0x80150000 .. 0x8018FFFF  log buffer, read back by the host after `exe` returns
 *   0x80190000 .. 0x8019FFFF  private stack (grows down from DBG_STACK_TOP)
 * Nothing in SRAM (0x0000..0xFFFF) is written except the 40-byte register push on the
 * BROM stack at entry (exactly like Stage A, fw/stage_a/start.S).
 */
#ifndef ET15C_DBG_H
#define ET15C_DBG_H

#define DBG_CODE_BASE    0x80100000u
#define DBG_CODE_LIMIT   0x80140000u
#define DBG_PARAM_ADDR   0x80140000u
#define DBG_PARAM_SIZE   0x00001000u
#define DBG_LOG_ADDR     0x80150000u
#define DBG_LOG_MAX      0x00040000u
#define DBG_STACK_TOP    0x801A0000u

#define DBG_PARAM_MAGIC  0x50474244u   /* "DBGP" */
#define DBG_LOG_MAGIC    0x4C474244u   /* "DBGL" */
#define DBG_IMAGE_MAGIC  0x47424445u   /* "EDBG" at image +4 */
#define DBG_VERSION      1u

#define DBG_MAX_OPS      16u
#define DBG_OP_ARGS      7u
#define DBG_DATA_SIZE    0x400u
#define DBG_BUDGET_DEF   5000u         /* ms */
#define DBG_BUDGET_MAX   8000u         /* ms; sunxi-fel USB_TIMEOUT is 10 s (fel_lib.c) */

/* ---- operations (dbg_op.id) ---- */
#define OP_NOP       0x00u  /* header only: entry CPSR/SP/LR, SCTLR, clocks              */
#define OP_SNAPSHOT  0x01u  /* a0 flags: bit0 force-read gated TWI0/UART0 blocks         */
#define OP_AT32      0x02u  /* see dbg_at32.c                                            */
#define OP_LINES     0x03u  /* see dbg_pins.c                                            */
#define OP_TWI       0x04u  /* see dbg_i2c.c                                             */
#define OP_BB        0x05u  /* see dbg_i2c.c                                             */
#define OP_WATCH     0x06u  /* poll PE pins for edges (PE5 frame sync); see dbg_pins.c   */
#define OP_DELAY     0x07u  /* a0 = ms (bounded by budget)                               */
#define OP_PINSET    0x08u  /* set func/pull/latch of listed PA/PD/PE pins; dbg_pins.c   */
#define OP_TWI_RETRY 0x09u  /* hardware TWI probe every N ms (late retry); dbg_i2c.c    */
#define OP_UNPLUG    0x0Au  /* wait for USB unplug, stock launch, probe; dbg_unplug.c   */
#define OP_SPIFRAME  0x0Bu  /* PE5 strobe -> SPI1 frame read (PIO or NDMA); dbg_spi.c    */
#define OP_SENSORINIT 0x0Cu /* stock 19-step module init over bit-bang I2C; dbg_i2c.c    */

/* ---- log record types ---- */
#define R_OP_BEGIN   0x01u  /* u32 idx, u32 id, u32 a[7]                                 */
#define R_OP_END     0x02u  /* u32 idx, u32 id, s32 result, u32 elapsed_us               */
#define R_REGBLK     0x03u  /* u32 base, u32 count, u32 val[count]                       */
#define R_SKIP       0x04u  /* u32 base, u32 count, u32 reason                           */
#define R_INFO       0x05u  /* u32 key, u32 val                                          */
#define R_UART_TX    0x10u  /* raw bytes of one TX frame                                 */
#define R_UART_RX    0x11u  /* n x { u32 t_us; u8 byte; u8 lsr; u16 0 }                  */
#define R_AT32_FRAME 0x12u  /* u8 h0,h1,cmd,len, u8 sum_ok, u8 0,0,0, u8 data[len]       */
#define R_EVENT      0x13u  /* u32 event, u32 val                                        */
#define R_LINE_STATIC 0x20u /* u8 port,pin,nopull,up,down,orig_cfg,orig_pull,orig_dat    */
#define R_LINE_RISE  0x21u  /* u8 port,pin,pull,low_while_driven; u32 hold_us,
                             * u32 first_high_ticks, u32 n; n x {u32 target_us,
                             * u32 actual_ticks, u32 level}                              */
#define R_TL         0x22u  /* timeline mark: u32 tag, pe_dat, pe_cfg0, pe_cfg1, pe_pull0, lcr
                             * (lcr = 0xFFFFFFFF when TWI0 is gated/in reset)              */
#define R_TLCHG      0x23u  /* timeline changes: n x { u32 t_us, u32 pe_dat }            */
#define R_TWI_STEP   0x30u  /* u32 step,cntr,stat,lcr,ccr,efr,pe_dat,pe_cfg1,wait_ticks,flags */
#define R_TWI_SCAN   0x31u  /* u8 lo,hi,0,0; per addr: u8 stat_after_start, u8 stat_after_addr */
#define R_TWI_TRY    0x32u  /* u32 attempt,t_us,stat_start,stat_addr,lcr_before,lcr_fail,gpio,cntr */
#define R_BB_SCAN    0x40u  /* u8 lo,hi,0,0; per addr 8 bytes, see dbg_i2c.c             */
#define R_XFER       0x41u  /* see dbg_i2c.c                                             */
#define R_WATCH      0x50u  /* see dbg_pins.c                                            */
#define R_UNPLUG     0x70u  /* OP_UNPLUG summary, see dbg_unplug.c                     */
#define R_SPIFRAME   0x72u  /* OP_SPIFRAME result: 24 x u32, hdr rx[32], 4 data samples; dbg_spi.c */
#define R_PINS       0x60u  /* u32 pe_cfg0,pe_cfg1,pe_dat,pe_pull0 (after every op)      */
#define R_ERR        0x7Fu  /* u32 code, u32 a, u32 b                                    */

/* ---- header status ---- */
#define ST_RUNNING     0xAAu
#define ST_OK          1u
#define ST_BAD_PARAMS  2u
#define ST_BUDGET      3u
#define ST_TIMER_DEAD  5u

/* params.flags */
#define PF_TL_AUTO     1u   /* record PE line changes during AT32 / DELAY / NOP ops      */
#define TL_MASK_DEF    ((1u << 4) | (1u << 5) | (1u << 11) | (1u << 12))

/* header.flags */
#define HF_LOG_FULL    1u
#define HF_TIMER_OK    2u

#ifndef __ASSEMBLER__
#include <stdint.h>

struct dbg_op {
	uint32_t id;
	uint32_t a[DBG_OP_ARGS];
};

struct dbg_params {
	uint32_t magic, version, seq, budget_ms;     /* 0x000 */
	uint32_t n_ops, log_max, flags, tl_mask;     /* 0x010 flags: PF_*; tl_mask: PE bits */
	struct dbg_op ops[DBG_MAX_OPS];              /* 0x020 .. 0x220 */
	uint8_t data[DBG_DATA_SIZE];                 /* 0x220 .. 0x620 */
};

struct dbg_log_hdr {
	uint32_t magic, version, seq, status;        /* 0x00 */
	uint32_t used, n_records, ops_done, elapsed_us; /* 0x10 */
	uint32_t entry_cpsr, entry_sp, entry_lr, sctlr; /* 0x20 */
	uint32_t midr, flags, apb_hz, cpu_hz;        /* 0x30 */
};

_Static_assert(sizeof(struct dbg_op) == 32, "op layout");
_Static_assert(__builtin_offsetof(struct dbg_params, data) == 0x220, "param layout");
_Static_assert(sizeof(struct dbg_params) <= DBG_PARAM_SIZE, "param size");
_Static_assert(sizeof(struct dbg_log_hdr) == 0x40, "log header layout");
#endif

#endif
