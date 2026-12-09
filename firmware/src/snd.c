#include "snd.h"
#include "soc.h"
#include "gpio.h"
#include "timer.h"
#include "mmu.h"

#define FS 16000u
#define CODEC 0x01C23C00u
#define DAC_DPC (CODEC + 0x00u)
#define DAC_FIFOC (CODEC + 0x04u)
#define DAC_TXDATA (CODEC + 0x0Cu)
#define ADC_FIFOC (CODEC + 0x10u)
#define DAC_ACTL (CODEC + 0x20u)
#define CODEC_CLK 0x01C20140u
#define NDMA_CH 0u
#define SND_RAM_ADDR 0x80980000u        /* waveforms, 16-bit samples (CPU writes, DMA reads) */

struct wave {
	uint32_t off, n;                      /* sample offset into the RAM area, sample count */
};

static struct wave wv[SND_COUNT];
static int16_t *const pcm = (int16_t *)(uintptr_t)SND_RAM_ADDR;

static struct {
	uint32_t enabled, volume;
	uint32_t hw;                          /* 0 off, 1 powering up, 2 ready */
	uint32_t ready_ms, amp_off_ms, amp_on;
	uint32_t cur;                         /* enum snd_id being played */
	uint32_t cur_end_ms;
	uint32_t pending;                     /* sound requested while the codec powers up */
	uint32_t alarm;
} S;

/* ---------------------------------------------------------------- synthesis */
/* sin of a 16-bit phase (65536 = 2 pi) as -32767..32767: Bhaskara I's rational approximation, error < 0.2 %.
 * With x in 0..32768 standing for 0..pi: sin = 16 p / (5 * 2^30 - 4 p), p = x (32768 - x). */
static int32_t sin16(uint32_t ph)
{
	uint64_t x = ph & 0x7FFFu, p = x * (32768u - x);
	int32_t v = (int32_t)(((uint64_t)32767u * 16u * p) / (5ull * 1073741824ull - 4ull * p));

	return (ph & 0x8000u) ? -v : v;
}

static uint32_t rng = 0x1234ABCDu;
static int32_t noise(void)
{
	rng = rng * 1664525u + 1013904223u;
	return (int32_t)(rng >> 16) - 32768;
}

/* damped / enveloped tone: freq Hz, duration ms, amplitude 0..32767, attack ms, decay (0 = linear fade to the end) */
static uint32_t put_tone(int16_t *d, uint32_t n_ms, uint32_t f0, uint32_t f1, uint32_t amp, uint32_t att_ms)
{
	uint32_t n = n_ms * FS / 1000u, i, ph = 0u, att = att_ms * FS / 1000u;

	for (i = 0u; i < n; i++) {
		uint32_t f = f0 + (f1 - f0) * i / (n ? n : 1u);
		uint32_t env = i < att ? (i * 256u / (att ? att : 1u)) : ((n - i) * 256u / (n - att ? n - att : 1u));
		int32_t s = sin16(ph);

		ph += f * 65536u / FS;
		d[i] = (int16_t)(((int32_t)amp * s >> 15) * (int32_t)env >> 8);
	}
	return n;
}

static uint32_t put_silence(int16_t *d, uint32_t n_ms)
{
	uint32_t n = n_ms * FS / 1000u, i;

	for (i = 0u; i < n; i++)
		d[i] = 0;
	return n;
}

static uint32_t put_burst(int16_t *d, uint32_t n_ms, uint32_t amp)       /* low-passed noise click with a fast decay */
{
	uint32_t n = n_ms * FS / 1000u, i;
	int32_t lp = 0;

	for (i = 0u; i < n; i++) {
		int32_t e = (int32_t)((n - i) * 256u / (n ? n : 1u)), env = e * e >> 8;       /* quadratic decay */

		lp += (noise() - lp) / 3;
		d[i] = (int16_t)(((int32_t)amp * (lp >> 3) >> 12) * env >> 8);
	}
	return n;
}

void snd_init(void)
{
	uint32_t o = 0u, n;

	S.volume = 70u;
	S.enabled = 1u;
	/* click: 20 ms, 1.4 kHz with a hard attack */
	wv[SND_CLICK].off = o;
	n = put_tone(pcm + o, 20u, 1400u, 1400u, 14000u, 1u);
	wv[SND_CLICK].n = n; o += n;
	/* shutter: two noise bursts "ka-chk", 120 ms */
	wv[SND_SHUTTER].off = o;
	n = put_burst(pcm + o, 18u, 26000u); n += put_silence(pcm + o + n, 34u);
	n += put_burst(pcm + o + n, 26u, 22000u); n += put_silence(pcm + o + n, 120u - 18u - 34u - 26u);
	wv[SND_SHUTTER].n = n; o += n;
	/* start chime: two rising notes, 300 ms */
	wv[SND_START].off = o;
	n = put_tone(pcm + o, 140u, 1047u, 1047u, 16000u, 4u);
	n += put_tone(pcm + o + n, 160u, 1568u, 1568u, 16000u, 4u);
	wv[SND_START].n = n; o += n;
	/* power-off: two falling notes, 300 ms */
	wv[SND_POWEROFF].off = o;
	n = put_tone(pcm + o, 140u, 1568u, 1568u, 16000u, 4u);
	n += put_tone(pcm + o + n, 160u, 1047u, 1047u, 16000u, 4u);
	wv[SND_POWEROFF].n = n; o += n;
	/* alarm: 2 kHz, two 100 ms beeps and a pause, 500 ms (repeated while the alarm is active) */
	wv[SND_ALARM].off = o;
	n = put_tone(pcm + o, 100u, 2000u, 2000u, 24000u, 3u);
	n += put_silence(pcm + o + n, 60u);
	n += put_tone(pcm + o + n, 100u, 2000u, 2000u, 24000u, 3u);
	n += put_silence(pcm + o + n, 240u);
	wv[SND_ALARM].n = n; o += n;
	/* recording on: three short rising beeps; off: two falling (different from the start / power-off chimes) */
	wv[SND_REC_ON].off = o;
	n = put_tone(pcm + o, 60u, 1319u, 1319u, 15000u, 3u); n += put_silence(pcm + o + n, 30u);
	n += put_tone(pcm + o + n, 60u, 1568u, 1568u, 15000u, 3u); n += put_silence(pcm + o + n, 30u);
	n += put_tone(pcm + o + n, 90u, 2093u, 2093u, 15000u, 3u);
	wv[SND_REC_ON].n = n; o += n;
	wv[SND_REC_OFF].off = o;
	n = put_tone(pcm + o, 80u, 1568u, 1568u, 15000u, 3u); n += put_silence(pcm + o + n, 40u);
	n += put_tone(pcm + o + n, 120u, 1047u, 1047u, 15000u, 3u);
	wv[SND_REC_OFF].n = n; o += n;
	dcache_clean_range(SND_RAM_ADDR, o * 2u);
}

/* ---------------------------------------------------------------- hardware */
static void codec_power_up(void)
{
	/* stock 0x80082A44(1,0): bus gate, reset pulse, PLL_AUDIO, FIFO and analog path, then wait 300 ms (done in snd_service) */
	wr(CCU_BUS_GATE2, rd(CCU_BUS_GATE2) | 1u);
	wr(CCU_BUS_RST2, rd(CCU_BUS_RST2) & ~1u);
	udelay(200u);
	wr(CCU_BUS_RST2, rd(CCU_BUS_RST2) | 1u);
	udelay(200u);
	wr(CCU_PLL_AUDIO, 0x80005514u);                      /* N=86 M=21 -> 24.576 MHz (16 kHz family) */
	{
		uint32_t t0 = timer_ms();

		while (!(rd(CCU_PLL_AUDIO) & (1u << 28)) && (timer_ms() - t0) < 20u)
			;
	}
	wr(DAC_FIFOC, rd(DAC_FIFOC) | 0x600000u);
	wr(DAC_FIFOC, rd(DAC_FIFOC) | 1u);                   /* flush */
	wr(DAC_FIFOC, rd(DAC_FIFOC) & ~(1u << 28));
	wr(ADC_FIFOC, rd(ADC_FIFOC) | 1u);
	wr(DAC_ACTL, rd(DAC_ACTL) | 0x200000u);
	wr(DAC_ACTL, rd(DAC_ACTL) | 0xC00000u);
	wr(DAC_DPC, rd(DAC_DPC) | 0x80000000u);              /* DAC digital enable */
	{
		static const uint32_t bits[] = { 0x8000u, 0x200u, 0x100u, 0x20000u, 0x10000u, 0x4000000u, 0x8000000u, 0x40000000u,
		                                 0x80000000u };
		uint32_t i;

		for (i = 0u; i < sizeof(bits) / sizeof(bits[0]); i++)
			wr(DAC_ACTL, rd(DAC_ACTL) | bits[i]);
	}
	/* 16 kHz (fs index 3), 16-bit samples in a 16-bit FIFO mode (3), mono, DRQ enabled */
	{
		uint32_t f = rd(DAC_FIFOC);

		f &= ~(0xE0000000u | (1u << 5) | 0x3000000u);
		f |= (3u << 29) | 0x3000000u | (1u << 6);
		wr(DAC_FIFOC, f);
		wr(DAC_FIFOC, rd(DAC_FIFOC) | 0x10u);
	}
	wr(CODEC_CLK, rd(CODEC_CLK) | 0x80000000u);
	S.hw = 1u;
	S.ready_ms = timer_ms() + 300u;                       /* stock waits 100 + 200 ms here */
}

