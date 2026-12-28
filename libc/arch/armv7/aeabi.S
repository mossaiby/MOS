// ARM run-time ABI memory helpers. Clang lowers memory builtins (struct copies, zeroing) to these
// on armv7; on Linux they come from the C library. The kernel has its own copy in vectors.S.
// Weak: tcc's libtcc1.a (armeabi.c) defines some of them too, and a program tcc links may pull in both.
    .syntax unified
    .arm
    .text

    .weak __aeabi_memcpy, __aeabi_memcpy4, __aeabi_memcpy8
    .type __aeabi_memcpy, %function
__aeabi_memcpy:
__aeabi_memcpy4:
__aeabi_memcpy8:
    b       memcpy

    .weak __aeabi_memmove, __aeabi_memmove4, __aeabi_memmove8
    .type __aeabi_memmove, %function
__aeabi_memmove:
__aeabi_memmove4:
__aeabi_memmove8:
    b       memmove

// __aeabi_memset(dest, n, c) -> memset(dest, c, n)
    .weak __aeabi_memset, __aeabi_memset4, __aeabi_memset8
    .type __aeabi_memset, %function
__aeabi_memset:
__aeabi_memset4:
__aeabi_memset8:
    mov     r3, r1
    mov     r1, r2
    mov     r2, r3
    b       memset

// __aeabi_memclr(dest, n) -> memset(dest, 0, n)
    .weak __aeabi_memclr, __aeabi_memclr4, __aeabi_memclr8
    .type __aeabi_memclr, %function
__aeabi_memclr:
__aeabi_memclr4:
__aeabi_memclr8:
    mov     r2, r1
    mov     r1, #0
    b       memset

    .section .note.GNU-stack, "", %progbits
