/* Raw MOS system call wrappers (user space). See include/mos/syscall.h for the ABI. */
#ifndef MOS_USYS_H
#define MOS_USYS_H
#include <mos/syscall.h>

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
#define mos_syscall0(n) __mos_syscall6((n), 0, 0, 0, 0, 0, 0)
#define mos_syscall1(n, a) __mos_syscall6((n), (long)(a), 0, 0, 0, 0, 0)
#define mos_syscall2(n, a, b) __mos_syscall6((n), (long)(a), (long)(b), 0, 0, 0, 0)
#define mos_syscall3(n, a, b, c) __mos_syscall6((n), (long)(a), (long)(b), (long)(c), 0, 0, 0)
#define mos_syscall4(n, a, b, c, d) __mos_syscall6((n), (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)
#define mos_syscall5(n, a, b, c, d, e) __mos_syscall6((n), (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), 0)
#define mos_syscall6(n, a, b, c, d, e, f) __mos_syscall6((n), (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))

#endif
