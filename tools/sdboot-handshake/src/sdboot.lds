/* Linked to run at 0x0000 (BROM loads the eGON image to SRAM 0x0). 8 KiB image; code must stay
 * well below 0x1C00 (BROM/FEL IRQ stack zone, see sunxi-tools soc_info.c f1c100s swap table). */
OUTPUT_ARCH(arm)
ENTRY(_start)
SECTIONS
{
	. = 0x0000;
	.head : { KEEP(*(.head)) }
	. = 0x0030;
	.text : {
		KEEP(*(.text.entry))
		*(.text*)
		*(.rodata*)
		*(.data*)
	}
	. = ALIGN(4);
	.bss : { *(.bss*) *(COMMON) }
	_end = .;
	ASSERT(SIZEOF(.bss) == 0, "no .bss allowed (image is not zeroed / working data lives on the stack)")
	ASSERT(_end <= 0x1800, "image too big (must stay below 0x1800)")
	/DISCARD/ : { *(.ARM.exidx*) *(.ARM.attributes) *(.comment) *(.note*) *(.gnu*) }
}
