#ifndef ET15C_SOC_H
#define ET15C_SOC_H

#include <stdint.h>
#include <stddef.h>

#define rd(a)      (*(volatile uint32_t *)(uintptr_t)(a))
#define wr(a, v)   (*(volatile uint32_t *)(uintptr_t)(a) = (uint32_t)(v))
#define rd8(a)     (*(volatile uint8_t *)(uintptr_t)(a))
#define wr8(a, v)  (*(volatile uint8_t *)(uintptr_t)(a) = (uint8_t)(v))

/* CCU (0x01C20000) */
#define CCU_BASE        0x01C20000u
#define CCU_PLL_CPU     (CCU_BASE + 0x000u)
#define CCU_PLL_AUDIO   (CCU_BASE + 0x008u)
#define CCU_PLL_VIDEO   (CCU_BASE + 0x010u)
#define CCU_PLL_DDR     (CCU_BASE + 0x020u)
#define CCU_PLL_PERIPH  (CCU_BASE + 0x028u)
#define CCU_CPU_CFG     (CCU_BASE + 0x050u)
#define CCU_AHB_APB     (CCU_BASE + 0x054u)
#define CCU_BUS_GATE0   (CCU_BASE + 0x060u)
#define CCU_BUS_GATE1   (CCU_BASE + 0x064u)
#define CCU_BUS_GATE2   (CCU_BASE + 0x068u)
#define CCU_DRAM_GATE   (CCU_BASE + 0x100u)
#define CCU_TCON_CLK    (CCU_BASE + 0x118u)
#define CCU_AVS_CLK     (CCU_BASE + 0x144u)
#define CCU_BUS_RST0    (CCU_BASE + 0x2C0u)
#define CCU_BUS_RST1    (CCU_BASE + 0x2C4u)
#define CCU_BUS_RST2    (CCU_BASE + 0x2D0u)

/* INTC (0x01C20400) */
#define INTC_BASE       0x01C20400u
#define INTC_VECTOR     (INTC_BASE + 0x00u)
#define INTC_VTADDR     (INTC_BASE + 0x04u)
#define INTC_PEND0      (INTC_BASE + 0x10u)
#define INTC_PEND1      (INTC_BASE + 0x14u)
#define INTC_EN0        (INTC_BASE + 0x20u)
#define INTC_EN1        (INTC_BASE + 0x24u)
#define INTC_MASK0      (INTC_BASE + 0x50u)
#define INTC_MASK1      (INTC_BASE + 0x54u)

#define IRQ_UART0       1u
#define IRQ_UART1       2u
#define IRQ_TCON        29u
#define IRQ_PIOE        39u

/* PIO (0x01C20800) */
#define PIO_BASE        0x01C20800u
#define PORT_A          0u
#define PORT_B          1u
#define PORT_C          2u
#define PORT_D          3u
#define PORT_E          4u
#define PORT_F          5u

/* PIO EINT (port_idx: 0=PD, 1=PE, 2=PF; PE at 0x01C20A20) */
#define PIO_PE_EINT_CFG0 0x01C20A20u
#define PIO_PE_EINT_CTL  0x01C20A30u
#define PIO_PE_EINT_STA  0x01C20A34u
#define PIO_PE_EINT_DEB  0x01C20A38u

/* Timer / Watchdog (0x01C20C00) */
#define TMR_BASE        0x01C20C00u
#define TMR2_CTRL       (TMR_BASE + 0x30u)
#define TMR2_INTV       (TMR_BASE + 0x34u)
#define TMR2_CUR        (TMR_BASE + 0x38u)
#define WDT_CTRL        (TMR_BASE + 0xB0u)
#define WDT_CFG         (TMR_BASE + 0xB4u)
#define WDT_MODE        (TMR_BASE + 0xB8u)

/* PWM (0x01C21000) */
#define PWM_BASE        0x01C21000u
#define PWM_CTRL        (PWM_BASE + 0x00u)
#define PWM_CH0_PERIOD  (PWM_BASE + 0x04u)

/* UART0 / UART1 (DW 16550) */
#define UART0_BASE       0x01C25000u
#define UART1_BASE       0x01C25400u
#define UART_RBR_THR_DLL 0x00u
#define UART_IER_DLH     0x04u
#define UART_IIR_FCR     0x08u
#define UART_LCR         0x0Cu
#define UART_MCR         0x10u
#define UART_LSR         0x14u
#define UART_USR         0x7Cu

