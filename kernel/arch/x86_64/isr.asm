; Interrupt entry stubs. Every vector pushes (error code or 0) and its vector
; number, then jumps to isr_common which builds an arch::InterruptFrame.
bits 64
section .text

extern interrupt_dispatch
extern g_smap_enabled

%macro ISR_NOERR 1
isr_stub_%1:
    push 0
    push %1
    jmp isr_common
%endmacro

%macro ISR_ERR 1
isr_stub_%1:
    push %1
    jmp isr_common
%endmacro

; vectors with CPU-pushed error codes: 8, 10-14, 17, 21, 29, 30
%assign i 0
%rep 256
%if i == 8 || (i >= 10 && i <= 14) || i == 17 || i == 21 || i == 29 || i == 30
    ISR_ERR i
%else
    ISR_NOERR i
%endif
%assign i i+1
%endrep

global isr_common
isr_common:
    ; swap GS if we came from user mode (CS RPL != 0). CS is at [rsp+24].
    test qword [rsp + 24], 3
    jz .k1
    swapgs
.k1:
    cmp byte [abs g_smap_enabled], 0 ; never run handlers with RFLAGS.AC set
    je .k1b
    clac
.k1b:
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    cld
    mov rdi, rsp
    call interrupt_dispatch
global isr_return
isr_return:
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    test qword [rsp + 24], 3
    jz .k2
    swapgs
.k2:
    add rsp, 16                      ; vector + error code
    iretq

section .rodata
global isr_stub_table
isr_stub_table:
%assign i 0
%rep 256
    dq isr_stub_%+i
%assign i i+1
%endrep
