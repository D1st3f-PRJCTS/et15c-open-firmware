/* sdw.h - parameter / status blocks of the FEL SD writer (out/sdw.bin). Mirrored in sdw.py. */
#ifndef ET15C_SDW_H
#define ET15C_SDW_H

#define SDW_CODE_BASE    0x80100000u
#define SDW_STACK_TOP    0x801A0000u
#define SDW_PARAM_ADDR   0x80140000u
#define SDW_STATUS_ADDR  0x80141000u
#define SDW_BUF_A        0x80200000u     /* default: read destination / write source */
#define SDW_BUF_B        0x80300000u     /* default: write read-back */
#define SDW_MAX_BLOCKS   2048u           /* 1 MiB per exe */
#define SDW_BUDGET_DEF   6000u
#define SDW_BUDGET_MAX   7500u

#define SDW_PARAM_MAGIC  0x50574453u     /* "SDWP" */
#define SDW_STATUS_MAGIC 0x53574453u     /* "SDWS" */
#define SDW_WRITE_CONFIRM 0xA5C3E1F0u
#define SDW_VERSION      1u

enum { SDW_OP_INFO = 0, SDW_OP_READ = 1, SDW_OP_WRITE = 2 };
#define SDW_F_SLOW       1u              /* stay at 400 kHz for the data phase */

struct sdw_params {                      /* at SDW_PARAM_ADDR */
	unsigned int magic, op, lba, nblocks, buf_a, buf_b, budget_ms, flags, confirm;
};

/* stages: index into sdw_status.step[]; value 0 = ok, 0xFFFFFFFF = not run, else err | rint << 8 */
enum {
	ST_TIMER, ST_PINS, ST_RESET, ST_CLK400, ST_UPCLK, ST_CMD0, ST_CMD8, ST_ACMD41, ST_CMD2, ST_CMD3,
	ST_CMD9, ST_CMD7, ST_CMD16, ST_CLKUP, ST_OP, ST_DATA, ST_PROG, ST_READBACK, ST_COMPARE,
	ST_COUNT
};
enum { E_TIMEOUT = 1, E_RINT = 2, E_BUSY = 3, E_RESET = 4, E_BUDGET = 5, E_DATA = 6, E_BAD = 7,
       E_CARD = 8, E_PARAMS = 9 };

struct sdw_status {                      /* at SDW_STATUS_ADDR */
	unsigned int magic, version;
	unsigned int result;                 /* 0 = OK, else (stage << 24) | error type */
	unsigned int stage;                  /* last stage started */
	unsigned int op, lba, nblocks;
	unsigned int elapsed_us;
	unsigned int ocr, rca, ccs;
	unsigned int cid[4];                 /* CID[127:96] first */
	unsigned int csd[4];
	unsigned int cap_blocks;             /* 512-byte blocks */
	unsigned int mismatches, first_mismatch;   /* word count / byte offset (compare) */
	unsigned int blocks_done;
	unsigned int last_rint, last_star, last_resp0;
	unsigned int done_magic;             /* SDW_STATUS_MAGIC written last: image ran to the end */
	unsigned int step[24];
	unsigned int cmdlog[16][4];          /* ring: cmd | flags << 8, arg, resp0, rint */
	unsigned int cmdlog_n;
};

#endif
