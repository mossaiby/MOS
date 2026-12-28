// setjmp/longjmp and the signal restorer for MOS libc (ARMv7, hard-float ABI).
// jmp_buf: r4..r11, sp, lr at 0 (40 bytes), d8..d15 at 40 (64 bytes).
    .syntax unified
    .arm
    .fpu    vfpv3
    .text
    .globl setjmp, _setjmp, longjmp, _longjmp, __mos_sigreturn

// Signal handlers return here (lr = sa_restorer): sp points at the mos_ucontext the kernel
// pushed, which SYS_SIGRETURN (57) restores.
    .type __mos_sigreturn, %function
__mos_sigreturn:
    mov     r7, #57
    svc     #0
    udf     #0

    .type setjmp, %function
    .type _setjmp, %function
setjmp:
_setjmp:
    mov     ip, r0
    stmia   ip!, {r4-r11}
    str     sp, [ip], #4
    str     lr, [ip], #4
    vstmia  ip, {d8-d15}
    mov     r0, #0
    bx      lr

    .type longjmp, %function
    .type _longjmp, %function
longjmp:
_longjmp:
    mov     ip, r0
    ldmia   ip!, {r4-r11}
    ldr     sp, [ip], #4
    ldr     lr, [ip], #4
    vldmia  ip, {d8-d15}
    movs    r0, r1
    moveq   r0, #1
    bx      lr
