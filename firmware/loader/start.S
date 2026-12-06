/* Loader entry (loaded by the SPL like any application: ET15APP1 image at LBA 64, load/entry 0x80010000). */
	.syntax unified
	.arm
	.section .text.start, "ax"
	.global _start
_start:
	msr	cpsr_c, #0xD3			@ SVC, IRQ + FIQ masked (the SPL leaves them masked; the OS starts the same way)
	ldr	sp, =0x80078000
	ldr	r0, =__bss_start
	ldr	r1, =__bss_end
	mov	r2, #0
1:	cmp	r0, r1
	strlo	r2, [r0], #4
	blo	1b
	bl	loader_main
	b	.				@ loader_main never returns

	.global fel_return
fel_return:				@ r0 = BROM sp (results block e_sp): the SPL's own epilogue
	sub	sp, r0, #36
	pop	{r4-r11, lr}
	mrc	p15, 0, r0, c1, c0, 0		@ SCTLR
	tst	r0, #(1 << 13)			@ SCTLR.V
	moveq	lr, #0x00000020			@ BROM_ENTRY_LOW
	ldrne	lr, =0xFFFF0020			@ BROM_ENTRY_HIGH
	bx	lr
	.ltorg
