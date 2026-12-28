/* Internal declarations shared between MOS libc source files. */
#ifndef MOS_LIBC_INTERNAL_H
#define MOS_LIBC_INTERNAL_H
#include <stddef.h>
#include <stdint.h>

struct __mos_thread {
    int tid;
    int detached;
    void* (*fn)(void*);
    void* arg;
    void* ret;
    void* stack;
    size_t stack_size;
    void* tls_mem;
    size_t tls_size;
    void* specific[32];
};

struct __mos_tcb {
    struct __mos_tcb* self;   /* %fs:0 must point to the TCB itself */
    void* dtv;
    struct __mos_thread* thread;
    uint64_t pad0, pad1;
    uint64_t stack_guard;     /* %fs:0x28: GCC stack-protector canary (x86-64 ABI convention) */
    uint64_t pad3, pad4;
};
#if defined(__x86_64__)
_Static_assert(__builtin_offsetof(struct __mos_tcb, stack_guard) == 0x28, "stack guard offset");
#endif

/* The thread pointer the kernel installs (SYS_SET_TLS). x86-64: the TCB itself (%fs:0).
 * AArch64 (TLS variant I): TPIDR_EL0 points at a 16-byte header followed by the TLS block;
 * the header is the last 16 bytes of the TCB, so tp = tcb + 48. */
#if defined(__arm__)
/* ARM (TLS variant I): TPIDRURO points at an 8-byte header, the last 8 bytes of the TCB, followed
 * by the TLS block; user code cannot write TPIDRURO, so SYS_SET_TLS sets it. */
#define __MOS_TP_OFFSET 48 /* the TCB is 56 bytes here: pad4 is the header */
#define __MOS_TP_HEADER 8
static inline struct __mos_tcb* __mos_tcb_self(void) {
    uintptr_t tp;
    __asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(tp));
    return (struct __mos_tcb*)(tp - __MOS_TP_OFFSET);
}
#elif defined(__aarch64__)
#define __MOS_TP_OFFSET 48
#define __MOS_TP_HEADER 16
static inline struct __mos_tcb* __mos_tcb_self(void) {
    uintptr_t tp;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
    return (struct __mos_tcb*)(tp - __MOS_TP_OFFSET);
}
#else
#define __MOS_TP_OFFSET 0
static inline struct __mos_tcb* __mos_tcb_self(void) {
    struct __mos_tcb* t;
    __asm__("movq %%fs:0, %0" : "=r"(t));
    return t;
}
#endif
static inline void* __mos_tp(struct __mos_tcb* t) { return (char*)t + __MOS_TP_OFFSET; }

long __mos_ret(long r);                 /* set errno from a raw syscall result */
size_t __mos_tls_alloc_size(void);
struct __mos_tcb* __mos_tls_init(void* mem);
void __mos_stdio_init(void);
void __mos_stdio_flush_all(void);
void __mos_env_init(void);

/* small futex-based lock used inside libc */
typedef struct { volatile int v; } __mos_lock;
void __mos_lock_acquire(__mos_lock* l);
void __mos_lock_release(__mos_lock* l);

#endif
