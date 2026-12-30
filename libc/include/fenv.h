#ifndef _FENV_H
#define _FENV_H
/* The floating-point environment: exception flags and the rounding mode (C99 7.6). Exceptions
   never trap on MOS (they set flags only). On x86_64 the flags and the rounding mode are those of
   both SSE (MXCSR) and the x87 FPU; on AArch64 FPSR and FPCR; on ARMv7 the VFP's FPSCR. */
#ifdef __cplusplus
extern "C" {
#endif
#if defined(__x86_64__)
#define FE_INVALID    0x01
#define FE_DIVBYZERO  0x04
#define FE_OVERFLOW   0x08
#define FE_UNDERFLOW  0x10
#define FE_INEXACT    0x20
#define FE_TONEAREST  0x000
#define FE_DOWNWARD   0x400
#define FE_UPWARD     0x800
#define FE_TOWARDZERO 0xc00
typedef struct { unsigned char __x87[28]; unsigned int __mxcsr; } fenv_t;
#else /* AArch64 FPSR/FPCR and ARMv7 FPSCR use the same bits */
#define FE_INVALID    0x01
#define FE_DIVBYZERO  0x02
#define FE_OVERFLOW   0x04
#define FE_UNDERFLOW  0x08
#define FE_INEXACT    0x10
#define FE_TONEAREST  0x000000
#define FE_UPWARD     0x400000
#define FE_DOWNWARD   0x800000
#define FE_TOWARDZERO 0xc00000
typedef struct { unsigned int __cr, __sr; } fenv_t;
#endif
#define FE_ALL_EXCEPT (FE_INVALID | FE_DIVBYZERO | FE_OVERFLOW | FE_UNDERFLOW | FE_INEXACT)
typedef unsigned int fexcept_t;
#define FE_DFL_ENV ((const fenv_t*)-1)

int feclearexcept(int excepts);
int fegetexceptflag(fexcept_t* flagp, int excepts);
int feraiseexcept(int excepts);
int fesetexceptflag(const fexcept_t* flagp, int excepts);
int fetestexcept(int excepts);
int fegetround(void);
int fesetround(int round);
int fegetenv(fenv_t* envp);
int feholdexcept(fenv_t* envp);
int fesetenv(const fenv_t* envp);
int feupdateenv(const fenv_t* envp);
#ifdef __cplusplus
}
#endif
#endif
