; Embeds the assembled AP trampoline (built from ap_trampoline.s16).
section .rodata
global ap_trampoline_start
global ap_trampoline_end
ap_trampoline_start:
    incbin AP_TRAMPOLINE_BIN
ap_trampoline_end:
