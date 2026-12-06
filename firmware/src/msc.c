#include "msc.h"

#define IOBUF_BLOCKS 8u                                       /* disk transfers are done in chunks of up to 4 KB */

enum { ST_CMD, ST_DIN, ST_DOUT, ST_CSW, ST_WAIT_CLEAR, ST_DEAD };

static const struct msc_disk *dk;
static const struct msc_hw *hw;
static struct msc_stats stats;

static uint32_t st_state;
static int configured, ejected_flag, prevent, online = 1, ua_pending;
static uint32_t cur_maxp = 64u;
static uint8_t cfg_value;

/* current command */
static uint32_t c_tag, c_hlen, c_status, c_residue;
static uint32_t c_dir;                                        /* 1 = data to the host, 2 = data from the host, 0 none */
static uint32_t c_lba, c_blocks_left, c_bytes_left;           /* disk-backed data phase */
static uint8_t c_rsp[64];                                     /* small responses (INQUIRY ...) */
static uint32_t c_rsp_len, c_rsp_off, c_from_disk;
static uint32_t iobuf_w[IOBUF_BLOCKS * MSC_BLOCK / 4u];                  /* 4-byte aligned: the SD driver reads words */
#define iobuf ((uint8_t *)iobuf_w)
static uint32_t io_have, io_off;                              /* bytes valid in iobuf / consumed (IN) or filled (OUT) */
static uint32_t halted_in, halted_out, stall_wait_in, stall_wait_out;
static uint8_t csw[13];

/* SCSI sense */
static uint8_t sk, asc, ascq;

/* ---------------------------------------------------------------- descriptors */
static const uint8_t dev_desc[18] = {
	18, 1, 0x00, 0x02, 0, 0, 0, 64, 0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 1, 2, 3, 1,   /* VID 1209 PID 0001 (pid.codes test) */
};

static uint8_t cfg_desc[32];

static void build_cfg(uint8_t *d, uint32_t maxp, uint8_t type)
{
	static const uint8_t t[32] = {
		9, 2, 32, 0, 1, 1, 0, 0x80, 50,                       /* configuration: bus powered 100 mA */
		9, 4, 0, 0, 2, 8, 6, 0x50, 0,                         /* interface: mass storage, SCSI transparent, bulk-only */
		7, 5, 0x81, 2, 0, 0, 0,                               /* bulk IN  1 */
		7, 5, 0x01, 2, 0, 0, 0,                               /* bulk OUT 1 */
	};
	uint32_t i;

	for (i = 0u; i < 32u; i++)
		d[i] = t[i];
	d[1] = type;
	d[22] = (uint8_t)maxp;
	d[23] = (uint8_t)(maxp >> 8);
	d[29] = (uint8_t)maxp;
	d[30] = (uint8_t)(maxp >> 8);
}

static const uint8_t qual_desc[10] = { 10, 6, 0x00, 0x02, 0, 0, 0, 64, 1, 0 };

static uint8_t str_buf[40];

static const uint8_t *string_desc(uint32_t idx, uint32_t *len)
{
	static const char *const s[4] = { 0, "ET15C", "ET15C SD card", "ET15C0000001" };
	uint32_t n = 0u, i;

	if (idx == 0u) {
		str_buf[0] = 4; str_buf[1] = 3; str_buf[2] = 0x09; str_buf[3] = 0x04;
		*len = 4u;
		return str_buf;
	}
	if (idx > 3u)
		return 0;
	for (i = 0u; s[idx][i] && n < 18u; i++) {
		str_buf[2u + 2u * i] = (uint8_t)s[idx][i];
		str_buf[3u + 2u * i] = 0u;
		n++;
	}
	str_buf[0] = (uint8_t)(2u + 2u * n);
	str_buf[1] = 3u;
	*len = 2u + 2u * n;
	return str_buf;
}

/* ---------------------------------------------------------------- init / reset */
static void sense(uint8_t k, uint8_t a, uint8_t aq)
{
	sk = k;
	asc = a;
	ascq = aq;
}

static void reset_bot(void)
{
	st_state = ST_CMD;
	halted_in = halted_out = 0u;
	stall_wait_in = stall_wait_out = 0u;
	if (hw) {
		hw->stall(1, 0);
		hw->stall(0, 0);
	}
	io_have = io_off = 0u;
	sense(0, 0, 0);
}

