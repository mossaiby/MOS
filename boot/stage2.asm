; MOS stage 2 bootloader.
; Loaded at 0x7E00 by stage 1 with DL = boot drive.
; A20 -> E820 -> load kernel to 1 MiB -> VBE -> page tables -> long mode -> kernel.
; See docs/BOOT.md.

bits 16
org 0x7E00

COM1            equ 0x3F8
BOOTINFO        equ 0x5000
MMAP_ADDR       equ 0x5100
MMAP_MAX        equ 128
VBE_CTRL        equ 0x6000
VBE_MODE        equ 0x6200
BOUNCE_SEG      equ 0x1000           ; phys 0x10000
BOUNCE_PHYS     equ 0x10000
CHUNK_SECTORS   equ 64               ; 32 KiB per read
KERNEL_PHYS     equ 0x100000
KERNEL_VIRT     equ 0xFFFFFFFF80100000
PT_BASE         equ 0x20000          ; PML4, PDPT_low, PDPT_high, 4x PD

; BootInfo field offsets (include/mos/bootinfo.h)
BI_MAGIC        equ 0
BI_VERSION      equ 4
BI_KSTART       equ 8
BI_KEND         equ 16
BI_MMAP_COUNT   equ 24
BI_MMAP_ESIZE   equ 28
BI_MMAP_ADDR    equ 32
BI_FB_ADDR      equ 40
BI_FB_WIDTH     equ 48
BI_FB_HEIGHT    equ 52
BI_FB_PITCH     equ 56
BI_FB_BPP       equ 60
BI_BOOT_DRIVE   equ 64
BI_FLAGS        equ 68
BI_FONT         equ 72
FONT_ADDR       equ 0x1000

stage2_start:
    jmp s2_entry
    times 4 - ($ - $$) db 0
    db 'MOS2'                       ; offset 4: signature checked by stage 1
; offset 8: locator, patched by tools/mkimage.py
loc_kernel_lba:     dd 64
loc_kernel_sectors: dd 0
loc_vbe_width:      dw 0
loc_vbe_height:     dw 0
loc_vbe_bpp:        dw 32
loc_flags:          dw 0

s2_entry:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    sti
    cld
    mov [boot_drive], dl

    mov si, msg_hello
    call print

    ; clear BootInfo page
    mov di, BOOTINFO
    mov cx, 0x800
    xor ax, ax
    rep stosw
    mov dword [BOOTINFO + BI_MAGIC], 0x42534F4D
    mov dword [BOOTINFO + BI_VERSION], 1
    movzx eax, byte [boot_drive]
    mov [BOOTINFO + BI_BOOT_DRIVE], eax
    movzx eax, word [loc_flags]
    mov [BOOTINFO + BI_FLAGS], eax

    call enable_a20
    call read_e820
    call load_kernel
    call copy_font
    call setup_vbe

    mov si, msg_lm
    call print

    ; ---- enter protected mode ----
    cli
    lgdt [gdt_desc]
    mov eax, cr0
    or eax, 1
    mov cr0, eax
    jmp 0x08:pm32

; ---------------------------------------------------------------- A20
enable_a20:
    call a20_check
    jnc .ok
    mov ax, 0x2401
    int 0x15
    call a20_check
    jnc .ok
    in al, 0x92
    test al, 2
    jnz .after92
    or al, 2
    and al, 0xFE
    out 0x92, al
.after92:
    call a20_check
    jnc .ok
    mov si, msg_a20
    jmp fatal
.ok:
    ret

; CF clear if A20 enabled
a20_check:
    push ds
    push es
    xor ax, ax
    mov ds, ax
    mov ax, 0xFFFF
    mov es, ax
    mov bx, [ds:0x0500]
    mov dx, [es:0x0510]
    mov word [ds:0x0500], 0x1234
    mov word [es:0x0510], 0x4321
    cmp word [ds:0x0500], 0x4321
    mov [ds:0x0500], bx
    mov [es:0x0510], dx
    pop es
    pop ds
    je .off
    clc
    ret