/* TWI0 (0x01C27000) */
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

/* DMA (0x01C02000) - NDMA channels 0..3 at +0x100 + ch*0x20 */
#define DMA_BASE        0x01C02000u
#define DMA_IRQ_EN      (DMA_BASE + 0x00u)
#define DMA_IRQ_PEND    (DMA_BASE + 0x04u)
#define DMA_PTY_CFG     (DMA_BASE + 0x08u)
#define NDMA_CFG(ch)    (DMA_BASE + 0x100u + (ch) * 0x20u + 0x00u)
#define NDMA_SRC(ch)    (DMA_BASE + 0x100u + (ch) * 0x20u + 0x04u)
#define NDMA_DST(ch)    (DMA_BASE + 0x100u + (ch) * 0x20u + 0x08u)
#define NDMA_BC(ch)     (DMA_BASE + 0x100u + (ch) * 0x20u + 0x0Cu)

/* SPI1 (0x01C06000) - thermal sensor stream (SPI0 0x01C05000 is NEVER touched) */
#define SPI1_BASE       0x01C06000u
#define SPI1_GCR        (SPI1_BASE + 0x004u)
#define SPI1_TCR        (SPI1_BASE + 0x008u)
#define SPI1_IER        (SPI1_BASE + 0x010u)
#define SPI1_ISR        (SPI1_BASE + 0x014u)
#define SPI1_FCR        (SPI1_BASE + 0x018u)
#define SPI1_FSR        (SPI1_BASE + 0x01Cu)
#define SPI1_CCR        (SPI1_BASE + 0x024u)
#define SPI1_MBC        (SPI1_BASE + 0x030u)
#define SPI1_MTC        (SPI1_BASE + 0x034u)
#define SPI1_BCC        (SPI1_BASE + 0x038u)
#define SPI1_TXD        (SPI1_BASE + 0x200u)
#define SPI1_RXD        (SPI1_BASE + 0x300u)

/* TCON0 (0x01C0C000) */
#define TCON_BASE       0x01C0C000u
#define TCON_CTRL       (TCON_BASE + 0x00u)
#define TCON_INT0       (TCON_BASE + 0x04u)
#define TCON0_CTRL      (TCON_BASE + 0x40u)
#define TCON0_DCLK      (TCON_BASE + 0x44u)
#define TCON0_BASIC0    (TCON_BASE + 0x48u)
#define TCON0_BASIC1    (TCON_BASE + 0x4Cu)
#define TCON0_BASIC2    (TCON_BASE + 0x50u)
#define TCON0_BASIC3    (TCON_BASE + 0x54u)
#define TCON0_HV_IF     (TCON_BASE + 0x58u)
#define TCON0_CPU_IF    (TCON_BASE + 0x60u)
#define TCON0_IO_POL    (TCON_BASE + 0x88u)
#define TCON0_IO_TRI    (TCON_BASE + 0x8Cu)
#define TCON1_IO_TRI    (TCON_BASE + 0xF4u)

/* DEFE (0x01E00000) */
#define DEFE_BASE       0x01E00000u

/* DEBE (0x01E60000) */
#define DEBE_BASE       0x01E60000u
#define DEBE_MODE       (DEBE_BASE + 0x800u)
#define DEBE_DISP_SIZE  (DEBE_BASE + 0x808u)
#define DEBE_LAY0_SIZE  (DEBE_BASE + 0x810u)
#define DEBE_LAY1_SIZE  (DEBE_BASE + 0x814u)
#define DEBE_LAY0_POS   (DEBE_BASE + 0x820u)
#define DEBE_LAY1_POS   (DEBE_BASE + 0x824u)
#define DEBE_LAY0_LW    (DEBE_BASE + 0x840u)
#define DEBE_LAY1_LW    (DEBE_BASE + 0x844u)
#define DEBE_LAY0_FB    (DEBE_BASE + 0x850u)
#define DEBE_LAY1_FB    (DEBE_BASE + 0x854u)
#define DEBE_LAY0_FB_HI (DEBE_BASE + 0x860u)
#define DEBE_LAY1_FB_HI (DEBE_BASE + 0x864u)
#define DEBE_REGBUFF    (DEBE_BASE + 0x870u)
#define DEBE_LAY0_ATTR0 (DEBE_BASE + 0x890u)
#define DEBE_LAY1_ATTR0 (DEBE_BASE + 0x894u)
#define DEBE_LAY0_ATTR1 (DEBE_BASE + 0x8A0u)
#define DEBE_LAY1_ATTR1 (DEBE_BASE + 0x8A4u)

