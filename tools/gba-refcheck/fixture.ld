ENTRY(_start)
SECTIONS
{
	. = 0x080000C0;
	.text : { *(.text.start) *(.text*) *(.rodata*) }
	.data : { *(.data*) *(.ARM*) }
	.bss 0x03000000 (NOLOAD) : { *(.bss*) *(COMMON) }
	.ewram 0x02000000 (NOLOAD) : { *(.ewram*) }
	/DISCARD/ : { *(.comment) *(.note*) }
}
