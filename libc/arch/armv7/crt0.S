// MOS user program entry (ARMv7). Stack at entry: [argc][argv...][0][envp...][0][auxv]
    .syntax unified
    .arm
    .text
    .globl _start
    .type _start, %function
_start:
    .fnstart
    .cantunwind
    mov     fp, #0
    mov     lr, #0
    ldr     r0, [sp]                // argc
    add     r1, sp, #4              // argv
    add     r2, r1, r0, lsl #2
    add     r2, r2, #4              // envp
    bic     sp, sp, #15
    bl      __libc_start
    udf     #0
    .fnend
