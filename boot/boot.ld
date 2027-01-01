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
	.data : { *(.data*) *(.bss*) *(COMMON) } > RAM
}

/* Nothing sets variables up before boot_main() */
ASSERT(SIZEOF(.data) == 0, "the boot part has no start-up code for variables")