void msc_init(const struct msc_disk *d, const struct msc_hw *h)
{
	uint32_t i;

	dk = d;
	hw = h;
	for (i = 0u; i < sizeof(stats); i++)
		((uint8_t *)&stats)[i] = 0u;
	configured = 0;
	ejected_flag = 0;
	prevent = 0;
	online = 1;
	ua_pending = 0;
	cur_maxp = h->maxp;
	reset_bot();
}

void msc_bus_reset(void)
{
	configured = 0;
	cfg_value = 0u;
	reset_bot();
}

void msc_set_maxp(uint32_t maxp)
{
	cur_maxp = maxp;
}

void msc_set_online(int on)
{
	if (on && !online)
		ua_pending = 1;
	if (on)
		ejected_flag = 0;
	online = on != 0;
}

int msc_configured(void)
{
	return configured;
}

int msc_ejected(void)
{
	return ejected_flag;
}

const struct msc_stats *msc_get_stats(void)
{
	return &stats;
}

/* ---------------------------------------------------------------- control requests */
static uint8_t ctl_buf[64];

int msc_setup(const uint8_t s[8], const uint8_t **data, uint32_t *len, int *addr)
{
	uint8_t type = s[0], req = s[1];
	uint32_t val = (uint32_t)s[2] | ((uint32_t)s[3] << 8), idx = (uint32_t)s[4] | ((uint32_t)s[5] << 8);
	uint32_t wlen = (uint32_t)s[6] | ((uint32_t)s[7] << 8), n = 0u;
	const uint8_t *p = 0;

	*addr = -1;
	*len = 0u;
	if ((type & 0x60u) == 0x00u) {                                    /* standard */
		switch (req) {
		case 6u: {                                                    /* GET_DESCRIPTOR */
			uint32_t t = val >> 8, i = val & 0xFFu;

			if (!(type & 0x80u))
				return -1;
			if (t == 1u) {
				p = dev_desc; n = 18u;
			} else if (t == 2u) {
				build_cfg(cfg_desc, cur_maxp, 2u); p = cfg_desc; n = 32u;
			} else if (t == 7u) {                                     /* other-speed configuration */
				build_cfg(cfg_desc, cur_maxp == 512u ? 64u : 512u, 7u); p = cfg_desc; n = 32u;
			} else if (t == 6u) {
				p = qual_desc; n = 10u;
			} else if (t == 3u) {
				p = string_desc(i, &n);
				if (!p)
					return -1;
			} else {
				return -1;
			}
			*data = p;
			*len = n < wlen ? n : wlen;
			return 1;
		}
		case 5u:                                                      /* SET_ADDRESS */
			*addr = (int)(val & 0x7Fu);
			return 0;
		case 9u:                                                      /* SET_CONFIGURATION */
			if ((val & 0xFFu) > 1u)
				return -1;
			cfg_value = (uint8_t)val;
			configured = (val & 0xFFu) == 1u;
			if (configured)
				reset_bot();                                          /* clears halts, back to the command phase */
			return 0;
		case 8u:                                                      /* GET_CONFIGURATION */
			ctl_buf[0] = cfg_value;
			*data = ctl_buf;
			*len = wlen < 1u ? wlen : 1u;
			return 1;
		case 0u:                                                      /* GET_STATUS */
			ctl_buf[0] = 0u;
			ctl_buf[1] = 0u;
			if ((type & 0x1Fu) == 2u) {                               /* endpoint: halt bit */
				if ((idx & 0x7Fu) == 1u)
					ctl_buf[0] = (idx & 0x80u) ? (uint8_t)halted_in : (uint8_t)halted_out;
				else if ((idx & 0x7Fu) != 0u)
					return -1;
			} else if ((type & 0x1Fu) == 0u) {
				ctl_buf[0] = 0u;                                      /* bus powered, no remote wakeup */
			}
			*data = ctl_buf;
			*len = wlen < 2u ? wlen : 2u;
			return 1;
		case 1u:                                                      /* CLEAR_FEATURE */
		case 3u:                                                      /* SET_FEATURE */
			if ((type & 0x1Fu) == 2u && val == 0u && (idx & 0x7Fu) == 1u) {      /* ENDPOINT_HALT */
				int in = (idx & 0x80u) != 0u;

				if (req == 1u) {
					if (in) {
						halted_in = 0u; stall_wait_in = 0u; hw->stall(1, 0);
					} else {
						halted_out = 0u; stall_wait_out = 0u; hw->stall(0, 0);
					}
				} else {
					if (in) { halted_in = 1u; hw->stall(1, 1); } else { halted_out = 1u; hw->stall(0, 1); }
				}
				return 0;
			}
			if ((type & 0x1Fu) == 0u || (type & 0x1Fu) == 1u)
				return 0;                                             /* device / interface features: accepted, ignored */
			return -1;
		case 11u:                                                     /* SET_INTERFACE */
			return val == 0u ? 0 : -1;
		case 10u:                                                     /* GET_INTERFACE */
			ctl_buf[0] = 0u;
			*data = ctl_buf;
			*len = wlen < 1u ? wlen : 1u;
			return 1;
		default:
			return -1;
		}
	}
	if ((type & 0x60u) == 0x20u && (type & 0x1Fu) == 1u) {            /* class request to the interface */
		if (req == 0xFEu && (type & 0x80u)) {                         /* GET_MAX_LUN */
			ctl_buf[0] = 0u;
			*data = ctl_buf;
			*len = wlen < 1u ? wlen : 1u;
			return 1;
		}
		if (req == 0xFFu && !(type & 0x80u)) {                        /* Bulk-Only Mass Storage Reset */
			stats.resets++;
			reset_bot();
			return 0;
		}
	}
	return -1;
}

/* ---------------------------------------------------------------- SCSI */
static uint32_t be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static void rsp_clear(uint32_t n)
{
	uint32_t i;

	for (i = 0u; i < sizeof(c_rsp); i++)
		c_rsp[i] = 0u;
	c_rsp_len = n;
}

static void rsp_limit(uint32_t alloc)
{
	if (c_rsp_len > alloc)
		c_rsp_len = alloc;
}

/* fills c_dir / c_rsp / disk transfer fields; returns SCSI status 0 good, 1 check condition */
static uint32_t scsi_exec(const uint8_t *cb, uint32_t cblen)
{
	static const char vendor[8] = { 'E', 'T', '1', '5', 'C', ' ', ' ', ' ' };
	static const char product[16] = { 'S', 'D', ' ', 'c', 'a', 'r', 'd', ' ', 'r', 'e', 'a', 'd', 'e', 'r', ' ', ' ' };
	uint32_t i, op = cb[0];

	(void)cblen;
	if (op != 0x03u && op != 0x12u) {
		if (!online) {
			sense(2, 0x3A, 0);                                        /* NOT READY: medium not present */
			c_dir = 0u;
			return 1u;
		}
		if (ua_pending) {
			ua_pending = 0;
			sense(6, 0x28, 0);                                        /* UNIT ATTENTION: not ready to ready change */
			c_dir = 0u;
			return 1u;
		}
	}
	c_dir = 0u;
	c_from_disk = 0u;
	c_rsp_len = 0u;
	c_rsp_off = 0u;
	switch (op) {
	case 0x00u:                                                       /* TEST UNIT READY */
		sense(0, 0, 0);
		return 0u;
	case 0x03u:                                                       /* REQUEST SENSE */
		rsp_clear(18u);
		c_rsp[0] = 0x70u; c_rsp[2] = sk; c_rsp[7] = 10u; c_rsp[12] = asc; c_rsp[13] = ascq;
		sense(0, 0, 0);
		rsp_limit(cb[4]);
		c_dir = 1u;
		return 0u;
	case 0x12u:                                                       /* INQUIRY */
		if ((cb[1] & 1u) || cb[2]) {
			sense(5, 0x24, 0);                                        /* invalid field in CDB (no VPD pages) */
			return 1u;
		}
		rsp_clear(36u);
		c_rsp[0] = 0x00u; c_rsp[1] = 0x80u; c_rsp[2] = 0x04u; c_rsp[3] = 0x02u; c_rsp[4] = 31u;
		for (i = 0u; i < 8u; i++)
			c_rsp[8u + i] = (uint8_t)vendor[i];
		for (i = 0u; i < 16u; i++)
			c_rsp[16u + i] = (uint8_t)product[i];
		c_rsp[32] = '1'; c_rsp[33] = '.'; c_rsp[34] = '0'; c_rsp[35] = '0';
		rsp_limit(((uint32_t)cb[3] << 8) | cb[4]);
		c_dir = 1u;
		return 0u;
	case 0x1Au:                                                       /* MODE SENSE(6): header only */
		rsp_clear(4u);
		c_rsp[0] = 3u; c_rsp[2] = dk->readonly ? 0x80u : 0u;
		rsp_limit(cb[4]);
		c_dir = 1u;
		return 0u;
	case 0x5Au:                                                       /* MODE SENSE(10) */
		rsp_clear(8u);
		c_rsp[1] = 6u; c_rsp[3] = dk->readonly ? 0x80u : 0u;
		rsp_limit(((uint32_t)cb[7] << 8) | cb[8]);
		c_dir = 1u;
		return 0u;
	case 0x1Eu:                                                       /* PREVENT ALLOW MEDIUM REMOVAL */
		prevent = cb[4] & 1;
		return 0u;
	case 0x1Bu:                                                       /* START STOP UNIT */
		if ((cb[4] & 2u) && !(cb[4] & 1u))                            /* LoEj, !Start = eject */
			ejected_flag = 1;
		return 0u;
	case 0x25u:                                                       /* READ CAPACITY(10) */
		rsp_clear(8u);
		put_be32(c_rsp, dk->blocks ? dk->blocks - 1u : 0u);
		put_be32(c_rsp + 4, MSC_BLOCK);
		c_dir = 1u;
		return 0u;
	case 0x23u:                                                       /* READ FORMAT CAPACITIES */
		rsp_clear(12u);
		c_rsp[3] = 8u;
		put_be32(c_rsp + 4, dk->blocks);
		c_rsp[8] = 2u;                                                /* formatted media */
		c_rsp[9] = 0u; c_rsp[10] = 2u; c_rsp[11] = 0u;                /* 512 bytes */
		rsp_limit(((uint32_t)cb[7] << 8) | cb[8]);
		c_dir = 1u;
		return 0u;
	case 0x28u:                                                       /* READ(10) */
	case 0x2Au: {                                                     /* WRITE(10) */
		uint32_t lba = be32(cb + 2), n = ((uint32_t)cb[7] << 8) | cb[8];

		if (op == 0x2Au && dk->readonly) {
			sense(7, 0x27, 0);                                        /* DATA PROTECT: write protected */
			return 1u;
		}
		if (lba >= dk->blocks || n > dk->blocks - lba) {
			sense(5, 0x21, 0);                                        /* ILLEGAL REQUEST: LBA out of range */
			return 1u;
		}
		if (!n)
			return 0u;
		c_lba = lba;
		c_blocks_left = n;
		c_bytes_left = n * MSC_BLOCK;
		c_from_disk = 1u;
		c_dir = op == 0x28u ? 1u : 2u;
		io_have = io_off = 0u;
		if (op == 0x28u)
			stats.reads++;
		else
			stats.writes++;
		return 0u;
	}
	case 0x2Fu:                                                       /* VERIFY(10) */
	case 0x35u:                                                       /* SYNCHRONIZE CACHE(10) */
		return 0u;
	default:
		stats.unsupported++;
		sense(5, 0x20, 0);                                            /* INVALID COMMAND OPERATION CODE */
		return 1u;
	}
}

