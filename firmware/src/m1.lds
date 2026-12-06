/* Linker script for Milestone 1 application (m1.bin) at DRAM 0x80080000.
 * Matches stock app load address; leaves 0x80000000..0x8007FFFF for bootloader
 * compatibility and places MMU TTB at 0x80200000, FBs at 0x80300000/0x80350000. */
OUTPUT_ARCH(arm)
ENTRY(_start)
SECTIONS
{
	. = 0x80080000;
	.text : {
		KEEP(*(.text.start))
		*(.text*)
	}
	. = ALIGN(4);
	.rodata : {
		*(.rodata*)
	}
	. = ALIGN(4);
	.data : {
		*(.data*)
	}
	. = ALIGN(4);
	__bss_start = .;
	.bss : {
		*(.bss*)
		*(COMMON)
	}
	. = ALIGN(4);
	__bss_end = .;
	_end = .;

	ASSERT(_end <= 0x80200000, "m1 image overlaps MMU TTB at 0x80200000")
}