.off:
    stc
    ret

; ---------------------------------------------------------------- E820
read_e820:
    xor ebx, ebx
    mov di, MMAP_ADDR
    xor bp, bp                       ; count
.loop:
    mov dword [di + 20], 1           ; ACPI 3.0 extended attrs: valid
    mov eax, 0xE820
    mov edx, 0x534D4150
    mov ecx, 24
    int 0x15
    jc .done
    cmp eax, 0x534D4150
    jne .done
    cmp ecx, 20
    jb .skip
    cmp dword [di + 8], 0            ; skip zero-length
    jne .keep
    cmp dword [di + 12], 0
    je .skip
.keep:
    inc bp
    add di, 24
    cmp bp, MMAP_MAX
    jae .done
.skip:
    test ebx, ebx
    jnz .loop
.done:
    test bp, bp
    jnz .ok
    mov si, msg_e820
    jmp fatal
.ok:
    movzx eax, bp
    mov [BOOTINFO + BI_MMAP_COUNT], eax
    mov dword [BOOTINFO + BI_MMAP_ESIZE], 24
    mov dword [BOOTINFO + BI_MMAP_ADDR], MMAP_ADDR
    ret

; ---------------------------------------------------------------- unreal mode
; Loads DS/ES with a flat 4 GiB descriptor and returns to real mode.
enter_unreal:
    cli
    push ds
    push es
    lgdt [gdt_desc]
    mov eax, cr0
    or al, 1
    mov cr0, eax
    jmp short .pm
.pm:
    mov bx, 0x10
    mov ds, bx
    mov es, bx
    and al, 0xFE
    mov cr0, eax
    jmp short .rm
.rm:
    pop es
    pop ds
    sti
    ret

; ---------------------------------------------------------------- kernel load
load_kernel:
    mov eax, [loc_kernel_sectors]
    test eax, eax
    jnz .have
    mov si, msg_nokern
    jmp fatal
.have:
    mov [remaining], eax
    mov eax, [loc_kernel_lba]
    mov [cur_lba], eax
    mov dword [dest], KERNEL_PHYS
.next:
    mov eax, [remaining]
    test eax, eax
    jz .loaded
    cmp eax, CHUNK_SECTORS
    jbe .sz
    mov eax, CHUNK_SECTORS
.sz:
    mov [chunk], ax
    mov [dap_count], ax
    mov word [dap_off], 0
    mov word [dap_seg], BOUNCE_SEG
    mov eax, [cur_lba]
    mov [dap_lba], eax
    mov dword [dap_lba + 4], 0
    mov si, dap
    mov ah, 0x42
    mov dl, [boot_drive]
    int 0x13
    jc .err

    call enter_unreal
    ; copy chunk*512 bytes from BOUNCE_PHYS to [dest]
    movzx ecx, word [chunk]
    shl ecx, 7                       ; dwords = sectors*128
    mov esi, BOUNCE_PHYS
    mov edi, [dest]
.copy:
    mov eax, [esi]
    mov [edi], eax
    add esi, 4
    add edi, 4
    dec ecx
    jnz .copy
    mov [dest], edi

    movzx eax, word [chunk]
    add [cur_lba], eax
    sub [remaining], eax
    mov al, '.'
    call putc
    jmp .next
.loaded:
    mov si, msg_crlf
    call print
    call enter_unreal
    mov esi, KERNEL_PHYS
    cmp dword [esi + 8], 'MOSK'
    je .magic_ok
    mov si, msg_kmagic
    jmp fatal
.magic_ok:
    mov dword [BOOTINFO + BI_KSTART], KERNEL_PHYS
    mov eax, [dest]
    mov [BOOTINFO + BI_KEND], eax
    ret
.err:
    mov si, msg_diskerr
    jmp fatal

