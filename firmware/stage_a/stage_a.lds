/* Linker script for Stage A FEL DRAM/clock bring-up payload.
 * Runs in F1C100s BROM-free SRAM window 0x8800..0x9FFF; result struct at 0xA000;
 * private stack grows down from 0xAC00. Never touches 0x0000..0x7FFF or 0xB400. */
OUTPUT_ARCH(arm)
ENTRY(_start)
SECTIONS
{
	. = 0x00008800;
	.text : {
		KEEP(*(.text.start))
		*(.text*)
		*(.rodata*)
		*(.data*)
	}
	. = ALIGN(4);
	.bss : { *(.bss*) *(COMMON) }
	_end = .;
	ASSERT(SIZEOF(.bss) == 0, "no .bss allowed in FEL SRAM payload")
	ASSERT(_end <= 0x0000A000, "Stage A payload exceeds 0x8800..0xA000 window")
}