/* Memory map in 32 MiB DRAM (0x80000000..0x81FFFFFF) */
#define MMU_TTB_ADDR    0x80200000u
#define FB_THERM0_ADDR  0x80300000u  /* 320*427*4 = 0x85700 B */
#define FB_THERM1_ADDR  0x80390000u  /* 320*427*4 = 0x85700 B */
#define UI_SCRATCH_ADDR 0x80600000u  /* 320*480*4 compositor scratch (CPU only) */
#define GAL_THUMB_ADDR  0x80700000u  /* gallery thumbnail cache (200 x 94x125 index images) */
#define RJ_WORK_ADDR    0x80B00000u  /* radiometric JPEG: FFF block build / read buffer (160 KiB, CPU only) */
#define GAL_NORM_ADDR   0x80A00000u  /* viewer: normalised 192x256 index image */
#define FB_UI0_ADDR     0x80420000u  /* 320*480*4 = 0x96000 B */
#define FB_UI1_ADDR     0x804C0000u  /* 320*480*4 = 0x96000 B */
#define RAW_FRAME0_ADDR 0x80560000u  /* 0x31600 B */
#define RAW_FRAME1_ADDR 0x805A0000u  /* 0x31600 B */
#define RAW_FRAME2_ADDR 0x80E00000u  /* third raw buffer (OS): the published frame is never captured over while a photo is saved */
/* screen recording (rec.c) and the video entries of the gallery; the stacks sit at 0x81E80000 / 0x81F00000 (start.S) */
#define REC_Y_ADDR      0x81000000u  /* Y plane 320 x 432 (MCU-padded screen rows 0..427) */
#define REC_CB_ADDR     0x81022000u  /* Cb 160 x 216 */
#define REC_CR_ADDR     0x8102B000u  /* Cr 160 x 216 */
#define REC_JPG_ADDR    0x81040000u  /* one encoded frame, 256 KiB */
#define REC_JPG_CAP     0x40000u
#define REC_WB_ADDR     0x81080000u  /* the file's byte stream not yet on the card (header + preview + chunks), 1 MiB */
#define REC_WB_CAP      0x100000u
#define REC_IDX_ADDR    0x81180000u  /* idx1 entries, 16 B per frame, 2 MiB = 131072 frames */
#define REC_IDX_CAP     0x200000u
#define GAL_VTHUMB_ADDR 0x81400000u  /* RGB565 thumbnails of videos, one 94 x 125 slot per gallery entry (200) */
#define GAL_VPREV_ADDR  0x81900000u  /* RGB565 first frame of the viewed video, 320 x 428 */
#define VPLAY_FB0_ADDR  0x81A00000u  /* the video player's two thermal-layer frames, 320 x 427 ARGB each (vplay.c) */
#define VPLAY_FB1_ADDR  0x81A90000u

#define LCD_W           320u
#define LCD_H           480u
#define THERM_W         320u
#define THERM_H         427u
#define THERM_Y         1u
#define FB_UI_SIZE      (LCD_W * LCD_H * 4u)
#define FB_THERM_SIZE   (THERM_W * THERM_H * 4u)
#define SENSOR_FRAME_SZ 0x31600u

static inline uint32_t udiv32(uint32_t n, uint32_t d)
{
	uint32_t q = 0, r = 0;
	int i;
	if (!d)
		return 0;
	for (i = 31; i >= 0; i--) {
		r = (r << 1) | ((n >> i) & 1u);
		if (r >= d) {
			r -= d;
			q |= (1u << i);
		}
	}
	return q;
}

static inline uint32_t umod32(uint32_t n, uint32_t d)
{
	uint32_t r = 0;
	int i;
	if (!d)
		return 0;
	for (i = 31; i >= 0; i--) {
		r = (r << 1) | ((n >> i) & 1u);
		if (r >= d)
			r -= d;
	}
	return r;
}

#endif
