/* Host test driver for the radiometric JPEG writer: rjpg_host_test <plane.bin> <argb.bin> <out.jpg> [emissivity% [distance_cm [fmt-check]]]
 * plane.bin = 192 x 256 u16 LE module plane, argb.bin = 320 x 427 u32 LE 0xAARRGGBB. Also self-checks the count <-> module conversion
 * and reads the FFF block back (rjpg_fff_plane) against the source plane. Run by tests/rjpg_verify.py. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "rjpg.h"

static uint8_t work[RJ_FFF_MAX];

static int sink(void *ctx, const uint8_t *p, uint32_t n)
{
	return fwrite(p, 1, n, (FILE *)ctx) == n ? 0 : -1;
}

int main(int argc, char **argv)
{
	static uint8_t plane[RAW_W * RAW_H * 2];
	static uint32_t argb[320 * 427];
	struct shot_in in;
	FILE *f;
	uint32_t m, worst = 0, n;
	static uint16_t back[RAW_W * RAW_H];

	if (argc < 4)
		return 2;
	f = fopen(argv[1], "rb");
	if (!f || fread(plane, 1, sizeof(plane), f) != sizeof(plane))
		return 3;
	fclose(f);
	f = fopen(argv[2], "rb");
	if (!f || fread(argv[2] ? argb : 0, 4, 320u * 427u, f) != 320u * 427u)
		return 4;
	fclose(f);
	memset(&in, 0, sizeof(in));
	in.plane = plane;
	in.emissivity = argc > 4 ? (uint16_t)atoi(argv[4]) : 95;
	in.distance_cm = argc > 5 ? (uint16_t)atoi(argv[5]) : 100;
	in.max_x10 = 1234; in.min_x10 = -56; in.ctr_x10 = 250; in.palette = 9; in.range = 2; in.comp_x10 = 15;
	in.dt[0] = 26; in.dt[1] = 12; in.dt[2] = 6; in.dt[3] = 18; in.dt[4] = 30; in.dt[5] = 15; in.dt_ok = 1;
	f = fopen(argv[3], "wb");
	if (!f || rjpg_write(&in, argb, 320, 427, 320, work, sink, f) != 0)
		return 5;
	fclose(f);
	/* round trip through the FFF block: module -> counts -> module (display accuracy) */
	n = rjpg_fff_build(work, &in);
	if (rjpg_fff_plane(work, n, back) != 0)
		return 6;
	for (m = 0; m < RAW_W * RAW_H; m++) {
		uint32_t a = plane[m * 2] | (plane[m * 2 + 1] << 8), d = a > back[m] ? a - back[m] : back[m] - a;

		if (a >= 1920u && a <= 38400u && d > worst)         /* -20 .. 550 C */
			worst = d;
	}
	printf("fff %u bytes, plane round trip: max difference %u module counts (1/64 K) within -20..550 C\n", n, worst);
	return worst > 4u ? 7 : 0;
}
