/* MOS kernel linker script: loaded at phys 1 MiB, runs at 0xFFFFFFFF80100000. */
OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start)

KERNEL_VMA = 0xFFFFFFFF80000000;
__kernel_size = __kernel_end - (KERNEL_VMA + 0x100000); /* header field for the loaders */

SECTIONS
{
    . = KERNEL_VMA + 0x100000;
    __kernel_start = .;

    .text : AT(ADDR(.text) - KERNEL_VMA) {
        KEEP(*(.text.entry))
        *(.text .text.*)
    }

    . = ALIGN(4096);
    .rodata : AT(ADDR(.rodata) - KERNEL_VMA) {
        *(.rodata .rodata.*)
    }

    .init_array : AT(ADDR(.init_array) - KERNEL_VMA) {
        __init_array_start = .;
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))
        KEEP(*(.init_array .ctors))
        __init_array_end = .;
    }

    . = ALIGN(4096);
    .data : AT(ADDR(.data) - KERNEL_VMA) {
        *(.data .data.*)
    }

    /* KASLR relocation table, filled in after the link by tools/kaslr_relocs.py */
    . = ALIGN(16);
    .kaslr : AT(ADDR(.kaslr) - KERNEL_VMA) {
        __kaslr_start = .;
        BYTE(0)
        /* __kaslr_size: --defsym from the link rule (two links, see kaslr_relocs.py) */
        . = __kaslr_start + (DEFINED(__kaslr_size) ? __kaslr_size : 0x1000);
        __kaslr_end = .;
    }

    . = ALIGN(4096);
    __bss_start = .;
    .bss : AT(ADDR(.bss) - KERNEL_VMA) {
        *(.bss .bss.*)
        *(COMMON)
    }
    . = ALIGN(4096);
    __bss_end = .;
    __kernel_end = .;

    /DISCARD/ : { *(.eh_frame) *(.comment) *(.note*) }
}
