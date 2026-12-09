/* Host test of src/mjpeg.c (the screen-recording encoder): synthetic 320 x 428 "screen" frames (a smooth thermal-like gradient with
 * hot / cold spots, a palette ramp, white text-like strokes and a translucent pill) -> RGB -> YCbCr 4:2:0 planes (the conversion
 * rec.c uses) -> JPEG at the given quality, encoded in slices of one MCU row. Writes out/mjpeg_test_<n>.jpg and the source as
 * out/mjpeg_test_<n>.rgb (raw rgb24); tests/emu_rec.py decodes the JPEGs with ffmpeg and checks the PSNR.
 * cc -O2 -Isrc tests/mjpeg_host_test.c -o out/mjpeg_host_test */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "../src/mjpeg.c"

#define W 320
#define H 428
#define HP 432                                    /* padded to MCU rows */

static uint8_t rgb[H][W][3];
static uint8_t Yp[HP * W], Cbp[HP / 2 * W / 2], Crp[HP / 2 * W / 2];
static uint8_t out[512 * 1024];

static void ramp(double t, uint8_t *c)            /* iron-like palette */
{
	double r = 255 * fmin(1, fmax(0, 1.8 * t - 0.1)), g = 255 * fmin(1, fmax(0, 2.0 * t - 0.9)), b = 255 * fmax(0, fmin(1, 0.6 - fabs(t - 0.25) * 2.4) + fmax(0, 3 * t - 2.4));

	c[0] = (uint8_t)r; c[1] = (uint8_t)g; c[2] = (uint8_t)fmin(255, b);
}

static void frame(int n)
{
	int x, y;

	for (y = 0; y < H; y++)
		for (x = 0; x < W; x++) {
			double t = 0.35 + 0.15 * sin(x / 37.0 + n * 0.3) * cos(y / 53.0) + 0.5 * exp(-((x - 90 - 4 * n) * (x - 90 - 4 * n) + (y - 150) * (y - 150)) / 1800.0) -
			           0.3 * exp(-((x - 230) * (x - 230) + (y - 300 + 2 * n) * (y - 300 + 2 * n)) / 2600.0);
			ramp(fmin(1, fmax(0, t)), rgb[y][x]);
			if (y == 0)
				rgb[y][x][0] = rgb[y][x][1] = rgb[y][x][2] = 0;
		}
	for (y = 8; y < 38; y++)                      /* translucent status pill with text strokes */
		for (x = 8; x < 312; x++) {
			int k;

			for (k = 0; k < 3; k++)
				rgb[y][x][k] = (uint8_t)(rgb[y][x][k] * 0.36 + 14 * 0.64);
			if (y > 15 && y < 30 && ((x / 3) % 4 == 0) && x > 20 && x < 200)
				rgb[y][x][0] = rgb[y][x][1] = rgb[y][x][2] = 244;
		}
	for (y = 346; y < 418; y++)                    /* readout card: big digits */
		for (x = 10; x < 310; x++) {
			int k;

			for (k = 0; k < 3; k++)
				rgb[y][x][k] = (uint8_t)(rgb[y][x][k] * 0.18 + 14 * 0.82);
			if (y > 360 && y < 405 && x > 30 && x < 160 && (((x - 30) % 26) < 5 || y < 366 || y > 399))
				rgb[y][x][0] = rgb[y][x][1] = rgb[y][x][2] = 250;
		}
	for (y = 92; y < 342; y++)                     /* colour scale column */
		for (x = 286; x < 300; x++)
			ramp(1.0 - (y - 92) / 250.0, rgb[y][x]);
}

static void planes(void)
{
	int x, y;

	for (y = 0; y < HP; y++)
		for (x = 0; x < W; x++) {
			const uint8_t *p = rgb[y < H ? y : H - 1][x];

			Yp[y * W + x] = (uint8_t)((19595u * p[0] + 38470u * p[1] + 7471u * p[2] + 32768u) >> 16);
		}
	for (y = 0; y < HP / 2; y++)
		for (x = 0; x < W / 2; x++) {
			int sr = 0, sg = 0, sb = 0, k;

			for (k = 0; k < 4; k++) {
				int yy = 2 * y + (k >> 1), xx = 2 * x + (k & 1);
				const uint8_t *p = rgb[yy < H ? yy : H - 1][xx];

				sr += p[0]; sg += p[1]; sb += p[2];
			}
			Cbp[y * (W / 2) + x] = (uint8_t)((-11059 * sr - 21709 * sg + 32768 * sb + (128 << 18) + (1 << 17)) >> 18);
			Crp[y * (W / 2) + x] = (uint8_t)((32768 * sr - 27439 * sg - 5329 * sb + (128 << 18) + (1 << 17)) >> 18);
		}
}

int main(int argc, char **argv)
{
	struct mj m;
	int n, q = argc > 1 ? atoi(argv[1]) : 75, frames = argc > 2 ? atoi(argv[2]) : 3;
	const char *dir = argc > 3 ? argv[3] : "out";

	mj_setup(&m, (uint32_t)q);
	for (n = 0; n < frames; n++) {
		char p[256];
		FILE *f;
		uint32_t size;
		int r;

		frame(n);
		planes();
		if (mj_begin(&m, out, sizeof(out), W, H))
			return 2;
		do
			r = mj_rows(&m, Yp, W, Cbp, Crp, W / 2, 1);
		while (r == 0);
		if (r < 0)
			return 3;
		size = mj_end(&m);
		if (!size)
			return 4;
		snprintf(p, sizeof(p), "%s/mjpeg_test_%d.jpg", dir, n);
		f = fopen(p, "wb");
		fwrite(out, 1, size, f);
		fclose(f);
		snprintf(p, sizeof(p), "%s/mjpeg_test_%d.rgb", dir, n);
		f = fopen(p, "wb");
		fwrite(rgb, 1, sizeof(rgb), f);
		fclose(f);
		printf("frame %d: %u bytes\n", n, size);
	}
	return 0;
}
