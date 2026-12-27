#ifndef _MATH_H
#define _MATH_H
#ifdef __cplusplus
extern "C" {
#endif
#define M_PI 3.14159265358979323846
#define M_E 2.7182818284590452354
#define M_SQRT2 1.41421356237309504880
#ifdef __TINYC__
/* TinyCC has none of the GCC floating-point builtins. */
#define HUGE_VAL 1e500
#define HUGE_VALF 1e50f
#define INFINITY 1e50f
#define NAN (0.0f / 0.0f)
#define isnan(x) ((x) != (x))
#define isinf(x) (!isnan(x) && isnan((x) - (x)))
#define isfinite(x) (!isnan((x) - (x)))
static __inline__ int __mos_signbit(double x) {
    union { double d; unsigned long long u; } v;
    v.d = x;
    return (int)(v.u >> 63);
}
#define signbit(x) __mos_signbit(x)
#else
#define HUGE_VAL __builtin_huge_val()
#define HUGE_VALF __builtin_huge_valf()
#define INFINITY __builtin_inff()
#define NAN __builtin_nanf("")
#define isnan(x) __builtin_isnan(x)
#define isinf(x) __builtin_isinf(x)
#define isfinite(x) __builtin_isfinite(x)
#define signbit(x) __builtin_signbit(x)
#define FP_NAN 0
#define FP_INFINITE 1
#define FP_ZERO 2
#define FP_SUBNORMAL 3
#define FP_NORMAL 4
#define fpclassify(x) __builtin_fpclassify(FP_NAN, FP_INFINITE, FP_NORMAL, FP_SUBNORMAL, FP_ZERO, x)
#define isnormal(x) __builtin_isnormal(x)
#define isgreater(x, y) __builtin_isgreater(x, y)
#define isgreaterequal(x, y) __builtin_isgreaterequal(x, y)
#define isless(x, y) __builtin_isless(x, y)
#define islessequal(x, y) __builtin_islessequal(x, y)
#define islessgreater(x, y) __builtin_islessgreater(x, y)
#define isunordered(x, y) __builtin_isunordered(x, y)
#endif
double fabs(double x);
float fabsf(float x);
double sqrt(double x);
float sqrtf(float x);
double floor(double x);
double ceil(double x);
double round(double x);
double trunc(double x);
float floorf(float x);
float ceilf(float x);
float roundf(float x);
double fmod(double x, double y);
float fmodf(float x, float y);
double sin(double x);
double cos(double x);
double tan(double x);
float sinf(float x);
float cosf(float x);
void sincos(double x, double* s, double* c);
void sincosf(float x, float* s, float* c);
double atan(double x);
double atan2(double y, double x);
float atan2f(float y, float x);
double asin(double x);
double acos(double x);
double exp(double x);
double log(double x);
double log10(double x);
double log2(double x);
double pow(double x, double y);
float powf(float x, float y);
double hypot(double x, double y);
double fmin(double a, double b);
double fmax(double a, double b);
double ldexp(double x, int e);
float ldexpf(float x, int e);
long double ldexpl(long double x, int e);
double frexp(double x, int* e);
double modf(double x, double* ip);
double sinh(double x);
double cosh(double x);
double tanh(double x);
#ifdef __cplusplus
}
#endif
#endif