static void set_volume_reg(void)
{
	uint32_t v = (42u * S.volume + 2100u) / 100u;         /* stock: 0.42 * v + 21 -> 0..63 */

	if (v > 63u)
		v = 63u;
	wr(DAC_ACTL, (rd(DAC_ACTL) & ~0x3Fu) | v);
}

static void amp(int on)
{
	if (on == (int)S.amp_on)
		return;
	S.amp_on = (uint32_t)on;
	pio_cfg(PORT_D, 0u, 1u);                              /* PD0 output: amplifier enable (polarity: high = on, stock 0x800835B0) */
	pio_write(PORT_D, 0u, (uint32_t)on);
}

static void dma_stop(void)
{
	wr(NDMA_CFG(NDMA_CH), 0u);
	wr(DMA_IRQ_PEND, 3u << (NDMA_CH * 2u));
	wr(DAC_FIFOC, rd(DAC_FIFOC) | 1u);                    /* flush leftovers */
}

static void dma_start(uint32_t id)
{
	const struct wave *w = &wv[id];

	dma_stop();
	wr(DMA_PTY_CFG, rd(DMA_PTY_CFG) | 1u);
	wr(NDMA_SRC(NDMA_CH), SND_RAM_ADDR + w->off * 2u);
	wr(NDMA_DST(NDMA_CH), DAC_TXDATA);
	wr(NDMA_BC(NDMA_CH), w->n * 2u);
	/* src DRAM (drq 0x11) linear, 16-bit; dest codec TX (drq 12) fixed address, 16-bit: stock's configuration */
	wr(NDMA_CFG(NDMA_CH), 0x80000000u | 0x12C0111u);
	S.cur = id;
	S.cur_end_ms = timer_ms() + w->n * 1000u / FS + 20u;
}

static void begin(uint32_t id)
{
	if (S.cur && S.cur != id) {
		if (id == SND_CLICK && S.cur != SND_ALARM)
			return;                                       /* a click never cuts another sound */
	}
	amp(1);
	set_volume_reg();
	S.amp_off_ms = 0u;
	dma_start(id);
}

void snd_set_enabled(int on)
{
	S.enabled = (uint32_t)on;
	if (!on) {                                           /* M10: also the amplifier goes off (a click from the same press may be playing) */
		if (S.cur)
			dma_stop();
		S.cur = 0u;
		S.pending = 0u;
		S.amp_off_ms = timer_ms() + 100u;
	}
}

void snd_set_volume(uint32_t pct)
{
	S.volume = pct < 10u ? 10u : pct > 100u ? 100u : pct;
	if (S.hw == 2u)
		set_volume_reg();
}

void snd_play(enum snd_id id)
{
	if (!S.enabled || id == SND_NONE || id >= SND_COUNT)
		return;
	if (S.hw == 0u)
		codec_power_up();
	if (S.hw == 1u) {
		if (id != SND_CLICK)
			S.pending = id;
		return;
	}
	begin(id);
}

void snd_alarm(int on)
{
	S.alarm = (uint32_t)on;
	if (!on && S.cur == SND_ALARM) {
		dma_stop();
		S.cur = 0u;
		S.amp_off_ms = timer_ms() + 100u;
	}
	if (on && S.enabled && S.hw == 0u)
		codec_power_up();
}

int snd_busy(void)
{
	return S.cur != 0u;
}

void snd_service(void)
{
	uint32_t t = timer_ms();

	if (S.hw == 1u && (int32_t)(t - S.ready_ms) >= 0) {
		S.hw = 2u;
		if (S.pending && S.enabled) {
			uint32_t p = S.pending;

			S.pending = 0u;
			begin(p);
		}
	}
	if (S.cur && (rd(NDMA_CFG(NDMA_CH)) & 0x80000000u) && (int32_t)(t - S.cur_end_ms) >= 200)   /* M11: the codec never took the data: cut it */
		dma_stop();
	if (S.cur && !(rd(NDMA_CFG(NDMA_CH)) & 0x80000000u)) {
		uint32_t was = S.cur;

		S.cur = 0u;
		wr(DMA_IRQ_PEND, 3u << (NDMA_CH * 2u));
		S.amp_off_ms = t + 250u;                           /* let the FIFO drain */
		if (was == SND_ALARM && S.alarm && S.enabled && S.hw == 2u)
			begin(SND_ALARM);
	}
	if (S.hw == 2u && !S.cur && S.alarm && S.enabled)
		begin(SND_ALARM);
	if (S.amp_on && !S.cur && S.amp_off_ms && (int32_t)(t - S.amp_off_ms) >= 0) {
		amp(0);
		S.amp_off_ms = 0u;
	}
}
