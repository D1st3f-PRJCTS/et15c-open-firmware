/* start.S - entry of the ET15C FEL debug monitor (`sunxi-fel exe 0x80100000`).
 *
 * The BROM FEL handler runs AW_FEL_1_EXEC as a plain function call and expects a normal
 * `bx lr` return (sunxi-tools fel_lib.c: the readl/writel scratch thunks are 12 words that
 * clobber r0-r3 and end in `bx lr`).  We therefore follow the AAPCS + what sunxi-tools'
 * thunks/fel-to-spl-thunk.S preserves when it runs foreign code from FEL:
 *   - r4-r12, lr saved on the BROM stack (40 bytes, same as fw/stage_a/start.S);
 *   - the caller's SP and CPSR are saved; IRQ/FIQ are masked while we run (the SPL thunk
 *     does `orr #0xc0; msr cpsr_c` too) and the caller's CPSR control byte is restored
 *     exactly before returning (thunk: `msr cpsr_c, TMP1`);
 *   - we run on a private stack in DRAM so the BROM stack (0x5C00..0x6FFF) and IRQ stack
 *     (0x1C00..0x1FFF) are never used beyond the 40-byte push;
 *   - no CP15 writes at all (no MMU / cache / vector-base changes), no vector table writes.
 * r0..r2 passed to dbg_main: caller CPSR, caller SP, caller LR (logged for the host).
 */
	.syntax unified
	.arm
	.section .text.start, "ax"
	.global _start
_start:
	b	entry
	.word	0x47424445		@ +0x04 "EDBG" (DBG_IMAGE_MAGIC)
	.word	1			@ +0x08 DBG_VERSION
	.word	0x80140000		@ +0x0C DBG_PARAM_ADDR
	.word	0x80150000		@ +0x10 DBG_LOG_ADDR
entry:
	push	{r4-r12, lr}		@ on the BROM stack
	mrs	r4, cpsr		@ r4 = caller CPSR
	mov	r5, sp			@ r5 = caller SP (after the push)
	orr	r6, r4, #0xC0		@ mask IRQ + FIQ while we run
	msr	cpsr_c, r6
	ldr	sp, =0x801A0000		@ DBG_STACK_TOP
	push	{r4, r5}

	/* zero .bss (DRAM, ours) - each exe starts from a clean state */
	ldr	r0, =__bss_start
	ldr	r1, =__bss_end
	mov	r2, #0
1:	cmp	r0, r1
	strlo	r2, [r0], #4
	blo	1b

	mov	r0, r4
	add	r1, r5, #40		@ SP as the BROM had it before our push
	ldr	r2, [r5, #36]		@ caller LR (last word of the push)
	bl	dbg_main

	pop	{r4, r5}
	mov	sp, r5
	msr	cpsr_c, r4		@ restore caller mode + I/F bits exactly
	pop	{r4-r12, lr}
	bx	lr
	.ltorg