/* ---------------------------------------------------------------- bulk-only engine */
static void stall_ep(int in)
{
	stats.stalls++;
	if (in) {
		halted_in = 1u; stall_wait_in = 1u; hw->stall(1, 1);
	} else {
		halted_out = 1u; stall_wait_out = 1u; hw->stall(0, 1);
	}
	st_state = ST_WAIT_CLEAR;
}

static void prepare_csw(uint32_t residue, uint32_t status)
{
	csw[0] = 'U'; csw[1] = 'S'; csw[2] = 'B'; csw[3] = 'S';
	csw[4] = (uint8_t)c_tag; csw[5] = (uint8_t)(c_tag >> 8); csw[6] = (uint8_t)(c_tag >> 16); csw[7] = (uint8_t)(c_tag >> 24);
	csw[8] = (uint8_t)residue; csw[9] = (uint8_t)(residue >> 8); csw[10] = (uint8_t)(residue >> 16); csw[11] = (uint8_t)(residue >> 24);
	csw[12] = (uint8_t)status;
	c_residue = residue;
	c_status = status;
}

static uint32_t host_dir_in;
static uint32_t d_total;                                                  /* bytes the device moves in the data phase */
static uint32_t d_done;
static uint32_t pending_status;                                           /* CSW status once the data phase ended */
static uint32_t pending_stall_in, pending_stall_out;                      /* stall to raise after the data phase */

