/* Linker script for MOS user programs (static AArch64 ELF, loaded at 4 MiB). */
OUTPUT_FORMAT(elf64-littleaarch64)
ENTRY(_start)
SECTIONS
{
    . = 0x400000;
    .text : { *(.text.startup .text.startup.*) *(.text .text.*) }
    . = ALIGN(4096);
    .rodata : { *(.rodata .rodata.*) }
    .eh_frame_hdr : { *(.eh_frame_hdr) }
    .eh_frame : { KEEP(*(.eh_frame)) }
    .gcc_except_table : { *(.gcc_except_table .gcc_except_table.*) }
    . = ALIGN(4096);
    .init_array : {
        __init_array_start = .;
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))
        KEEP(*(.init_array .ctors))
        __init_array_end = .;
    }
    .fini_array : {
        __fini_array_start = .;
        KEEP(*(SORT_BY_INIT_PRIORITY(.fini_array.*)))
        KEEP(*(.fini_array .dtors))
        __fini_array_end = .;
    }
    .data : { *(.data .data.*) }
    .tdata : { __tdata_start = .; *(.tdata .tdata.*) __tdata_end = .; }
    .tbss : { __tbss_start = .; *(.tbss .tbss.*) __tbss_end = .; }
    .bss : { __bss_start = .; *(.bss .bss.*) *(COMMON) __bss_end = .; }
    . = ALIGN(4096);
    __end = .;
    /DISCARD/ : { *(.comment) *(.note*) }
}
