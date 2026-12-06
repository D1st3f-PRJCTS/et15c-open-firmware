/* Linker script for the ET15C FEL debug monitor (DRAM, after Stage A).
 * Code/rodata at 0x80100000; .bss zeroed by start.S on every exe; no .data allowed, so
 * repeated `exe` without re-uploading the image always starts from identical state. */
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
	ASSERT(SIZEOF(.data) == 0, "no .data allowed: it would not be re-initialised between exe calls")
	ASSERT(_end <= 0x80140000, "debug monitor overlaps the parameter block at 0x80140000")
}