static void finish_data(uint32_t status)
{
	uint32_t residue = c_hlen > d_done ? c_hlen - d_done : 0u;

	prepare_csw(residue, status);
	if (pending_stall_in || pending_stall_out) {
		int in = pending_stall_in != 0u;

		pending_stall_in = pending_stall_out = 0u;
		stall_ep(in);                                                     /* CSW goes out after CLEAR_FEATURE(HALT) */
		return;
	}
	st_state = ST_CSW;
}

/* M3: the session ends while a data phase is running (user exit with the cable plugged): no further byte may reach the disk. The data
 * phase is cut, the pending sector buffer dropped, the endpoint stalled and the command fails (NOT READY, medium not present). Afterwards
 * the application may mount the card again. */
void msc_abort_data(void)
{
	if (st_state != ST_DIN && st_state != ST_DOUT)
		return;
	stats.errors++;
	sense(2, 0x3A, 0);
	io_have = io_off = 0u;
	if (st_state == ST_DOUT)
		pending_stall_out = 1u;
	else
		pending_stall_in = 1u;
	finish_data(1u);
}

static void cbw_received(const uint8_t *b, int n)
{
	uint32_t sig = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
	uint32_t status;

	stats.cbw++;
	if (n != 31 || sig != 0x43425355u || b[13] != 0u || b[14] == 0u || b[14] > 16u || (b[12] & 0x7Fu)) {
		stats.errors++;                                                   /* not valid / not meaningful: stall both, wait for reset recovery */
		halted_in = halted_out = 1u;
		hw->stall(1, 1);
		hw->stall(0, 1);
		st_state = ST_DEAD;
		return;
	}
	c_tag = (uint32_t)b[4] | ((uint32_t)b[5] << 8) | ((uint32_t)b[6] << 16) | ((uint32_t)b[7] << 24);
	c_hlen = (uint32_t)b[8] | ((uint32_t)b[9] << 8) | ((uint32_t)b[10] << 16) | ((uint32_t)b[11] << 24);
	host_dir_in = (b[12] & 0x80u) != 0u;
	pending_stall_in = pending_stall_out = 0u;
	d_done = 0u;
	status = scsi_exec(b + 15, b[14]);
	if (status != 0u) {                                                   /* CHECK CONDITION: no data, stall the host's data endpoint if it expects some */
		stats.errors++;
		d_total = 0u;
		c_dir = 0u;
		if (c_hlen) {
			if (host_dir_in) pending_stall_in = 1u; else pending_stall_out = 1u;
		}
		finish_data(1u);
		return;
	}
	d_total = c_dir ? (c_from_disk ? c_bytes_left : c_rsp_len) : 0u;
	if (!d_total) {
		if (c_hlen) {                                                     /* the device has no data but the host expects some (case 4 / 9) */
			if (host_dir_in) pending_stall_in = 1u; else pending_stall_out = 1u;
		}
		finish_data(0u);
		return;
	}
	if (!c_hlen) {                                                        /* device wants a data phase, host has none: phase error (case 2 / 3) */
		d_total = 0u;
		finish_data(2u);
		return;
	}
	if ((c_dir == 1u) != (host_dir_in != 0u)) {                           /* direction mismatch (case 8 / 10) */
		if (host_dir_in) pending_stall_in = 1u; else pending_stall_out = 1u;
		d_total = 0u;
		finish_data(2u);
		return;
	}
	pending_status = 0u;
	if (c_dir == 2u && d_total < c_hlen)
		pending_stall_out = 1u;                                           /* host sends more than the device takes (case 11): stall OUT after the data */
	if (d_total > c_hlen) {                                               /* host moves less than the device would (case 7 / 13): phase error */
		d_total = c_hlen;
		pending_status = 2u;
		if (host_dir_in) pending_stall_in = 1u; else pending_stall_out = 1u;
	}
	st_state = c_dir == 1u ? ST_DIN : ST_DOUT;
}

