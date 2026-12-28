/* Raw MOS system call wrappers (user space). See include/mos/syscall.h for the ABI. */
#ifndef MOS_USYS_H
#define MOS_USYS_H
#include <mos/syscall.h>

#if defined(__aarch64__)
static inline long __mos_syscall6(long n, long a0, long a1, long a2, long a3, long a4, long a5) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    register long x5 __asm__("x5") = a5;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return x0;
}
#elif defined(__arm__) && defined(__TINYC__)
/* ARMv7 with TinyCC, which cannot bind variables to r4, r5 and r7: a function in libc */
long __mos_syscall6(long n, long a0, long a1, long a2, long a3, long a4, long a5);
#elif defined(__arm__)
/* ARMv7: the number in r7, arguments in r0-r5, the result in r0 */
static inline long __mos_syscall6(long n, long a0, long a1, long a2, long a3, long a4, long a5) {
    register long r7 __asm__("r7") = n;
    register long r0 __asm__("r0") = a0;
    register long r1 __asm__("r1") = a1;
    register long r2 __asm__("r2") = a2;
    register long r3 __asm__("r3") = a3;
    register long r4 __asm__("r4") = a4;
    register long r5 __asm__("r5") = a5;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r7), "r"(r1), "r"(r2), "r"(r3), "r"(r4), "r"(r5) : "memory");
    return r0;
}
#else
static inline long __mos_syscall6(long n, long a0, long a1, long a2, long a3, long a4, long a5) {
    long r;
    register long r10 __asm__("r10") = a3;
    register long r8 __asm__("r8") = a4;
    register long r9 __asm__("r9") = a5;
    __asm__ volatile("syscall"
                     : "=a"(r)
                     : "a"(n), "D"(a0), "S"(a1), "d"(a2), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}
#endif
#define mos_syscall0(n) __mos_syscall6((n), 0, 0, 0, 0, 0, 0)
#define mos_syscall1(n, a) __mos_syscall6((n), (long)(a), 0, 0, 0, 0, 0)
#define mos_syscall2(n, a, b) __mos_syscall6((n), (long)(a), (long)(b), 0, 0, 0, 0)
#define mos_syscall3(n, a, b, c) __mos_syscall6((n), (long)(a), (long)(b), (long)(c), 0, 0, 0)
#define mos_syscall4(n, a, b, c, d) __mos_syscall6((n), (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)
#define mos_syscall5(n, a, b, c, d, e) __mos_syscall6((n), (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), 0)
#define mos_syscall6(n, a, b, c, d, e, f) __mos_syscall6((n), (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))

#endif
