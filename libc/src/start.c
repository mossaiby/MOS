/* Program start-up: TLS, environment, constructors, exit handling. */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
#include <mos/mos.h>
#include <mos/usys.h>
#include "libc_internal.h"

char** environ;
static char* g_empty_env[1];

extern void (*__init_array_start[])(void);
extern void (*__init_array_end[])(void);
extern void (*__fini_array_start[])(void);
extern void (*__fini_array_end[])(void);
extern int main(int argc, char** argv, char** envp);

/* ---- thread-local storage (x86-64 variant II: data block just below the TCB) */
static const void* g_tls_image;
static size_t g_tls_filesz, g_tls_memsz, g_tls_align = 16; /* g_tls_align: alignment of tp */
static size_t g_tls_seg_align = 1; /* PT_TLS p_align: the linker rounds the block to this */

#if defined(__arm__)
typedef struct {
    uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
} elf_phdr; /* ELF32 */
#else
typedef struct {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
} elf_phdr;
#endif

static size_t tls_block_size(void) {
    size_t a = g_tls_seg_align;
    return (g_tls_memsz + a - 1) & ~(a - 1);
}

#if defined(__aarch64__) || defined(__arm__)
/* TLS variant I: [TCB (tp = tcb + __MOS_TP_OFFSET)][TLS block at tp + align_up(H, p_align)], where
   H is the ABI's thread-pointer header: 16 bytes on AArch64, 8 on ARM */
static size_t tls_tp_align(void) { return g_tls_align > 16 ? g_tls_align : 16; }
static size_t tls_data_offset(void) {
    return (__MOS_TP_HEADER + g_tls_seg_align - 1) & ~(g_tls_seg_align - 1);
}
size_t __mos_tls_alloc_size(void) {
    return sizeof(struct __mos_tcb) + tls_tp_align() + tls_data_offset() + tls_block_size();
}
#if defined(__arm__)
/* General-dynamic TLS accesses (GCC's prebuilt libsupc++ uses them; lld does not relax them to
   local-exec on ARM) call this with a GOT pair {module, offset}. A static program has one module,
   so the variable is at the start of its TLS block plus the offset. */
typedef struct { unsigned long module, offset; } tls_index;
void* __tls_get_addr(tls_index* ti) {
    return (char*)__builtin_thread_pointer() + tls_data_offset() + ti->offset;
}
#endif

struct __mos_tcb* __mos_tls_init(void* mem) {
    size_t a = tls_tp_align();
    uintptr_t tp = ((uintptr_t)mem + __MOS_TP_OFFSET + a - 1) & ~(uintptr_t)(a - 1);
    unsigned char* data = (unsigned char*)(tp + tls_data_offset());
    size_t sz = tls_block_size();
    if (g_tls_filesz) memcpy(data, g_tls_image, g_tls_filesz);
    memset(data + g_tls_filesz, 0, sz - g_tls_filesz);
    struct __mos_tcb* tcb = (struct __mos_tcb*)(tp - __MOS_TP_OFFSET);
    memset(tcb, 0, sizeof *tcb);
    tcb->self = tcb;
    tcb->stack_guard = 0x5e4d6f53a9c3d217ull ^ (uintptr_t)tcb;
    return tcb;
}
#else
size_t __mos_tls_alloc_size(void) { return tls_block_size() + sizeof(struct __mos_tcb) + g_tls_align; }

/* Initialise TLS inside `mem` (size __mos_tls_alloc_size()); returns thread pointer. */
struct __mos_tcb* __mos_tls_init(void* mem) {
    size_t sz = tls_block_size();
    uintptr_t tp = ((uintptr_t)mem + sz + g_tls_align - 1) & ~(uintptr_t)(g_tls_align - 1);
    unsigned char* data = (unsigned char*)(tp - sz);
    if (g_tls_filesz) memcpy(data, g_tls_image, g_tls_filesz);
    memset(data + g_tls_filesz, 0, sz - g_tls_filesz);
    struct __mos_tcb* tcb = (struct __mos_tcb*)tp;
    memset(tcb, 0, sizeof *tcb);
    tcb->self = tcb;
    tcb->stack_guard = 0x5e4d6f53a9c3d217ull ^ (uintptr_t)tcb;
    return tcb;
}
#endif

static struct __mos_thread g_main_thread;
uintptr_t __mos_image_start, __mos_image_end, __mos_eh_frame_hdr; /* for the C++ unwinder */
/* the program headers, for dl_iterate_phdr (glibc_compat.c) */
const void* __mos_phdr;
uintptr_t __mos_phnum, __mos_load_bias;

static void setup_tls(char** envp) {
    char** p = envp;
    while (*p) p++;
    uintptr_t* auxv = (uintptr_t*)(p + 1); /* pointer-sized words */
    const elf_phdr* ph = 0;
    uintptr_t phnum = 0, bias = 0; /* bias: where a PIE image went, minus its link address */
    for (; auxv[0] != MOS_AT_NULL; auxv += 2) {
        if (auxv[0] == MOS_AT_PHDR) ph = (const elf_phdr*)auxv[1];
        if (auxv[0] == MOS_AT_PHNUM) phnum = auxv[1];
        if (auxv[0] == MOS_AT_BASE) bias = auxv[1];
    }
    __mos_phdr = ph;
    __mos_phnum = phnum;
    __mos_load_bias = bias;
    for (uintptr_t i = 0; ph && i < phnum; i++) {
        if (ph[i].type == 1 /* PT_LOAD */) {
            uintptr_t va = ph[i].vaddr + bias;
            if (!__mos_image_start || va < __mos_image_start) __mos_image_start = va;
            if (va + ph[i].memsz > __mos_image_end) __mos_image_end = va + ph[i].memsz;
        }
        if (ph[i].type == 0x6474e550 /* PT_GNU_EH_FRAME */) __mos_eh_frame_hdr = ph[i].vaddr + bias;
        if (ph[i].type == 7 /* PT_TLS */) {
            g_tls_image = (const void*)(ph[i].vaddr + bias);
            g_tls_filesz = ph[i].filesz;
            g_tls_memsz = ph[i].memsz;
            g_tls_seg_align = ph[i].align ? ph[i].align : 1;
            if (ph[i].align > g_tls_align) g_tls_align = ph[i].align;
        }
    }
    size_t need = __mos_tls_alloc_size();
    void* mem = (void*)__mos_syscall6(SYS_MMAP, 0, (long)need, MOS_PROT_READ | MOS_PROT_WRITE, 0, 0, 0);
    if ((long)mem < 0) __mos_syscall6(SYS_EXIT, 127, 0, 0, 0, 0, 0);
    struct __mos_tcb* tcb = __mos_tls_init(mem);
    g_main_thread.tid = (int)__mos_syscall6(SYS_GETTID, 0, 0, 0, 0, 0, 0);
    tcb->thread = &g_main_thread;
    { extern uintptr_t __stack_chk_guard; __stack_chk_guard ^= (uintptr_t)tcb; }
    __mos_syscall6(SYS_SET_TLS, (long)__mos_tp(tcb), 0, 0, 0, 0, 0);
}

/* ---- errno */
static __thread int t_errno;
int* __errno_location(void) { return &t_errno; }

long __mos_ret(long r) {
    if (r < 0 && r > -4096) {
        errno = (int)-r;
        return -1;
    }
    return r;
}

/* ---- exit */
#define MAX_ATEXIT 32
static void (*g_atexit[MAX_ATEXIT])(void);
static int g_atexit_n;

int atexit(void (*fn)(void)) {
    if (g_atexit_n >= MAX_ATEXIT) return -1;
    g_atexit[g_atexit_n++] = fn;
    return 0;
}

/* C++ __cxa_atexit support lives here so libc++ static destructors run at exit. */
struct cxa_entry { void (*fn)(void*); void* arg; };
static struct cxa_entry g_cxa[128];
static int g_cxa_n;
void* __dso_handle = 0;
int __cxa_atexit(void (*fn)(void*), void* arg, void* dso) {
    (void)dso;
    if (g_cxa_n >= 128) return -1;
    g_cxa[g_cxa_n].fn = fn;
    g_cxa[g_cxa_n].arg = arg;
    g_cxa_n++;
    return 0;
}

void exit(int code) {
    while (g_cxa_n > 0) {
        g_cxa_n--;
        g_cxa[g_cxa_n].fn(g_cxa[g_cxa_n].arg);
    }
    while (g_atexit_n > 0) g_atexit[--g_atexit_n]();
    for (void (**f)(void) = __fini_array_end; f != __fini_array_start;) (*--f)();
    __mos_stdio_flush_all();
    _exit(code);
}

void _exit(int code) {
    for (;;) __mos_syscall6(SYS_EXIT, code, 0, 0, 0, 0, 0);
}
void _Exit(int code) { _exit(code); }

void abort(void) {
    __mos_stdio_flush_all();
    raise(SIGABRT);                 /* default action terminates; a handler may not return */
    signal(SIGABRT, SIG_DFL);
    sigset_t s = 1ull << (SIGABRT - 1);
    sigprocmask(SIG_UNBLOCK, &s, 0);
    raise(SIGABRT);
    _exit(128 + SIGABRT);
}

void __assert_fail(const char* expr, const char* file, int line, const char* func) {
    fprintf(stderr, "assertion failed: %s (%s:%d, %s)\n", expr, file, line, func);
    abort();
}

void __libc_start(int argc, char** argv, char** envp) {
    environ = envp ? envp : g_empty_env;
    setup_tls(environ);
    __mos_env_init();
    __mos_stdio_init();
    for (void (**f)(void) = __init_array_start; f != __init_array_end; f++) (*f)();
    exit(main(argc, argv, environ));
}
