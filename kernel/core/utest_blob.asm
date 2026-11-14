; Embeds the user-mode test program (user/tests/utest.c) for the in-kernel tests.
section .rodata
align 16
global utest_elf_start
global utest_elf_end
utest_elf_start:
    incbin UTEST_ELF
utest_elf_end:
