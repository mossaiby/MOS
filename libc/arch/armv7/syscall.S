// __mos_syscall6(n, a0, a1, a2, a3, a4, a5) as a function, for TinyCC (<mos/usys.h>): its ARM
// back end cannot bind variables to r4, r5 and r7, so it cannot use the inline version clang does.
// The AAPCS passes n, a0, a1 and a2 in r0-r3 and a3, a4 and a5 on the stack; the kernel takes the
// number in r7 and the arguments in r0-r5.
    .syntax unified
    .arm
    .text

    .globl __mos_syscall6
    .type __mos_syscall6, %function
__mos_syscall6:
    push    {r4, r5, r7, lr}
    mov     r7, r0
    mov     r0, r1
    mov     r1, r2
    mov     r2, r3
    ldr     r3, [sp, #16]
    ldr     r4, [sp, #20]
    ldr     r5, [sp, #24]
    svc     #0
    pop     {r4, r5, r7, pc}
    .size __mos_syscall6, . - __mos_syscall6

    .section .note.GNU-stack, "", %progbits
