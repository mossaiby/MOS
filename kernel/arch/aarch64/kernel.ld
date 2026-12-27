/* MOS AArch64 kernel: linked at KERNEL_VMA, loaded anywhere 4 KiB-aligned (QEMU virt:
 * RAM base + 0x80000 per the Image header; Raspberry Pi: 0x80000). boot.S maps the image. */
OUTPUT_FORMAT(elf64-littleaarch64)
ENTRY(_start)

KERNEL_VMA = 0xFFFFFFFF80000000;
__kernel_size = __kernel_end - __kernel_start;   /* Image header field */

SECTIONS
{
    . = KERNEL_VMA;
    __kernel_start = .;

    .text : {
        KEEP(*(.text.entry))
        *(.text .text.*)
    }

    . = ALIGN(4096);
    .rodata : {
        *(.rodata .rodata.*)
    }

    .init_array : {
        __init_array_start = .;
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))
        KEEP(*(.init_array .ctors))
        __init_array_end = .;
    }

    . = ALIGN(4096);
    .data : {
        *(.data .data.*)
    }
    /* KASLR relocation table, filled in after the link by tools/kaslr_relocs.py */
    . = ALIGN(16);
    .kaslr : {
        __kaslr_start = .;
        BYTE(0)
        /* __kaslr_size: --defsym from the link rule (two links, see kaslr_relocs.py) */
        . = __kaslr_start + (DEFINED(__kaslr_size) ? __kaslr_size : 0x1000);
        __kaslr_end = .;
    }
    . = ALIGN(4096);
    __image_end = .;           /* end of the file (Image) */

    __bss_start = .;
    .bss (NOLOAD) : {
        *(.bss .bss.*)
        *(COMMON)
    }
    . = ALIGN(4096);
    __bss_end = .;
    __kernel_end = .;

    /DISCARD/ : { *(.eh_frame) *(.comment) *(.note*) }
}