; ---------------------------------------------------------------- font
; Copy the VGA BIOS 8x16 font (INT 10h AX=1130h BH=06h) to FONT_ADDR.
copy_font:
    push ds
    push es
    push bp
    mov ax, 0x1130
    mov bh, 6
    int 0x10
    mov ax, es
    mov ds, ax
    mov si, bp
    pop bp
    xor ax, ax
    mov es, ax
    mov di, FONT_ADDR
    mov cx, 4096
    rep movsb
    pop es
    pop ds
    mov dword [BOOTINFO + BI_FONT], FONT_ADDR
    ret

; ---------------------------------------------------------------- VBE
setup_vbe:
    cmp word [loc_vbe_width], 0
    je .text
    mov dword [VBE_CTRL], 'VBE2'
    mov ax, 0x4F00
    mov di, VBE_CTRL
    int 0x10
    cmp ax, 0x004F
    jne .fail
    ; mode list far pointer at offset 14
    mov si, [VBE_CTRL + 14]
    mov ax, [VBE_CTRL + 16]
    mov [mode_seg], ax
.mode_loop:
    push ds
    mov ds, [mode_seg]
    mov cx, [si]
    pop ds
    cmp cx, 0xFFFF
    je .fail
    add si, 2
    mov [cur_mode], cx
    push si
    mov ax, 0x4F01
    mov di, VBE_MODE
    int 0x10
    pop si
    cmp ax, 0x004F
    jne .mode_loop
    mov ax, [VBE_MODE]               ; attributes
    and ax, 0x0091                   ; supported, graphics, LFB
    cmp ax, 0x0091
    jne .mode_loop
    mov ax, [VBE_MODE + 18]          ; width
    cmp ax, [loc_vbe_width]
    jne .mode_loop
    mov ax, [VBE_MODE + 20]          ; height
    cmp ax, [loc_vbe_height]
    jne .mode_loop
    movzx ax, byte [VBE_MODE + 25]   ; bpp
    cmp ax, [loc_vbe_bpp]
    jne .mode_loop
    cmp byte [VBE_MODE + 27], 6      ; direct colour
    jne .mode_loop
    ; set mode with LFB
    mov bx, [cur_mode]
    or bx, 0x4000
    mov ax, 0x4F02
    int 0x10
    cmp ax, 0x004F
    jne .fail
    mov eax, [VBE_MODE + 40]         ; PhysBasePtr
    mov [BOOTINFO + BI_FB_ADDR], eax
    movzx eax, word [VBE_MODE + 18]
    mov [BOOTINFO + BI_FB_WIDTH], eax
    movzx eax, word [VBE_MODE + 20]
    mov [BOOTINFO + BI_FB_HEIGHT], eax
    movzx eax, word [VBE_MODE + 16]  ; BytesPerScanLine
    mov [BOOTINFO + BI_FB_PITCH], eax
    movzx eax, byte [VBE_MODE + 25]
    mov [BOOTINFO + BI_FB_BPP], eax
    mov si, msg_vbe
    call serial_print
    ret
.fail:
    mov si, msg_novbe
    call print
.text:
    ret

; ---------------------------------------------------------------- output
; print to BIOS console and COM1
print:
    lodsb
    test al, al
    jz .done
    call putc
    jmp print
.done:
    ret

; serial only (used once a graphics mode is active)
serial_print:
    lodsb
    test al, al
    jz .done
    call serial_putc
    jmp serial_print
.done:
    ret

putc:
    push ax
    push bx
    mov ah, 0x0E
    xor bh, bh
    int 0x10
    pop bx
    pop ax
serial_putc:
    push dx
    push ax
    mov dx, COM1 + 5
.w:
    in al, dx
    test al, 0x20
    jz .w
    pop ax
    mov dx, COM1
    out dx, al
    pop dx
    ret

fatal:
    push si
    mov si, msg_err
    call print
    pop si
    call print
.halt:
    cli
    hlt
    jmp .halt

