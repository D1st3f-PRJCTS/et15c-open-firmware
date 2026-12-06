/* Standalone LCD variant of the debug monitor at DRAM 0x80600000 (above the m2 framebuffers
 * 0x80300000..0x80555FFF used by fw/src/fb.c); stack 0x806F0000..0x80700000. */
OUTPUT_ARCH(arm)
ENTRY(_start)
SECTIONS
{
	. = 0x80600000;
	.text : {
		KEEP(*(.text.start))
		*(.text*)
		*(.rodata*)
	}
	.data : { *(.data*) }
	. = ALIGN(4);
	__bss_start = .;
	.bss : { *(.bss*) *(COMMON) }
	. = ALIGN(4);
	__bss_end = .;
	_end = .;
	ASSERT(SIZEOF(.data) == 0, "no .data: bss is zeroed by start_lcd.S, data would not be reloaded")
	ASSERT(_end <= 0x806F0000, "LCD debug image overlaps its stack")
}