/* next IN packet content; returns bytes put into pkt (0..maxp), sets *more */
static uint32_t next_in_chunk(uint8_t *pkt, uint32_t maxp)
{
	uint32_t left = d_total - d_done, n = left < maxp ? left : maxp, i;

	if (!n)
		return 0u;
	if (c_from_disk) {
		if (io_off >= io_have) {                                          /* refill from the disk */
			uint32_t nb = c_blocks_left < IOBUF_BLOCKS ? c_blocks_left : IOBUF_BLOCKS;

			if (dk->read(c_lba, nb, iobuf)) {
				return 0xFFFFFFFFu;                                       /* disk error */
			}
			c_lba += nb;
			c_blocks_left -= nb;
			stats.blocks_r += nb;
			io_have = nb * MSC_BLOCK;
			io_off = 0u;
		}
		if (n > io_have - io_off)
			n = io_have - io_off;
		for (i = 0u; i < n; i++)
			pkt[i] = iobuf[io_off + i];
		io_off += n;
	} else {
		for (i = 0u; i < n; i++)
			pkt[i] = c_rsp[c_rsp_off + i];
		c_rsp_off += n;
	}
	return n;
}

void msc_poll(void)
{
	uint8_t pkt[512];
	uint32_t i;

	if (!configured || !dk)
		return;
	switch (st_state) {
	case ST_CMD: {
		int n = hw->out_avail();

		if (n < 0)
			return;
		if ((uint32_t)n > sizeof(pkt))
			n = (int)sizeof(pkt);
		hw->out_read(pkt, (uint32_t)n);
		cbw_received(pkt, n);
		break;
	}
	case ST_DIN: {
		uint32_t n;

		if (!hw->in_ready())
			return;
		n = next_in_chunk(pkt, cur_maxp);
		if (n == 0xFFFFFFFFu) {                                           /* disk read failed mid-transfer */
			stats.errors++;
			sense(3, 0x11, 0);                                            /* MEDIUM ERROR: unrecovered read error */
			pending_stall_in = 1u;
			finish_data(1u);
			return;
		}
		hw->in_send(pkt, n);
		d_done += n;
		if (d_done >= d_total) {
			if (n == cur_maxp && d_done < c_hlen) {
				/* an exact multiple of the packet size but the host asked for more: a zero-length packet ends the transfer */
				for (i = 0u; i < 1000000u && !hw->in_ready(); i++)
					;
				hw->in_send(pkt, 0u);
			}
			finish_data(pending_status);
		}
		break;
	}
	case ST_DOUT: {
		int n = hw->out_avail();
		uint32_t left, got, room, short_pkt;

		if (n < 0)
			return;
		if ((uint32_t)n > sizeof(pkt))
			n = (int)sizeof(pkt);
		hw->out_read(pkt, (uint32_t)n);
		got = (uint32_t)n;
		short_pkt = got < cur_maxp;                                       /* a short packet ends the host's data phase */
		left = d_total - d_done;
		if (got > left)
			got = left;
		room = IOBUF_BLOCKS * MSC_BLOCK - io_have;                        /* M4: never past the buffer, whatever the host sends */
		if (got > room)
			got = room;
		for (i = 0u; i < got; i++)
			iobuf[io_have + i] = pkt[i];
		io_have += got;
		d_done += got;
		if (io_have >= IOBUF_BLOCKS * MSC_BLOCK || d_done >= d_total || short_pkt) {
			uint32_t nb = io_have / MSC_BLOCK;                            /* only whole blocks reach the disk */

			if (nb && dk->write(c_lba, nb, iobuf)) {
				stats.errors++;
				sense(3, 0x0C, 0);                                        /* MEDIUM ERROR: write error */
				io_have = 0u;
				pending_stall_out = 1u;
				finish_data(1u);
				return;
			}
			c_lba += nb;
			stats.blocks_w += nb;
			io_have = 0u;
		}
		if (d_done >= d_total) {
			finish_data(pending_status);
		} else if (short_pkt) {                                           /* host stopped early (case 13): phase error, stall bulk OUT */
			stats.errors++;
			pending_stall_out = 1u;
			finish_data(2u);
		}
		break;
	}
	case ST_CSW:
		if (!hw->in_ready())
			return;
		hw->in_send(csw, 13u);
		st_state = ST_CMD;
		break;
	case ST_WAIT_CLEAR:
		if (!stall_wait_in && !stall_wait_out)
			st_state = ST_CSW;
		break;
	default:
		break;
	}
}
