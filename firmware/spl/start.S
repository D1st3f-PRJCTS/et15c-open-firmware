/* start.S - eGON.BT0 header + entry of the ET15C SD-boot SPL (fw/spl/spl.c).
 *
 * Header bytes 0x00..0x2F as the proven sdboot image (fel-sdboot.sunxi layout): the checksum (0x0C)
 * and length (0x10) are filled by tools/mkspl.py. Entry at 0x30; the BROM's SP/LR are handed to C;
 * .bss (at 0x3000, outside the 8 KiB image) is zeroed here. `spl_main` returns 0 to fall back into
 * the BROM FEL routine (identical epilogue to fel-sdboot.S / sdboot/src/start.S); on success it
 * never returns (it jumps to the application).
 */
	.syntax unified
	.arm
	.section .head, "ax"
	.global _start
_start:
	b	1f			@ 0x00 -> 0x20
	.ascii	"eGON.BT0"		@ 0x04
	.word	0			@ 0x0C checksum (mkspl.py)
	.word	0			@ 0x10 length   (mkspl.py)
	.ascii	"SPL"			@ 0x14
	.byte	1
	.word	0			@ 0x18
	.word	0			@ 0x1C
1:	b	entry			@ 0x20 -> 0x30
	.word	0xe320f000		@ 0x24
	.word	0xe320f000		@ 0x28
	.word	0xe320f000		@ 0x2C

	.section .text.entry, "ax"
	.global entry
entry:					@ 0x30
	mov	r0, sp			@ arg0 = SP the BROM gave us
	mov	r1, lr			@ arg1 = LR the BROM gave us
	push	{r4-r11, lr}
	mov	r4, sp
	bic	sp, sp, #7
	ldr	r5, =__bss_start
	ldr	r6, =__bss_end
	mov	r7, #0
1:	cmp	r5, r6
	strlo	r7, [r5], #4
	blo	1b
	bl	spl_main
	mov	sp, r4
	pop	{r4-r11, lr}
	mrc	p15, 0, r0, c1, c0, 0	@ SCTLR
	tst	r0, #(1 << 13)		@ SCTLR.V
	moveq	lr, #0x00000020		@ BROM_ENTRY_LOW
	ldrne	lr, =0xFFFF0020		@ BROM_ENTRY_HIGH
	bx	lr
	.ltorg
