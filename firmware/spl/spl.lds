/* SPL linked at SRAM 0 (BROM loads the eGON image there). Image <= 0x2000 bytes; .bss lives at 0x3000
 * (outside the image, zeroed by start.S); the BROM stack (SP ~0x6F10) is far above. */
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
	_text_end = .;
	. = 0x3000;
	__bss_start = .;
	.bss : { *(.bss*) *(COMMON) }
	. = ALIGN(4);
	__bss_end = .;
	ASSERT(_text_end <= 0x2000, "SPL code does not fit the 8 KiB image")
	ASSERT(__bss_end <= 0x3800, "bss too big")
	/DISCARD/ : { *(.ARM.exidx*) *(.comment) *(.note*) *(.gnu*) }
}
