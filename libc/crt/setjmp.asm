; setjmp/longjmp for MOS libc. jmp_buf: rbx rbp r12 r13 r14 r15 rsp rip
bits 64
section .text
global setjmp
global longjmp
global __mos_sigreturn
global _setjmp
global _longjmp
; Signal handlers return here (installed as sa_restorer by sigaction()): rsp points at the
; mos_ucontext pushed by the kernel, which SYS_SIGRETURN (57) restores.
__mos_sigreturn:
    mov eax, 57
    syscall
    ud2

setjmp:
_setjmp:
    mov [rdi], rbx
    mov [rdi + 8], rbp
    mov [rdi + 16], r12
    mov [rdi + 24], r13
    mov [rdi + 32], r14
    mov [rdi + 40], r15
    lea rdx, [rsp + 8]
    mov [rdi + 48], rdx
    mov rdx, [rsp]
    mov [rdi + 56], rdx
    xor eax, eax
    ret
longjmp:
_longjmp:
    mov eax, esi
    test eax, eax
    jnz .nz
    inc eax
.nz:
    mov rbx, [rdi]
    mov rbp, [rdi + 8]
    mov r12, [rdi + 16]
    mov r13, [rdi + 24]
    mov r14, [rdi + 32]
    mov r15, [rdi + 40]
    mov rsp, [rdi + 48]
    jmp [rdi + 56]
