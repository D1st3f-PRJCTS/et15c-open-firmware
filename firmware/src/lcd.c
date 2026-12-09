#include "lcd.h"
#include "soc.h"
#include "clk.h"
#include "gpio.h"
#include "timer.h"
#include "irq.h"

#define PIN_LCD_RESET 1u   /* PA1 */
#define PIN_LCD_BL    2u   /* PA2 */
#define PIN_SPI_SDA   1u   /* PD1 */
#define PIN_SPI_SCL   9u   /* PD9 */
#define PIN_SPI_CS    12u  /* PD12 */

static volatile uint32_t vsync_cnt;
static volatile uint32_t pending_ui_fb;
static volatile uint32_t pending_therm_fb;
static volatile uint32_t flip_pending;

static void spi9_write(uint32_t is_data, uint8_t byte)
{
	uint32_t val = ((is_data ? 1u : 0u) << 8) | (uint32_t)byte;
	int i;

	pio_clr(PORT_D, PIN_SPI_CS);
	for (i = 8; i >= 0; i--) {
		pio_clr(PORT_D, PIN_SPI_SCL);
		pio_write(PORT_D, PIN_SPI_SDA, (val >> i) & 1u);
		udelay(10u);
		pio_set(PORT_D, PIN_SPI_SCL);
		udelay(10u);
	}
	pio_set(PORT_D, PIN_SPI_CS);
	udelay(10u);
}

static void (*lcd_idle)(void);

void lcd_set_idle_hook(void (*fn)(void))
{
	lcd_idle = fn;
}

/* delay that keeps the application's background work (capture, command executor, AT32) running */
static void lcd_wait_ms(uint32_t ms)
{
	uint32_t t0 = timer_ms();
	while ((timer_ms() - t0) < ms) {
		if (lcd_idle)
			lcd_idle();
	}
}

static void panel_cmd(uint8_t cmd, const uint8_t *args, uint32_t n)
{
	uint32_t i;
	spi9_write(0u, cmd);
	for (i = 0; i < n; i++)
		spi9_write(1u, args[i]);
}

static void lcd_panel_init_seq(void)
{
	static const uint8_t c_f7[] = { 0xA9, 0x51, 0x2C, 0x82 };
	static const uint8_t c_ec[] = { 0x00, 0x02, 0x03, 0x7A };
	static const uint8_t c_c0[] = { 0x13, 0x13 };
	static const uint8_t c_c1[] = { 0x41 };
	static const uint8_t c_c5[] = { 0x00, 0x28, 0x80 };
	static const uint8_t c_b1[] = { 0xB0, 0x11 };
	static const uint8_t c_b4[] = { 0x02 };
	static const uint8_t c_b6[] = { 0xB0, 0x42 };
	static const uint8_t c_b7[] = { 0xC6 };
	static const uint8_t c_be[] = { 0x00, 0x04 };
	static const uint8_t c_e9[] = { 0x00 };
	static const uint8_t c_f4[] = { 0x00, 0x00, 0x0F };
	static const uint8_t c_e0[] = { 0x00, 0x04, 0x0E, 0x08, 0x17, 0x0A, 0x40, 0x79,
	                                0x4D, 0x07, 0x0E, 0x0A, 0x1A, 0x1D, 0x0F };
	static const uint8_t c_e1[] = { 0x00, 0x1B, 0x1F, 0x02, 0x10, 0x05, 0x32, 0x34,
	                                0x43, 0x02, 0x0A, 0x09, 0x33, 0x37, 0x0F };
	static const uint8_t c_36[] = { 0xC8 };
	static const uint8_t c_3a[] = { 0x55 };

	pio_cfg(PORT_A, PIN_LCD_RESET, 1u);
	pio_pull(PORT_A, PIN_LCD_RESET, 1u);
	pio_cfg(PORT_D, PIN_SPI_CS, 1u);
	pio_pull(PORT_D, PIN_SPI_CS, 1u);
	pio_cfg(PORT_D, PIN_SPI_SCL, 1u);
	pio_pull(PORT_D, PIN_SPI_SCL, 1u);
	pio_cfg(PORT_D, PIN_SPI_SDA, 1u);
	pio_pull(PORT_D, PIN_SPI_SDA, 1u);

	pio_set(PORT_D, PIN_SPI_CS);
	pio_set(PORT_D, PIN_SPI_SCL);
	pio_set(PORT_D, PIN_SPI_SDA);

	pio_set(PORT_A, PIN_LCD_RESET);
	lcd_wait_ms(50u);
	pio_clr(PORT_A, PIN_LCD_RESET);
	lcd_wait_ms(100u);
	pio_set(PORT_A, PIN_LCD_RESET);
	lcd_wait_ms(100u);

	panel_cmd(0xF7u, c_f7, sizeof(c_f7));
	panel_cmd(0xECu, c_ec, sizeof(c_ec));
	panel_cmd(0xC0u, c_c0, sizeof(c_c0));
	panel_cmd(0xC1u, c_c1, sizeof(c_c1));
	panel_cmd(0xC5u, c_c5, sizeof(c_c5));
	panel_cmd(0xB1u, c_b1, sizeof(c_b1));
	panel_cmd(0xB4u, c_b4, sizeof(c_b4));
	panel_cmd(0xB6u, c_b6, sizeof(c_b6));
	panel_cmd(0xB7u, c_b7, sizeof(c_b7));
	panel_cmd(0xBEu, c_be, sizeof(c_be));
	panel_cmd(0xE9u, c_e9, sizeof(c_e9));
	panel_cmd(0xF4u, c_f4, sizeof(c_f4));
	panel_cmd(0xE0u, c_e0, sizeof(c_e0));
	panel_cmd(0xE1u, c_e1, sizeof(c_e1));
	panel_cmd(0xF4u, c_f4, sizeof(c_f4));
	panel_cmd(0x36u, c_36, sizeof(c_36));
	panel_cmd(0x3Au, c_3a, sizeof(c_3a));
	panel_cmd(0x21u, NULL, 0u);
	panel_cmd(0x11u, NULL, 0u);
	lcd_wait_ms(120u);
	panel_cmd(0x29u, NULL, 0u);
	lcd_wait_ms(50u);
}

static void apply_debe_fbs(uint32_t ui_fb, uint32_t therm_fb)
{
	if (therm_fb != 0u) {
		wr(DEBE_LAY0_FB, therm_fb << 3);
		wr(DEBE_LAY0_FB_HI, therm_fb >> 29);
	}
	if (ui_fb != 0u) {
		wr(DEBE_LAY1_FB, ui_fb << 3);
		wr(DEBE_LAY1_FB_HI, ui_fb >> 29);
	}
	wr(DEBE_REGBUFF, 1u);
}

static void (*vblank_hook)(void);

void lcd_set_vblank_hook(void (*fn)(void))
{
	vblank_hook = fn;
}

void lcd_show_therm(uint32_t therm_fb)
{
	wr(DEBE_LAY0_FB, therm_fb << 3);
	wr(DEBE_LAY0_FB_HI, therm_fb >> 29);
	wr(DEBE_REGBUFF, 1u);
}

static void tcon_isr(void)
{
	wr(TCON_INT0, rd(TCON_INT0) & ~(1u << 15));

	if (flip_pending) {
		apply_debe_fbs(pending_ui_fb, pending_therm_fb);
		pending_ui_fb = 0u;
		pending_therm_fb = 0u;
		flip_pending = 0u;
	}
	vsync_cnt++;
	if (vblank_hook)
		vblank_hook();
}

void lcd_init(uint32_t initial_therm_fb, uint32_t initial_ui_fb)
{
	uint32_t p, a;

	vsync_cnt = 0u;
	pending_ui_fb = 0u;
	pending_therm_fb = 0u;
	flip_pending = 0u;

	pio_set(PORT_A, PIN_LCD_RESET);
	pio_clr(PORT_A, PIN_LCD_BL);
	pio_cfg(PORT_A, PIN_LCD_BL, 1u);

	lcd_panel_init_seq();

	wr(CCU_BUS_GATE1, rd(CCU_BUS_GATE1) & ~((1u << 4) | (1u << 12)));
	wr(CCU_TCON_CLK, 0u);
	wr(CCU_BUS_RST1, rd(CCU_BUS_RST1) & ~((1u << 4) | (1u << 12)));

	wr(TCON_CTRL, 0u);
	wr(TCON_INT0, 0u);
	wr(TCON0_DCLK, 0u);
	wr(TCON0_IO_TRI, 0xFFFFFFFFu);
	wr(TCON1_IO_TRI, 0xFFFFFFFFu);

	for (p = 1u; p <= 21u; p++) {
		if (p == 12u)
			continue;
		pio_cfg(PORT_D, p, 2u);
		pio_pull(PORT_D, p, 0u);
	}

	wr(CCU_BUS_GATE1, rd(CCU_BUS_GATE1) | (1u << 12));
	wr(CCU_BUS_RST1, rd(CCU_BUS_RST1) | (1u << 12));
	lcd_wait_ms(1u);

	for (a = 0x01E60800u; a < 0x01E61000u; a += 4u)
		wr(a, 0u);

	/* Dual-layer ARGB8888 DEBE (matching stock app 0x80085764 + 0x80086F08):
	 *   Layer 0: thermal image 320x427 @(0, 1)
	 *   Layer 1: alpha-blended UI HUD 320x480 @(0, 0), priority 1, pipe 1 */
	wr(DEBE_MODE, 0x00000001u);
	wr(DEBE_DISP_SIZE, ((LCD_H - 1u) << 16) | (LCD_W - 1u));

	wr(DEBE_LAY0_POS, (THERM_Y << 16) | 0u);
	wr(DEBE_LAY0_SIZE, ((THERM_H - 1u) << 16) | (THERM_W - 1u));
	wr(DEBE_LAY0_LW, THERM_W * 32u); /* 0x2800 bits */
	wr(DEBE_LAY0_FB, initial_therm_fb << 3);
	wr(DEBE_LAY0_FB_HI, initial_therm_fb >> 29);
	wr(DEBE_LAY0_ATTR1, 0x00000A00u); /* ARGB8888 */

	wr(DEBE_LAY1_POS, 0u);
	wr(DEBE_LAY1_SIZE, ((LCD_H - 1u) << 16) | (LCD_W - 1u));
	wr(DEBE_LAY1_LW, LCD_W * 32u); /* 0x2800 bits */
	wr(DEBE_LAY1_FB, initial_ui_fb << 3);
	wr(DEBE_LAY1_FB_HI, initial_ui_fb >> 29);
	wr(DEBE_LAY1_ATTR0, 0x00008400u); /* priority 1, pipe 1 */
	wr(DEBE_LAY1_ATTR1, 0x00000A00u); /* ARGB8888 */

	wr(DEBE_MODE, 0x00000301u); /* Layer 0 + Layer 1 enable */
	wr(DEBE_REGBUFF, 0x00000001u);
	wr(DEBE_MODE, 0x00000303u); /* DEBE start */

	clk_set_video_390m();
	wr(CCU_BUS_GATE1, rd(CCU_BUS_GATE1) | (1u << 4));
	wr(CCU_TCON_CLK, 0x80000000u);
	wr(CCU_BUS_RST1, rd(CCU_BUS_RST1) | (1u << 4));
	lcd_wait_ms(1u);

	wr(TCON0_CTRL, 0x00000000u);
	wr(TCON0_CTRL, 0x800001E0u);
	wr(TCON0_DCLK, 0xF0000014u);
	wr(TCON0_BASIC0, 0x013F01DFu);
	wr(TCON0_BASIC1, 0x024D0063u);
	wr(TCON0_BASIC2, 0x043C003Bu);
	wr(TCON0_BASIC3, 0x003B0009u);
	wr(TCON0_HV_IF, 0x00000000u);
	wr(TCON0_CPU_IF, 0x00000000u);
	wr(TCON0_IO_POL, 0x15000000u);
	wr(TCON0_IO_TRI, 0x00000000u);

	irq_register(IRQ_TCON, tcon_isr);
	irq_enable(IRQ_TCON);
	wr(TCON_INT0, (1u << 31));
	wr(TCON_CTRL, 0x80000000u);

	lcd_set_backlight(1u);
}

/* Backlight: 100 % = PA2 as a plain GPIO output (what the stock bootloader does, cannot fail); below that
 * PWM0 on PA2 function 3 at 30 kHz exactly like the stock app (0x800878AC): PWM_CTRL 0x7F, PWM_CH0_PERIOD =
 * ((800 - 1) << 16) | (percent * 8). */
void lcd_set_brightness(uint32_t pct)
{
	if (pct >= 100u) {
		pio_cfg(PORT_A, PIN_LCD_BL, 1u);
		pio_set(PORT_A, PIN_LCD_BL);
		return;
	}
	{
		/* the period register only takes a write while its "ready" flag (PWM_CTRL bit 28, Linux pwm-sun4i PWM_RDY) is clear:
		 * write it before and after enabling the channel, waiting (bounded) for the flag each time - a dropped write leaves
		 * duty 0 = a dark screen (the suspected cause of the black charge screen at 70 %, device report 2026-12-09) */
		uint32_t i, per = (799u << 16) | (pct * 8u);

		for (i = 0; i < 20000u && (rd(PWM_CTRL) & (1u << 28)); i++)
			;
		wr(PWM_CH0_PERIOD, per);
		wr(PWM_CTRL, 0x7Fu);
		for (i = 0; i < 20000u && (rd(PWM_CTRL) & (1u << 28)); i++)
			;
		wr(PWM_CH0_PERIOD, per);
	}
	pio_cfg(PORT_A, PIN_LCD_BL, 3u);
}

void lcd_set_backlight(uint32_t on)
{
	pio_cfg(PORT_A, PIN_LCD_BL, 1u);
	pio_write(PORT_A, PIN_LCD_BL, on ? 1u : 0u);
}

void lcd_flip_vsync(uint32_t ui_fb_addr, uint32_t therm_fb_addr)
{
	uint32_t start = timer_ms();
	pending_ui_fb = ui_fb_addr;
	pending_therm_fb = therm_fb_addr;
	flip_pending = 1u;

	while (flip_pending) {
		if ((timer_ms() - start) >= 30u) {
			apply_debe_fbs(ui_fb_addr, therm_fb_addr);
			pending_ui_fb = 0u;
			pending_therm_fb = 0u;
			flip_pending = 0u;
			break;
		}
	}
}

uint32_t lcd_vsync_count(void)
{
	return vsync_cnt;
}
