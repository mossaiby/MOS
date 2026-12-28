// LT29i probe entry. The bootloader enters a Linux zImage at its load address in SVC mode with
// the MMU and data cache off: r0 = 0, r1 = machine type, r2 = ATAG list (or device tree).
// The header matches a zImage (magic at +0x24) in case the bootloader checks it.
    .syntax unified
    .arm
    .section .text.start, "ax"
    .globl _start
_start:
    .rept 8
    mov     r0, r0
    .endr
    b       1f
    .word   0x016F2818              // zImage magic
    .word   _start                  // load address
    .word   _end                    // end of the image
1:  cpsid   aif
    ldr     r4, =__bss_start        // the bootloader loads only the file: clear .bss
    ldr     r5, =__bss_end
    mov     r6, #0
3:  cmp     r4, r5
    strlo   r6, [r4], #4
    blo     3b
    ldr     sp, =stack_top
    ldr     r3, =boot_regs
    stmia   r3, {r0, r1, r2}
    mrs     r0, cpsr
    str     r0, [r3, #12]
    bl      probe_main
2:  wfi
    b       2b

    .bss
    .balign 8
    .space  16384
stack_top:
