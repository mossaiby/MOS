; MOS stage 1 boot sector (MBR).
; Loaded by the BIOS at 0x7C00. Loads stage 2 (LBA 1..63) to 0x7E00 and jumps to it.
; Must fit in 440 bytes: the disk signature and partition table follow.

bits 16
org 0x7C00

STAGE2_ADDR    equ 0x7E00
STAGE2_SECTORS equ 63
COM1           equ 0x3F8

start:
    jmp 0x0000:entry            ; normalise CS:IP
entry:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    sti
    cld
    mov [boot_drive], dl

    ; COM1: 115200 8N1
    mov dx, COM1 + 1
    xor al, al
    out dx, al                  ; IER = 0
    mov dx, COM1 + 3
    mov al, 0x80
    out dx, al                  ; DLAB
    mov dx, COM1
    mov al, 1
    out dx, al                  ; divisor low
    inc dx
    xor al, al
    out dx, al                  ; divisor high
    mov dx, COM1 + 3
    mov al, 3
    out dx, al                  ; 8N1
    mov dx, COM1 + 2
    mov al, 0xC7
    out dx, al                  ; FIFO

    mov si, msg_boot
    call print

    ; INT 13h extensions present?
    mov ah, 0x41
    mov bx, 0x55AA
    mov dl, [boot_drive]
    int 0x13
    jc .noext
    cmp bx, 0xAA55
    jne .noext

    ; read stage 2
    mov si, dap
    mov ah, 0x42
    mov dl, [boot_drive]
    int 0x13
    jc .readerr

    cmp dword [STAGE2_ADDR + 4], 'MOS2'
    jne .badsig

    mov dl, [boot_drive]
    jmp 0x0000:STAGE2_ADDR

.noext:
    mov si, msg_noext
    jmp fatal
.readerr:
    mov si, msg_read
    jmp fatal
.badsig:
    mov si, msg_sig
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

; print NUL-terminated string at DS:SI to BIOS console and COM1
print:
    lodsb
    test al, al
    jz .done
    mov bl, al
    mov ah, 0x0E
    xor bh, bh
    int 0x10
    mov dx, COM1 + 5
.wait:
    in al, dx
    test al, 0x20
    jz .wait
    mov dx, COM1
    mov al, bl
    out dx, al
    jmp print
.done:
    ret

msg_boot  db "MOS stage1", 13, 10, 0
msg_err   db "MOS boot error: ", 0
msg_noext db "no INT13 ext", 13, 10, 0
msg_read  db "stage2 read", 13, 10, 0
msg_sig   db "bad stage2", 13, 10, 0

align 4
dap:
    db 0x10, 0
    dw STAGE2_SECTORS
    dw STAGE2_ADDR, 0
    dq 1

boot_drive db 0

times 440 - ($ - $$) db 0
; 440: disk signature, 444: reserved, 446: partition table (written by mkimage)
times 510 - ($ - $$) db 0
dw 0xAA55
