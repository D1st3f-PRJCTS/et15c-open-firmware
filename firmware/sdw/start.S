/* start.S - entry of the FEL SD writer (`sunxi-fel exe 0x80100000`). Same entry/exit
 * convention as fw/dbg/start.S (see the long comment there): r4-r12/lr pushed on the BROM
 * stack, caller CPSR/SP saved, IRQ+FIQ masked while running, private DRAM stack, no CP15
 * access, caller CPSR/SP/regs restored exactly, `bx lr`. .bss is zeroed on every exe. */
	.syntax unified
	.arm
	.section .text.start, "ax"
	.global _start
_start:
	b	entry
	.word	0x57445353		@ +0x04 "SSDW"
	.word	1			@ +0x08 version
	.word	0x80140000		@ +0x0C param block
	.word	0x80141000		@ +0x10 status block
entry:
	push	{r4-r12, lr}
	mrs	r4, cpsr
	mov	r5, sp
	orr	r6, r4, #0xC0
	msr	cpsr_c, r6
	ldr	sp, =0x801A0000
	push	{r4, r5}

	ldr	r0, =__bss_start
	ldr	r1, =__bss_end
	mov	r2, #0
1:	cmp	r0, r1
	strlo	r2, [r0], #4
	blo	1b

	bl	sdw_main

	pop	{r4, r5}
	mov	sp, r5
	msr	cpsr_c, r4
	pop	{r4-r12, lr}
	bx	lr
	.ltorg