; ---------------------------------------------------------------- 32-bit
bits 32
pm32:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, 0x7C00

    ; zero 7 page-table pages
    mov edi, PT_BASE
    mov ecx, 7 * 1024
    xor eax, eax
    rep stosd

    ; PML4
    mov dword [PT_BASE + 0], PT_BASE + 0x1000 + 3          ; [0]   -> PDPT_low
    mov dword [PT_BASE + 256 * 8], PT_BASE + 0x1000 + 3    ; [256] -> PDPT_low (direct map)
    mov dword [PT_BASE + 511 * 8], PT_BASE + 0x2000 + 3    ; [511] -> PDPT_high
    ; PDPT_low[0..3] -> PD0..PD3
    mov dword [PT_BASE + 0x1000 + 0],  PT_BASE + 0x3000 + 3
    mov dword [PT_BASE + 0x1000 + 8],  PT_BASE + 0x4000 + 3
    mov dword [PT_BASE + 0x1000 + 16], PT_BASE + 0x5000 + 3
    mov dword [PT_BASE + 0x1000 + 24], PT_BASE + 0x6000 + 3
    ; PDPT_high[510] -> PD0 (kernel: 0xFFFFFFFF80000000 -> phys 0)
    mov dword [PT_BASE + 0x2000 + 510 * 8], PT_BASE + 0x3000 + 3
    ; PD0..PD3: 2048 contiguous 2 MiB entries covering 0..4 GiB
    mov edi, PT_BASE + 0x3000
    xor ecx, ecx
.pd:
    mov eax, ecx
    shl eax, 21
    or eax, 0x83                     ; present, writable, 2 MiB
    mov [edi], eax
    mov eax, ecx
    shr eax, 11
    mov [edi + 4], eax
    add edi, 8
    inc ecx
    cmp ecx, 2048
    jb .pd

    mov eax, cr4
    or eax, (1 << 5)                 ; PAE
    mov cr4, eax
    mov eax, PT_BASE
    mov cr3, eax
    mov ecx, 0xC0000080              ; EFER
    rdmsr
    or eax, (1 << 8) | (1 << 11)     ; LME | NXE
    wrmsr
    mov eax, cr0
    or eax, (1 << 31)                ; PG
    mov cr0, eax
    jmp 0x18:lm64

bits 64
lm64:
    mov ax, 0x20
    mov ds, ax
    mov es, ax
    mov ss, ax
    xor ax, ax
    mov fs, ax
    mov gs, ax
    mov rsp, 0x7C00
    mov edi, BOOTINFO
    mov rax, KERNEL_VIRT
    jmp rax

; ---------------------------------------------------------------- data
align 8
gdt:
    dq 0
    dq 0x00CF9A000000FFFF            ; 0x08 code32
    dq 0x00CF92000000FFFF            ; 0x10 data32 (flat 4 GiB)
    dq 0x00AF9A000000FFFF            ; 0x18 code64
    dq 0x00CF92000000FFFF            ; 0x20 data64
gdt_end:
gdt_desc:
    dw gdt_end - gdt - 1
    dd gdt

align 4
dap:
    db 0x10, 0
dap_count: dw 0
dap_off:   dw 0
dap_seg:   dw 0
dap_lba:   dq 0

boot_drive db 0
remaining  dd 0
cur_lba    dd 0
dest       dd 0
chunk      dw 0
mode_seg   dw 0
cur_mode   dw 0

msg_hello   db "MOS stage2", 13, 10, 0
msg_lm      db "MOS stage2: entering long mode", 13, 10, 0
msg_crlf    db 13, 10, 0
msg_vbe     db "MOS stage2: VBE mode set", 13, 10, 0
msg_novbe   db "MOS stage2: VBE mode unavailable, text mode", 13, 10, 0
msg_err     db "MOS boot error: ", 0
msg_a20     db "A20 enable failed", 13, 10, 0
msg_e820    db "E820 memory map unavailable", 13, 10, 0
msg_nokern  db "kernel size not set (locator)", 13, 10, 0
msg_diskerr db "kernel disk read failed", 13, 10, 0
msg_kmagic  db "kernel magic MOSK missing", 13, 10, 0

times 63 * 512 - ($ - $$) db 0
