/* Host-side unit test of src/msc.c (bulk-only transport + SCSI subset + control requests) with a fake endpoint transport
 * and a RAM disk: cc -std=c99 -Wall -Isrc tests/msc_host_test.c src/msc.c -o out/msc_host_test && out/msc_host_test */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "msc.h"

#define BLOCKS 100u
static uint8_t disk[BLOCKS * 512u];
static int fail_read_lba = -1;

/* fake transport */
static uint8_t outq[64][512];
static int outq_len[64], outq_n, outq_r;
static uint8_t inq[4096][512];
static int inq_len[4096], inq_n;
static int halt_in, halt_out, in_ready_toggle;

static int out_avail(void) { return outq_r < outq_n ? outq_len[outq_r] : -1; }
static void out_read(uint8_t *d, uint32_t n) { memcpy(d, outq[outq_r], n); outq_r++; }
static int in_ready(void) { return !halt_in && (!in_ready_toggle || (++in_ready_toggle & 1)); }
static void in_send(const uint8_t *s, uint32_t n) { memcpy(inq[inq_n], s, n); inq_len[inq_n++] = (int)n; }
static void stall(int in, int on) { if (in) halt_in = on; else halt_out = on; }
static struct msc_hw hw = { out_avail, out_read, in_ready, in_send, stall, 512 };

static int d_read(uint32_t lba, uint32_t n, uint8_t *b)
{
	if ((int)lba == fail_read_lba)
		return -1;
	memcpy(b, disk + lba * 512u, n * 512u);
	return 0;
}
static int d_write(uint32_t lba, uint32_t n, const uint8_t *b) { memcpy(disk + lba * 512u, b, n * 512u); return 0; }
static struct msc_disk dsk = { BLOCKS, 0, d_read, d_write };

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

static void reset_q(void) { outq_n = outq_r = inq_n = 0; }
static void push_out(const uint8_t *d, int n) { memcpy(outq[outq_n], d, (size_t)n); outq_len[outq_n++] = n; }
static void run(void) { int i; for (i = 0; i < 100000; i++) msc_poll(); }

static void cbw(uint32_t tag, uint32_t len, int in, const uint8_t *cb, int cbl)
{
	uint8_t b[31] = { 'U', 'S', 'B', 'C' };
	memcpy(b + 4, &tag, 4);
	memcpy(b + 8, &len, 4);
	b[12] = in ? 0x80 : 0;
	b[13] = 0;
	b[14] = (uint8_t)cbl;
	memcpy(b + 15, cb, (size_t)cbl);
	push_out(b, 31);
}

static uint32_t total_in(int from) { uint32_t t = 0; int i; for (i = from; i < inq_n; i++) t += (uint32_t)inq_len[i]; return t; }

static void check_csw(uint32_t tag, uint32_t residue, int status)
{
	const uint8_t *c;
	uint32_t t, r;
	CHECK(inq_n > 0 && inq_len[inq_n - 1] == 13);
	c = inq[inq_n - 1];
	memcpy(&t, c + 4, 4);
	memcpy(&r, c + 8, 4);
	CHECK(memcmp(c, "USBS", 4) == 0 && t == tag && r == residue && c[12] == status);
}

static void clear_halts(void)
{
	uint8_t s[8] = { 0x02, 1, 0, 0, 0x81, 0, 0, 0 }, d;
	const uint8_t *p; uint32_t l; int a;
	CHECK(msc_setup(s, &p, &l, &a) == 0);
	s[4] = 0x01;
	CHECK(msc_setup(s, &p, &l, &a) == 0);
	(void)d;
}

static void test_control(void)
{
	const uint8_t *p; uint32_t l; int a;
	uint8_t get_dev[8] = { 0x80, 6, 0, 1, 0, 0, 18, 0 }, get_cfg[8] = { 0x80, 6, 0, 2, 0, 0, 255, 0 };
	uint8_t get_str[8] = { 0x80, 6, 3, 3, 9, 4, 255, 0 }, set_addr[8] = { 0, 5, 7, 0, 0, 0, 0, 0 };
	uint8_t set_cfg[8] = { 0, 9, 1, 0, 0, 0, 0, 0 }, maxlun[8] = { 0xA1, 0xFE, 0, 0, 0, 0, 1, 0 };
	uint8_t bad[8] = { 0x80, 6, 0, 9, 0, 0, 255, 0 }, other[8] = { 0x80, 6, 0, 7, 0, 0, 255, 0 }, qual[8] = { 0x80, 6, 0, 6, 0, 0, 10, 0 };

	msc_init(&dsk, &hw);
	CHECK(msc_setup(get_dev, &p, &l, &a) == 1 && l == 18 && p[0] == 18 && p[1] == 1 && p[4] == 0 && p[7] == 64);
	CHECK(msc_setup(get_cfg, &p, &l, &a) == 1 && l == 32 && p[2] == 32 && p[14] == 8 && p[15] == 6 && p[16] == 0x50);
	CHECK(p[22] == 0 && p[23] == 2 && p[29] == 0 && p[30] == 2);                /* maxp 512 from the hw table */
	msc_set_maxp(64);
	CHECK(msc_setup(get_cfg, &p, &l, &a) == 1 && p[22] == 64 && p[23] == 0);
	CHECK(msc_setup(other, &p, &l, &a) == 1 && p[1] == 7 && p[22] == 0 && p[23] == 2);
	msc_set_maxp(512);
	CHECK(msc_setup(qual, &p, &l, &a) == 1 && l == 10 && p[1] == 6);
	CHECK(msc_setup(get_str, &p, &l, &a) == 1 && p[1] == 3 && p[0] == 2 + 2 * 12);   /* serial: 12 characters */
	get_str[2] = 0; CHECK(msc_setup(get_str, &p, &l, &a) == 1 && l == 4 && p[2] == 9 && p[3] == 4);
	get_str[2] = 7; CHECK(msc_setup(get_str, &p, &l, &a) == -1);
	CHECK(msc_setup(bad, &p, &l, &a) == -1);
	CHECK(msc_setup(set_addr, &p, &l, &a) == 0 && a == 7);
	CHECK(!msc_configured());
	CHECK(msc_setup(set_cfg, &p, &l, &a) == 0 && msc_configured());
	CHECK(msc_setup(maxlun, &p, &l, &a) == 1 && l == 1 && p[0] == 0);
	printf("  control: device/config/string/qualifier/other-speed descriptors, SET_ADDRESS/CONFIGURATION, GET_MAX_LUN, unknown -> STALL: OK\n");
}

static void test_bot(void)
{
	uint8_t tur[6] = { 0 }, inq_cb[6] = { 0x12, 0, 0, 0, 36, 0 }, rc[10] = { 0x25 }, rs[6] = { 0x03, 0, 0, 0, 18, 0 };
	uint8_t bad_op[6] = { 0xA0 }, rd[10] = { 0x28 }, wr[10] = { 0x2A }, sync[10] = { 0x35 };
	uint8_t pkt[512];
	uint32_t i, last;
	int round;

	for (i = 0; i < sizeof(disk); i++)
		disk[i] = (uint8_t)(i * 7 + (i >> 9));
	msc_init(&dsk, &hw);
	{ uint8_t s[8] = { 0, 9, 1, 0, 0, 0, 0, 0 }; const uint8_t *p; uint32_t l; int a; msc_setup(s, &p, &l, &a); }
	for (round = 0; round < 2; round++) {                    /* round 0: high speed (512), round 1: full speed (64) */
		uint32_t mp = round ? 64u : 512u;
		msc_set_maxp(mp);
		hw.maxp = mp;
		reset_q();
		cbw(1, 0, 0, tur, 6); run();
		check_csw(1, 0, 0);
		/* INQUIRY: exact, Hi > Di (short packet + residue), Hi < Di (phase error + stall) */
		reset_q(); cbw(2, 36, 1, inq_cb, 6); run();
		CHECK(total_in(0) == 36 + 13 && inq[0][0] == 0 && inq[0][1] == 0x80 && memcmp(inq[0] + 8, "ET15C   ", 8) == 0);
		check_csw(2, 0, 0);
		reset_q(); cbw(3, 255, 1, inq_cb, 6); run();
		CHECK(total_in(0) == 36 + 13); check_csw(3, 255 - 36, 0);
		reset_q(); cbw(4, 10, 1, inq_cb, 6); run();
		CHECK(halt_in && inq_n == 1 && total_in(0) == 10);   /* data cut at the host's length, IN stalled, CSW pending */
		clear_halts(); run();
		CHECK(!halt_in); check_csw(4, 0, 2);
		/* READ CAPACITY */
		reset_q(); cbw(5, 8, 1, rc, 10); run();
		CHECK(inq[0][3] == BLOCKS - 1 && inq[0][4] == 0 && inq[0][6] == 2); check_csw(5, 0, 0);
		/* unsupported opcode, then REQUEST SENSE */
		reset_q(); cbw(6, 0, 0, bad_op, 6); run();
		check_csw(6, 0, 1);
		reset_q(); cbw(7, 18, 1, rs, 6); run();
		CHECK(inq[0][0] == 0x70 && inq[0][2] == 5 && inq[0][12] == 0x20); check_csw(7, 0, 0);
		/* READ(10): last sector, multi-sector, ZLP, out of range, no data */
		last = BLOCKS - 1;
		rd[2] = 0; rd[3] = 0; rd[4] = 0; rd[5] = (uint8_t)last; rd[7] = 0; rd[8] = 1;
		reset_q(); cbw(8, 512, 1, rd, 10); run();
		CHECK(total_in(0) == 512 + 13);
		{ uint32_t t = 0; int k; for (k = 0; k < inq_n - 1; k++) { CHECK((uint32_t)inq_len[k] <= mp); memcpy(pkt + t, inq[k], (size_t)inq_len[k]); t += (uint32_t)inq_len[k]; }
		  CHECK(t == 512 && memcmp(pkt, disk + last * 512u, 512) == 0); }
		check_csw(8, 0, 0);
		rd[5] = 10; rd[8] = 20;                                /* 20 sectors from LBA 10 (more than the 8-sector chunk) */
		reset_q(); cbw(9, 20 * 512, 1, rd, 10); run();
		{ uint32_t t = 0; int k; static uint8_t big[20 * 512];
		  for (k = 0; k < inq_n - 1; k++) { memcpy(big + t, inq[k], (size_t)inq_len[k]); t += (uint32_t)inq_len[k]; }
		  CHECK(t == 20 * 512 && memcmp(big, disk + 10 * 512, 20 * 512) == 0); }
		check_csw(9, 0, 0);
		rd[5] = 10; rd[8] = 1;                                 /* Hi > Di with an exact multiple of the packet size: ZLP */
		reset_q(); cbw(10, 1024, 1, rd, 10); run();
		if (mp == 512) CHECK(inq_n == 3 && inq_len[0] == 512 && inq_len[1] == 0);
		check_csw(10, 512, 0);
		rd[5] = (uint8_t)last; rd[8] = 2;                      /* runs past the end */
		reset_q(); cbw(11, 1024, 1, rd, 10); run();
		CHECK(halt_in && inq_n == 0);
		clear_halts(); run();
		check_csw(11, 1024, 1);
		reset_q(); cbw(12, 18, 1, rs, 6); run();
		CHECK(inq[0][2] == 5 && inq[0][12] == 0x21); check_csw(12, 0, 0);
		rd[8] = 0;
		reset_q(); cbw(13, 0, 0, rd, 10); run(); check_csw(13, 0, 0);
		/* WRITE(10): 3 sectors, then out of range with data on the wire */
		wr[2] = 0; wr[3] = 0; wr[4] = 0; wr[5] = 40; wr[7] = 0; wr[8] = 3;
		reset_q(); cbw(14, 3 * 512, 0, wr, 10);
		for (i = 0; i < 3 * 512; i += mp) { memset(pkt, (int)(0xA0 + i / mp), mp); push_out(pkt, (int)mp); }
		run();
		check_csw(14, 0, 0);
		CHECK(disk[40 * 512] == 0xA0 && disk[43 * 512 - 1] == (uint8_t)(0xA0 + (3 * 512 / mp) - 1));
		/* M4: the host ends the data phase early with a short packet: only whole blocks are written, phase error + OUT stall, no buffer overrun */
		{ uint32_t sh = mp / 4u, k;
		  uint8_t before = disk[63 * 512];
		  wr[5] = 60; wr[7] = 0; wr[8] = 8;
		  reset_q(); cbw(46, 8 * 512, 0, wr, 10);
		  for (k = 0; k < 3 * 512; k += mp) { memset(pkt, 0xB0, mp); push_out(pkt, (int)mp); }
		  memset(pkt, 0xC0, sh); push_out(pkt, (int)sh);
		  run();
		  CHECK(halt_out);
		  clear_halts(); run();
		  check_csw(46, 8 * 512 - 3 * 512 - sh, 2);
		  CHECK(disk[60 * 512] == 0xB0 && disk[63 * 512 - 1] == 0xB0 && disk[63 * 512] == before);
		  reset_q(); cbw(47, 0, 0, tur, 6); run(); check_csw(47, 0, 0); }
		wr[5] = (uint8_t)last; wr[8] = 2;
		reset_q(); cbw(15, 1024, 0, wr, 10); run();
		CHECK(halt_out);
		clear_halts(); run();
		check_csw(15, 1024, 1);
		reset_q(); cbw(16, 0, 0, sync, 10); run(); check_csw(16, 0, 0);
		/* disk read error mid-transfer */
		rd[5] = 20; rd[8] = 12; fail_read_lba = 28;
		reset_q(); cbw(17, 12 * 512, 1, rd, 10); run();
		CHECK(halt_in); clear_halts(); run(); check_csw(17, 12 * 512 - 8 * 512, 1);
		fail_read_lba = -1;
		reset_q(); cbw(18, 18, 1, rs, 6); run();
		CHECK(inq[0][2] == 3 && inq[0][12] == 0x11); check_csw(18, 0, 0);
		/* invalid CBW: both endpoints stall until the reset recovery */
		{ uint8_t b[31]; memset(b, 0, 31); memcpy(b, "USBX", 4); reset_q(); push_out(b, 31); run();
		  CHECK(halt_in && halt_out); }
		{ uint8_t rst[8] = { 0x21, 0xFF, 0, 0, 0, 0, 0, 0 }; const uint8_t *p; uint32_t l; int a;
		  CHECK(msc_setup(rst, &p, &l, &a) == 0); CHECK(!halt_in && !halt_out); clear_halts(); }
		reset_q(); cbw(19, 0, 0, tur, 6); run(); check_csw(19, 0, 0);
		/* bus reset in the middle of a transfer: configuration is gone, the engine starts clean */
		rd[5] = 0; rd[8] = 20;
		reset_q(); cbw(20, 20 * 512, 1, rd, 10); msc_poll(); msc_poll();
		msc_bus_reset(); reset_q(); halt_in = halt_out = 0;
		CHECK(!msc_configured());
		{ uint8_t s[8] = { 0, 9, 1, 0, 0, 0, 0, 0 }; const uint8_t *p; uint32_t l; int a; msc_setup(s, &p, &l, &a); }
		cbw(21, 0, 0, tur, 6); run(); check_csw(21, 0, 0);
		if (round == 0)
			in_ready_toggle = 2;                               /* second round: the IN FIFO is only ready every other poll */
	}
	{ /* offline reader: everything but INQUIRY / REQUEST SENSE fails NOT READY; going online raises one unit attention */
	  reset_q(); msc_set_online(0); cbw(40, 0, 0, tur, 6); run(); check_csw(40, 0, 1);
	  reset_q(); cbw(41, 18, 1, rs, 6); run(); CHECK(inq[0][2] == 2 && inq[0][12] == 0x3A); check_csw(41, 0, 0);
	  reset_q(); cbw(42, 36, 1, inq_cb, 6); run(); check_csw(42, 0, 0);
	  msc_set_online(1);
	  reset_q(); cbw(43, 0, 0, tur, 6); run(); check_csw(43, 0, 1);
	  reset_q(); cbw(44, 18, 1, rs, 6); run(); CHECK(inq[0][2] == 6 && inq[0][12] == 0x28); check_csw(44, 0, 0);
	  reset_q(); cbw(45, 0, 0, tur, 6); run(); check_csw(45, 0, 0); }
	{ /* M3: abort in the middle of a WRITE(10): nothing after the abort reaches the disk */
	  uint8_t pk[512]; uint32_t mp = 512u, sum_before; int k;
	  msc_set_online(1); reset_q(); cbw(50, 0, 0, tur, 6); run(); (void)msc_ejected();
	  wr[5] = 80; wr[7] = 0; wr[8] = 8;
	  reset_q(); cbw(51, 8 * 512, 0, wr, 10); msc_poll();
	  for (k = 0; k < 8; k++) { memset(pk, 0xD0 + k, mp); push_out(pk, (int)mp); }
	  for (k = 0; k < 6; k++) msc_poll();                    /* CBW + a few packets (the buffer is flushed at 4096 B or at the end) */
	  sum_before = (uint32_t)disk[80 * 512] + disk[87 * 512 + 511];
	  msc_abort_data();
	  CHECK(halt_out);
	  outq_n = outq_r = 0;                                   /* the host sends nothing more (it was told to stall) */
	  run();
	  CHECK((uint32_t)disk[80 * 512] + disk[87 * 512 + 511] == sum_before);
	  CHECK(disk[87 * 512 + 511] != 0xD7 && disk[80 * 512] != 0xD0);
	  clear_halts(); run(); check_csw(51, 8 * 512 - 6 * 512, 1); (void)mp; }
	{ uint8_t eject[6] = { 0x1B, 0, 0, 0, 2, 0 }; reset_q(); cbw(30, 0, 0, eject, 6); run(); check_csw(30, 0, 0); CHECK(msc_ejected()); }
	{ const struct msc_stats *st = msc_get_stats(); CHECK(st->reads >= 6 && st->writes >= 2 && st->blocks_r > 40 && st->blocks_w >= 6); }
	printf("  bulk-only: INQUIRY / TUR / REQUEST SENSE / READ CAPACITY / READ(10) incl. the last sector and out of range / WRITE(10) /\n"
	       "    short data, zero-length packet, stalls with CSW after CLEAR_FEATURE, bad CBW + reset recovery, bus reset, disk errors,\n"
	       "    eject, high and full speed, slow IN FIFO: OK\n");
}

int main(void)
{
	printf("=== USB mass storage engine (host unit test, fake endpoints) ===\n");
	test_control();
	test_bot();
	printf("ALL MSC ENGINE TESTS: PASS\n");
	return 0;
}
