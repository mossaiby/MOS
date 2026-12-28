/* MOS ARMv7 kernel: linked at KERNEL_VMA, loaded anywhere 4 KiB-aligned in the first GiB of RAM
 * (QEMU virt -kernel: RAM base + 0x10000; Android boot images: RAM base + 0x8000). boot.S maps
 * the image; the code before the MMU is on runs position-independent. */
OUTPUT_FORMAT(elf32-littlearm)
ENTRY(_start)

KERNEL_VMA = 0xF0000000;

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
    .ARM.exidx : { *(.ARM.exidx*) }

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
    . = ALIGN(4096);
    __image_end = .;           /* end of the file (zImage) */
    __zimage_size = __image_end - __kernel_start;

    __bss_start = .;
    .bss (NOLOAD) : {
        *(.bss .bss.*)
        *(COMMON)
    }
    . = ALIGN(4096);
    __bss_end = .;
    __kernel_end = .;

    ASSERT(__kernel_end - __kernel_start <= 0x1000000, "the kernel image must fit in 16 MiB (boot.S maps 8 L3 tables)")

    /DISCARD/ : { *(.eh_frame) *(.comment) *(.note*) *(.ARM.attributes) }
}
