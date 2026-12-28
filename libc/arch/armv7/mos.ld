/* Linker script for MOS user programs: static PIE (static ARMv7 ELF32), linked at 0. The kernel loads
   the image at a random base and applies its relative relocations (.rel.dyn / .relr.dyn). */
OUTPUT_FORMAT(elf32-littlearm)
ENTRY(_start)
SECTIONS
{
    . = SIZEOF_HEADERS;         /* linked at 0 (position-independent: the kernel picks the
                                   base); the headers come first, so no symbol is at 0 */
    .text : { *(.text.startup .text.startup.*) *(.text .text.*) }
    . = ALIGN(4096);
    .rodata : { *(.rodata .rodata.*) }
    .ARM.extab : { *(.ARM.extab* .gnu.linkonce.armextab.*) }
    .ARM.exidx : {              /* the ARM EHABI unwind index the C++ unwinder searches */
        __exidx_start = .;
        *(.ARM.exidx* .gnu.linkonce.armexidx.*)
        __exidx_end = .;
    }
    .eh_frame_hdr : { *(.eh_frame_hdr) }
    .eh_frame : { KEEP(*(.eh_frame)) }
    .gcc_except_table : { *(.gcc_except_table .gcc_except_table.*) }
    .dynsym : { *(.dynsym) }
    .dynstr : { *(.dynstr) }
    .gnu.hash : { *(.gnu.hash) }
    .hash : { *(.hash) }
    .rel.plt : { *(.rel.plt) *(.rel.iplt) }  /* first: the next line would take them */
    .rel.dyn : { *(.rel.dyn) *(.rel.*) }
    .relr.dyn : { *(.relr.dyn) }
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
    .data.rel.ro : { *(.data.rel.ro.local .data.rel.ro.local.*) *(.data.rel.ro .data.rel.ro.*) }
    .dynamic : { *(.dynamic) }
    .got : { *(.got) *(.igot) }
    .got.plt : { *(.got.plt) *(.igot.plt) }
    .data : { *(.data .data.*) }
    .tdata : { __tdata_start = .; *(.tdata .tdata.*) __tdata_end = .; }
    .tbss : { __tbss_start = .; *(.tbss .tbss.*) __tbss_end = .; }
    .bss : { __bss_start = .; *(.bss .bss.*) *(COMMON) __bss_end = .; }
    . = ALIGN(4096);
    __end = .;
    /DISCARD/ : { *(.comment) *(.note*) }
}
