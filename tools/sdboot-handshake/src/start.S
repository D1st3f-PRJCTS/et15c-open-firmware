/* start.S - eGON.BT0 header + entry stub for the ET15C "FEL + AT32 handshake" SD boot image.
 *
 * Header bytes 0x00..0x2F are byte-identical to the stock sunxi-tools fel-sdboot.sunxi
 * (mkimage "sunxi_egon" layout) except for the checksum (0x0C), which tools/mkegon.py
 * fills in, and the length (0x10 = 0x2000), which is the same as in fel-sdboot.sunxi.
 *
 *   0x00  b 0x20                    (ea000006)
 *   0x04  "eGON.BT0"
 *   0x0C  checksum (mkegon.py)
 *   0x10  length = 0x2000
 *   0x14  "SPL" 0x01
 *   0x18  0, 0
 *   0x20  b 0x30                    (ea000002)  -- skips 0x24..0x2F on purpose (see
 *   0x24  nop x3                                   sunxi-tools fel-sdboot.S: BROM may
 *   0x30  entry                                    corrupt the word at 0x28)
 *
 * The epilogue (mrc/tst/moveq/ldrne/bx) is the fel-sdboot.S _main code: jump to the BROM
 * FEL routine at 0x20 (SCTLR.V = 0) or 0xFFFF0020 (SCTLR.V = 1).
 */
	.syntax unified
	.arm
	.section .head, "ax"
	.global _start
_start:
	b	1f			@ 0x00 -> 0x20
	.ascii	"eGON.BT0"		@ 0x04
	.word	0			@ 0x0C checksum (filled by mkegon.py)
	.word	0			@ 0x10 length   (filled by mkegon.py)
	.ascii	"SPL"			@ 0x14
	.byte	1
	.word	0			@ 0x18
	.word	0			@ 0x1C
1:	b	entry			@ 0x20 -> 0x30 (word at 0x24..0x2C are never executed)
	.word	0xe320f000		@ 0x24
	.word	0xe320f000		@ 0x28
	.word	0xe320f000		@ 0x2C

	.section .text.entry, "ax"
	.global entry
entry:					@ 0x30
	mov	r0, sp			@ arg0 = SP BROM gave us (recorded in the result block)
	mov	r1, lr			@ arg1 = LR BROM gave us
	push	{r4-r11, lr}
	mov	r4, sp
	bic	sp, sp, #7		@ AAPCS: 8-byte aligned stack for C
	bl	sdboot_main
	mov	sp, r4			@ back to the BROM's own SP (unchanged for FEL)
	pop	{r4-r11, lr}
	/* ---- identical to fel-sdboot.S _main ---- */
	mrc	p15, 0, r0, c1, c0, 0	@ SCTLR
	tst	r0, #(1 << 13)		@ SCTLR.V
	moveq	lr, #0x00000020		@ BROM_ENTRY_LOW
	ldrne	lr, =0xFFFF0020		@ BROM_ENTRY_HIGH
	bx	lr
	.ltorg
