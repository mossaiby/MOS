; MOS kernel entry point. Stage 2 jumps here in long mode with RDI = phys BootInfo.
;
; KASLR: the loaders map physical 0..1 GiB at 0xFFFFFFFF80000000 and jump to the
; kernel at its link address. Before anything else runs, kaslr_setup picks a random
; 2 MiB-aligned slot in the top GiB (0xFFFFFFFFC0000000 + k * 2 MiB), adds the slide
; to every absolute image address recorded in .kaslr (tools/kaslr_relocs.py), maps the
; image there and the kernel continues at the randomized address. Until then only
; RIP-relative addressing is used.
bits 64
default rel

KERNEL_VMA      equ 0xFFFFFFFF80000000
DIRECT_MAP_BASE equ 0xFFFF800000000000
KASLR_MAGIC     equ 0x434C524B         ; 'KRLC'

section .text.entry
global _start
extern kmain
extern __bss_start
extern __bss_end
extern __kernel_end
extern __kernel_size
extern __kaslr_start
extern g_kernel_slide

_start:
    jmp near start64                 ; 5 bytes
    align 8, db 0
    db 'MOSK'                        ; offset 8: checked by the loaders
    dd 2                             ; header version
    dq __kernel_size                 ; offset 16 (v2): bytes from _start to the end of bss

start64:
    cli
    lea rsp, [boot_stack_top]
    mov r12, rdi
    ; zero BSS
    lea rdi, [__bss_start]
    lea rcx, [__bss_end]
    sub rcx, rdi
    xor eax, eax
    rep stosb
    call kaslr_setup                 ; rax = slide (0: not randomized)
    lea rdx, [high_entry]
    add rdx, rax
    jmp rdx                          ; continue at the randomized address

high_entry:
    mov rsp, boot_stack_top          ; absolute: relocated, so the stack's new address
    mov rdi, r12
    xor rbp, rbp
    call kmain
.hang:
    cli
    hlt
    jmp .hang

; Returns the slide in rax. Clobbers rbx, rcx, rdx, rsi, rdi, r8-r11.
kaslr_setup:
    lea rsi, [__kaslr_start]
    cmp dword [rsi], KASLR_MAGIC
    jne .off
    ; slots: k such that the image (1 MiB + size) fits below the top 2 MiB
    lea rax, [__kernel_end]
    lea rcx, [_start]
    sub rax, rcx
    add rax, 0x100000 + 0x1FFFFF
    shr rax, 21                      ; 2 MiB pages the image needs
    mov r10, 511
    sub r10, rax                     ; number of slots
    jbe .off
    ; entropy: RDRAND when the CPU has it, mixed with the time-stamp counter
    rdtsc
    shl rdx, 32
    or rax, rdx
    mov r8, rax
    push rbx
    mov eax, 1
    cpuid
    pop rbx
    bt ecx, 30
    jnc .mix
    mov ecx, 10
.rdrand:
    rdrand rax
    jc .got
    loop .rdrand
    jmp .mix
.got:
    xor r8, rax
.mix:
    mov rax, r8                      ; fold the high bits in (the TSC's low bits vary most)
    shr rax, 29
    xor rax, r8
    mov rcx, 0x9E3779B97F4A7C15
    imul rax, rcx
    shr rax, 32
    xor edx, edx
    div r10                          ; rdx = k
    mov r9, rdx
    add r9, 512
    shl r9, 21                       ; slide = 1 GiB + k * 2 MiB
    ; relocate: add the slide to each recorded word (written through the boot mapping)
    lea rbx, [_start]
    mov ecx, [rsi + 4]               ; 64-bit words
    mov edx, [rsi + 8]               ; 32-bit sign-extended words
    lea r8, [rsi + 16]
.r64:
    test ecx, ecx
    jz .r32
    mov eax, [r8]
    add [rbx + rax], r9
    add r8, 4
    dec ecx
    jmp .r64
.r32:
    test edx, edx
    jz .map
    mov eax, [r8]
    add [rbx + rax], r9d
    add r8, 4
    dec edx
    jmp .r32
.map:
    ; boot_pd: VA 0xFFFFFFFFC0000000 + j * 2 MiB -> phys (j - k) * 2 MiB for j >= k
    lea rdi, [boot_pd]
    mov r11, rdi
    mov rax, KERNEL_VMA
    sub r11, rax                     ; physical address of boot_pd
    mov rax, r9
    shr rax, 21
    sub rax, 512                     ; k
    xor ecx, ecx
.pd:
    xor edx, edx
    cmp rcx, rax
    jb .pd_set
    mov rdx, rcx
    sub rdx, rax
    shl rdx, 21
    or rdx, 0x83                     ; present, writable, 2 MiB
.pd_set:
    mov [rdi + rcx * 8], rdx
    inc ecx
    cmp ecx, 512
    jb .pd
    ; PML4[511] -> PDPT; PDPT[511] = boot_pd (tables reached through the direct map)
    mov rax, cr3
    and rax, ~0xFFF
    mov rdx, DIRECT_MAP_BASE
    add rax, rdx
    mov rax, [rax + 511 * 8]
    and rax, ~0xFFF
    mov rcx, 0x000FFFFFFFFFF000
    and rax, rcx
    add rax, rdx
    or r11, 3
    mov [rax + 511 * 8], r11
    mov rax, cr3                     ; flush; also serializes after patching code
    mov cr3, rax
    lea rax, [g_kernel_slide]
    mov [rax], r9                    ; the old and new address share the physical page
    mov rax, r9
    ret
.off:
    xor eax, eax
    ret

section .bss
align 4096
boot_pd:
    resb 4096
align 16
global boot_stack_top
boot_stack:
    resb 32768
boot_stack_top:
