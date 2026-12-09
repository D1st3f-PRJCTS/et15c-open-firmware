/* Host test of src/mjdec.c: decode a JPEG file into raw rgb24 (compared with ffmpeg by tests/mjdec_check.py, run_tests.sh).
 * cc -O2 -Isrc tests/mjdec_host_test.c -o out/mjdec_host_test; out/mjdec_host_test in.jpg out.rgb [rows-per-call] */
#include <stdio.h>
#include <stdlib.h>
#include "../src/mjdec.c"

static uint8_t jpg[1 << 20];
static uint32_t argb[640 * 640];

int main(int argc, char **argv)
{
	struct mjd d;
	FILE *f = fopen(argv[1], "rb");
	size_t n;
	int r, step = argc > 3 ? atoi(argv[3]) : 1;
	uint32_t i;

	if (!f)
		return 2;
	n = fread(jpg, 1, sizeof(jpg), f);
	fclose(f);
	if ((r = mjd_begin(&d, jpg, (uint32_t)n)) != 0) {
		fprintf(stderr, "begin %d\n", r);
		return 3;
	}
	if (d.w > 640 || d.h > 640)
		return 4;
	do
		r = mjd_rows(&d, argb, d.w, 0, d.h, (uint32_t)step);
	while (r == 0);
	if (r < 0) {
		fprintf(stderr, "rows %d\n", r);
		return 5;
	}
	f = fopen(argv[2], "wb");
	for (i = 0; i < d.w * d.h; i++) {
		uint8_t px[3] = { (uint8_t)(argb[i] >> 16), (uint8_t)(argb[i] >> 8), (uint8_t)argb[i] };
		fwrite(px, 1, 3, f);
	}
	fclose(f);
	printf("%ux%u\n", d.w, d.h);
	return 0;
}
