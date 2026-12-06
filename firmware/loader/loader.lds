OUTPUT_ARCH(arm)
ENTRY(_start)
SECTIONS
{
	. = 0x80010000;
	.text : { KEEP(*(.text.start)) *(.text*) }
	. = ALIGN(4);
	.rodata : { *(.rodata*) }
	. = ALIGN(4);
	.data : { *(.data*) }
	. = ALIGN(4);
	__bss_start = .;
	.bss : { *(.bss*) *(COMMON) }
	. = ALIGN(4);
	__bss_end = .;
	_end = .;
	ASSERT(_end <= 0x80070000, "loader too large")
	ASSERT(SIZEOF(.text) + SIZEOF(.rodata) + SIZEOF(.data) <= 96 * 1024, "loader image > 96 KiB (LBA 64..255)")
}
