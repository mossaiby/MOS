/* <fenv.h>: the exception flags and rounding mode in the FPU's control and status registers. */
#include <fenv.h>

#define RMASK (FE_TONEAREST | FE_DOWNWARD | FE_UPWARD | FE_TOWARDZERO)

#if defined(__x86_64__)
/* x87 status/control words live in a 28-byte environment (fnstenv); MXCSR holds the SSE flags
   (bits 0-5) and rounding (bits 13-14, FE_* << 3). */
typedef struct { unsigned short cw, r1, sw, r2; unsigned char rest[20]; } x87env;
static unsigned get_mxcsr(void) { unsigned m; __asm__ volatile("stmxcsr %0" : "=m"(m)); return m; }
static void set_mxcsr(unsigned m) { __asm__ volatile("ldmxcsr %0" : : "m"(m)); }
static void get_x87(x87env* e) { __asm__ volatile("fnstenv %0\n\tfldenv %0" : "=m"(*e) : : "memory"); }
static void set_x87(const x87env* e) { __asm__ volatile("fldenv %0" : : "m"(*e)); }
static unsigned flags(void) {
    unsigned short sw;
    __asm__ volatile("fnstsw %0" : "=a"(sw));
    return (sw | get_mxcsr()) & FE_ALL_EXCEPT;
}
static void set_flags(unsigned set, unsigned clear) {
    x87env e;
    get_x87(&e);
    e.sw = (unsigned short)((e.sw & ~clear) | set);
    if (!set) e.sw &= (unsigned short)~0x80;            /* the summary bit (ES) */
    set_x87(&e);
    set_mxcsr((get_mxcsr() & ~clear) | set);
}
int fegetround(void) { return (int)(get_mxcsr() >> 3) & RMASK; }
int fesetround(int r) {
    if (r & ~RMASK) return -1;
    x87env e;
    get_x87(&e);
    e.cw = (unsigned short)((e.cw & ~RMASK) | r);
    set_x87(&e);
    set_mxcsr((get_mxcsr() & ~(RMASK << 3)) | (unsigned)r << 3);
    return 0;
}
int fegetenv(fenv_t* env) {
    get_x87((x87env*)env->__x87);
    env->__mxcsr = get_mxcsr();
    return 0;
}
int fesetenv(const fenv_t* env) {
    if (env == FE_DFL_ENV) {
        __asm__ volatile("fninit");
        set_mxcsr(0x1f80);
        return 0;
    }
    set_x87((const x87env*)env->__x87);
    set_mxcsr(env->__mxcsr);
    return 0;
}
#else
#if defined(__aarch64__)
static unsigned get_cr(void) { unsigned long v; __asm__ volatile("mrs %0, fpcr" : "=r"(v)); return (unsigned)v; }
static unsigned get_sr(void) { unsigned long v; __asm__ volatile("mrs %0, fpsr" : "=r"(v)); return (unsigned)v; }
static void set_cr(unsigned v) { __asm__ volatile("msr fpcr, %0" : : "r"((unsigned long)v)); }
static void set_sr(unsigned v) { __asm__ volatile("msr fpsr, %0" : : "r"((unsigned long)v)); }
#else /* ARMv7 VFP: one register for both */
static unsigned get_cr(void) { unsigned v; __asm__ volatile("vmrs %0, fpscr" : "=r"(v)); return v; }
static unsigned get_sr(void) { return get_cr(); }
static void set_cr(unsigned v) { __asm__ volatile("vmsr fpscr, %0" : : "r"(v)); }
static void set_sr(unsigned v) { set_cr((get_cr() & ~FE_ALL_EXCEPT) | (v & FE_ALL_EXCEPT)); }
#endif
static unsigned flags(void) { return get_sr() & FE_ALL_EXCEPT; }
static void set_flags(unsigned set, unsigned clear) { set_sr((get_sr() & ~clear) | set); }
int fegetround(void) { return (int)(get_cr() & RMASK); }
int fesetround(int r) {
    if (r & ~RMASK) return -1;
    set_cr((get_cr() & ~RMASK) | (unsigned)r);
    return 0;
}
int fegetenv(fenv_t* env) { env->__cr = get_cr(); env->__sr = get_sr(); return 0; }
int fesetenv(const fenv_t* env) {
    if (env == FE_DFL_ENV) { set_cr(get_cr() & ~(RMASK | FE_ALL_EXCEPT | 0x9f00u)); set_sr(0); return 0; }
    set_cr(env->__cr);
    set_sr(env->__sr);
    return 0;
}
#endif

int feclearexcept(int e) { set_flags(0, (unsigned)e & FE_ALL_EXCEPT); return 0; }
int feraiseexcept(int e) { set_flags((unsigned)e & FE_ALL_EXCEPT, 0); return 0; }
int fetestexcept(int e) { return (int)(flags() & (unsigned)e & FE_ALL_EXCEPT); }
int fegetexceptflag(fexcept_t* f, int e) { *f = flags() & (unsigned)e & FE_ALL_EXCEPT; return 0; }
int fesetexceptflag(const fexcept_t* f, int e) {
    unsigned m = (unsigned)e & FE_ALL_EXCEPT;
    set_flags(*f & m, m);
    return 0;
}
int feholdexcept(fenv_t* env) { fegetenv(env); feclearexcept(FE_ALL_EXCEPT); return 0; }
int feupdateenv(const fenv_t* env) {
    unsigned raised = flags();
    fesetenv(env);
    return feraiseexcept((int)raised);
}
