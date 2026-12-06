OUTPUT_ARCH(arm)
ENTRY(_start)
SECTIONS
{
	. = 0x80100000;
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
	ASSERT(SIZEOF(.data) == 0, "no .data allowed: every exe must start from identical state")
	ASSERT(_end <= 0x80140000, "image overlaps the parameter block")
}
