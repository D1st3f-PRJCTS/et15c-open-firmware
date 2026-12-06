/* m1 startup for Allwinner F1C100s (ARM926EJ-S) at 0x80080000.
 * Safe both from FEL (`sunxi-fel write 0x80080000 m1.bin && sunxi-fel exe 0x80080000`)
 * and when chain-loaded by the stock bootloader. */
	.syntax unified
	.arm
	.section .text.start, "ax"
	.global _start
	.global irq_vec_stub

_start:
	b	reset_entry
	.ascii	"ET15M1  "
	.word	1
	.word	0

reset_entry:
	/* Ensure SVC mode, IRQ and FIQ disabled */
	msr	cpsr_c, #0xD3

	/* Disable MMU, I-cache, D-cache, high vectors (V=0 -> vectors at 0x00000000) */
	mrc	p15, 0, r0, c1, c0, 0
	ldr	r1, =0x3005
	bic	r0, r0, r1
	mcr	p15, 0, r0, c1, c0, 0

	/* Invalidate I-cache, D-cache, and TLB */
	mov	r0, #0
	mcr	p15, 0, r0, c7, c7, 0
	mcr	p15, 0, r0, c8, c7, 0
	mcr	p15, 0, r0, c7, c10, 4	@ drain write buffer

	/* Set up IRQ mode stack */
	msr	cpsr_c, #0xD2
	ldr	sp, =0x81E80000

	/* Back to SVC mode and set SVC stack */
	msr	cpsr_c, #0xD3
	ldr	sp, =0x81F00000

	/* Zero .bss */
	ldr	r0, =__bss_start
	ldr	r1, =__bss_end
	mov	r2, #0
bss_loop:
	cmp	r0, r1
	strlo	r2, [r0], #4
	blo	bss_loop

	/* Install exception vector table at 0x00000000 (SRAM, V=0) */
	adr	r0, vec_table
	mov	r1, #0x00000000
	ldmia	r0!, {r2-r9}
	stmia	r1!, {r2-r9}
	ldmia	r0!, {r2-r9}
	stmia	r1!, {r2-r9}

	bl	m1_main

halt_loop:
	b	halt_loop

/* 64-byte vector block copied to 0x00000000 */
	.align 5
vec_table:
	ldr	pc, [pc, #0x18]	@ Reset
	ldr	pc, [pc, #0x18]	@ Undef
	ldr	pc, [pc, #0x18]	@ SWI
	ldr	pc, [pc, #0x18]	@ Prefetch Abort
	ldr	pc, [pc, #0x18]	@ Data Abort
	ldr	pc, [pc, #0x18]	@ Reserved
	ldr	pc, [pc, #0x18]	@ IRQ
	ldr	pc, [pc, #0x18]	@ FIQ

	.word	reset_entry
	.word	exc_hang
	.word	exc_hang
	.word	exc_hang
	.word	exc_hang
	.word	exc_hang
	.word	irq_vec_stub
	.word	exc_hang

exc_hang:
	b	exc_hang

irq_vec_stub:
	sub	lr, lr, #4
	stmfd	sp!, {r0-r3, r12, lr}
	bl	irq_dispatch
	ldmfd	sp!, {r0-r3, r12, pc}^

	.ltorg
