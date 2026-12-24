; MOS user program entry. Stack at entry: [argc][argv...][0][envp...][0][auxv]
bits 64
section .text
global _start
extern __libc_start
_start:
    xor rbp, rbp
    mov rdi, [rsp]              ; argc
    lea rsi, [rsp + 8]          ; argv
    lea rdx, [rsi + rdi * 8 + 8]; envp
    and rsp, -16
    call __libc_start
    ud2
