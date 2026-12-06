/* Stage A entry for FEL (`sunxi-fel write 0x8800 dram_init.bin && sunxi-fel exe 0x8800`).
 * Preserves BROM callee-saved registers & SP, runs on private stack at 0xAC00,
 * and returns cleanly to FEL via bx lr. */
	.syntax unified
	.arm
	.section .text.start, "ax"
	.global _start
_start:
	b	entry
	.ascii	"DRAM"		@ +0x04 magic
	.word	1		@ +0x08 version
	.word	0		@ +0x0C reserved
entry:
	push	{r4-r12, lr}
	mov	r4, sp
	ldr	sp, =0x0000AC00
	push	{r4, r5}
	bl	dram_stage_main
	pop	{r4, r5}
	mov	sp, r4
	pop	{r4-r12, lr}
	bx	lr
	.ltorg
