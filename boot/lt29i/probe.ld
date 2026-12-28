/* LT29i probe: linked where the bootloader loads a zImage. */
ENTRY(_start)
SECTIONS
{
    . = 0x80208000;
    .text : { *(.text.start) *(.text*) }
    .rodata : { *(.rodata*) }
    .data : { *(.data*) }
    . = ALIGN(8);    /* MMU off: memory is strongly ordered, unaligned accesses fault */
    __bss_start = .;
    .bss : { *(.bss*) *(COMMON) }
    . = ALIGN(8);
    __bss_end = .;
    _end = .;
    /DISCARD/ : { *(.ARM.exidx*) *(.ARM.attributes) *(.comment) }
}
