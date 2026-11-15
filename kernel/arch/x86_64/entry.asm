; MOS kernel entry point. Stage 2 jumps here in long mode with RDI = phys BootInfo.
bits 64

section .text.entry
global _start
extern kmain
extern __bss_start
extern __bss_end
extern __kernel_size

_start:
    jmp near start64                 ; 5 bytes
    align 8, db 0
    db 'MOSK'                        ; offset 8: checked by the loaders
    dd 2                             ; header version
    dq __kernel_size                 ; offset 16 (v2): bytes from _start to the end of bss

start64:
    cli
    mov rsp, boot_stack_top
    mov r12, rdi
    ; zero BSS
    mov rdi, __bss_start
    mov rcx, __bss_end
    sub rcx, rdi
    xor eax, eax
    rep stosb
    mov rdi, r12
    xor rbp, rbp
    call kmain
.hang:
    cli
    hlt
    jmp .hang

section .bss
align 16
global boot_stack_top
boot_stack:
    resb 32768
boot_stack_top:
