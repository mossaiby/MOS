// MOS user program entry (AArch64). Stack at entry: [argc][argv...][0][envp...][0][auxv]
    .text
    .globl _start
_start:
    mov     x29, #0
    mov     x30, #0
    ldr     x0, [sp]                // argc
    add     x1, sp, #8              // argv
    add     x2, x1, x0, lsl #3
    add     x2, x2, #8              // envp
    mov     x3, sp
    and     x3, x3, #~15
    mov     sp, x3
    bl      __libc_start
    brk     #0
