/* The boot part's own program; BOOT_START and RRPTR_START come from
 * scripts/boot_part.py */

MEMORY
{
	FLASH (rx) : ORIGIN = BOOT_START, LENGTH = RRPTR_START - BOOT_START
	RAM (rwx)  : ORIGIN = 0x20006000, LENGTH = 0x20040000 - 0x20006000
}

ENTRY(boot_main)

SECTIONS
{
	.text : { KEEP(*(.vectors)) *(.text*) *(.rodata*) } > FLASH
	.ARM.exidx : { *(.ARM.exidx*) } > FLASH
	.data : { *(.data*) } > RAM AT > FLASH
	.bss (NOLOAD) : ALIGN(4)
	{
		__bss_start = .;
		*(.bss*) *(COMMON)
		. = ALIGN(4);
		__bss_end = .;
	} > RAM
}

/* boot_main() clears .bss, and that is all */
ASSERT(SIZEOF(.data) == 0, "the boot part cannot have variables with a starting value")
