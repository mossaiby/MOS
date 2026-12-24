; Final jump from the UEFI loader into the MOS kernel. Position independent: the loader
; copies these bytes to low memory (identity mapped by the new page tables) and calls
;     handoff(Handoff* p)        Microsoft x64 ABI: rcx = p (below 1 MiB, see loader.c)
; with interrupts disabled and boot services already exited. The firmware's stack may be
; anywhere, so the stub switches to its own stack before using it.
bits 64

%define H_CR3      0
%define H_ENTRY    8
%define H_BOOTINFO 16
%define H_STACK    24
%define H_SRC      32
%define H_DST      40
%define H_LEN      48
%define H_ZERO     56
%define H_GDTR     64

handoff:
    mov rbx, rcx
    mov rax, [rbx + H_CR3]
    mov cr3, rax                ; MOS page tables: identity 0-4 GiB, direct map, kernel at -2 GiB
    mov rsp, [rbx + H_STACK]
    lgdt [rbx + H_GDTR]         ; same descriptors as BIOS stage 2: 0x18 code64, 0x20 data
    mov ax, 0x20
    mov ds, ax
    mov es, ax
    mov ss, ax
    xor eax, eax
    mov fs, ax
    mov gs, ax
    push qword 0x18             ; reload CS with a far return
    lea rax, [rel .cs_loaded]
    push rax
    retfq
.cs_loaded:
    ; staged kernel: move it to its link address (memmove), then clear its bss
    mov rcx, [rbx + H_LEN]
    test rcx, rcx
    jz .go
    mov rsi, [rbx + H_SRC]
    mov rdi, [rbx + H_DST]
    cmp rdi, rsi
    jbe .forward
    lea rsi, [rsi + rcx - 1]    ; destination above the source: copy backwards
    lea rdi, [rdi + rcx - 1]
    std
    rep movsb
    cld
    jmp .zero
.forward:
    cld
    rep movsb
.zero:
    mov rdi, [rbx + H_DST]
    add rdi, [rbx + H_LEN]
    mov rcx, [rbx + H_ZERO]
    xor eax, eax
    rep stosb
.go:
    mov rdi, [rbx + H_BOOTINFO] ; kernel ABI: RDI = physical address of the BootInfo
    xor ebp, ebp
    jmp [rbx + H_ENTRY]
