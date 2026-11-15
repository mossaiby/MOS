; Final jump from the UEFI loader into the MOS kernel. Position independent: the loader
; copies these bytes to low memory (identity mapped by the new page tables) and calls
;     handoff(cr3, gdtr, entry, bootinfo)      Microsoft x64 ABI: rcx, rdx, r8, r9
; with interrupts disabled and boot services already exited.
bits 64

handoff:
    mov cr3, rcx                ; MOS page tables: identity 0-4 GiB, direct map, kernel at -2 GiB
    lgdt [rdx]                  ; same descriptors as BIOS stage 2: 0x18 code64, 0x20 data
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
    mov rdi, r9                 ; kernel ABI: RDI = physical address of the BootInfo
    mov esp, 0x7C00             ; a stack in identity-mapped low memory
    xor ebp, ebp
    jmp r8
