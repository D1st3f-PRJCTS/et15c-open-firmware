/* start_lcd.S - entry of the standalone LCD variant of the debug monitor (out/dbg_lcd.bin,
 * `sunxi-fel write 0x80600000 out/dbg_lcd.bin; sunxi-fel exe 0x80600000`).
 *
 * Unlike out/dbg.bin this image does NOT return to FEL: it is meant to keep running while
 * the USB cable is unplugged and shows its results on the LCD (like m2). It still never
 * enables the MMU/caches/IRQs and never writes the vector table; IRQ/FIQ stay masked.
 */
	.syntax unified
	.arm
	.section .text.start, "ax"
	.global _start
_start:
	b	entry
	.word	0x4C424445		@ +0x04 "EDBL"
	.word	1			@ +0x08 version
	.word	0x80140000		@ +0x0C optional parameter block (OP_UNPLUG args)
	.word	0x80150000		@ +0x10 RAM log (same format as out/dbg.bin)
entry:
	mrs	r4, cpsr
	mov	r5, sp
	mov	r6, lr
	msr	cpsr_c, #0xD3		@ SVC, IRQ + FIQ masked
	ldr	sp, =0x80700000
	ldr	r0, =__bss_start
	ldr	r1, =__bss_end
	mov	r2, #0
1:	cmp	r0, r1
	strlo	r2, [r0], #4
	blo	1b
	mov	r0, r4
	mov	r1, r5
	mov	r2, r6
	bl	lcd_main
2:	b	2b
	.ltorg
