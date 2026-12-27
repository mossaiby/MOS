; Padding for the large-kernel boot test (x86_64-pc `make pad-image`, tests/run_tests.py).
; Linked after the normal kernel objects into a second kernel (kernel-pad.bin), it makes the
; flat image about 2 MiB: PAD_KB KiB of read-only filler at the end of .rodata, then at the
; end of .data NWORDS 64-bit words that hold image addresses (each one needs a KASLR
; relocation, so the table grows too). At boot the kernel checks every word and every
; filler byte (kpad_check, kernel/arch/x86_64/vmm.cpp): a short read by stage 2 or a missed
; relocation shows up as a bad count.
bits 64

section .rodata
align 4096
global kpad_blob
kpad_blob:
    times PAD_KB * 128 dq 0x5A5A5A5A5A5A5A5A
kpad_blob_end:

section .data
align 8
global kpad_nwords, kpad_blob_size, kpad_words
kpad_nwords:    dq NWORDS
kpad_blob_size: dq kpad_blob_end - kpad_blob
kpad_words:
%assign i 0
%rep NWORDS
    dq kpad_blob + (i % 4096) * 8
%assign i i+1
%endrep
