// The built-in Raspberry Pi 3 device tree (tools/mkdtb.py), for loaders that pass none.
    .section .rodata
    .balign 8
    .globl mos_rpi3_dtb
mos_rpi3_dtb:
    .incbin RPI3_DTB
