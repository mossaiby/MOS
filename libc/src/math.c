/* Math library: SSE2 for basic arithmetic, x87 instructions for transcendental functions. */
#include <math.h>
#include <stdint.h>

double fabs(double x) { return __builtin_fabs(x); }
float fabsf(float x) { return __builtin_fabsf(x); }
double sqrt(double x) { double r; __asm__("sqrtsd %1, %0" : "=x"(r) : "x"(x)); return r; }
float sqrtf(float x) { float r; __asm__("sqrtss %1, %0" : "=x"(r) : "x"(x)); return r; }

double trunc(double x) {
    if (!(fabs(x) < 4503599627370496.0)) return x; /* |x| >= 2^52, inf or nan */
    return (double)(int64_t)x;
}
double floor(double x) {
    double t = trunc(x);
    return (t > x) ? t - 1.0 : t;
}
double ceil(double x) {
    double t = trunc(x);
    return (t < x) ? t + 1.0 : t;
}
double round(double x) { return x < 0 ? -floor(-x + 0.5) : floor(x + 0.5); }
float floorf(float x) { return (float)floor(x); }
float ceilf(float x) { return (float)ceil(x); }
float roundf(float x) { return (float)round(x); }

double fmod(double x, double y) {
    double r;
    __asm__("1: fprem\n fnstsw %%ax\n testb $4, %%ah\n jnz 1b" : "=t"(r) : "0"(x), "u"(y) : "ax", "cc");
    return r;
}
float fmodf(float x, float y) { return (float)fmod(x, y); }

double sin(double x) { double r; __asm__("fsin" : "=t"(r) : "0"(x)); return r; }
double cos(double x) { double r; __asm__("fcos" : "=t"(r) : "0"(x)); return r; }
double tan(double x) { double r, one; __asm__("fptan" : "=t"(one), "=u"(r) : "0"(x)); return r; }
float sinf(float x) { return (float)sin(x); }
float cosf(float x) { return (float)cos(x); }
/* the compiler turns sin(x) and cos(x) of the same x into one of these */
void sincos(double x, double* s, double* c) { *s = sin(x); *c = cos(x); }
void sincosf(float x, float* s, float* c) { *s = sinf(x); *c = cosf(x); }

double atan2(double y, double x) {
    double r;
    __asm__("fpatan" : "=t"(r) : "0"(x), "u"(y) : "st(1)");
    return r;
}
float atan2f(float y, float x) { return (float)atan2(y, x); }
double atan(double x) { return atan2(x, 1.0); }
double asin(double x) { return atan2(x, sqrt(1.0 - x * x)); }
double acos(double x) { return atan2(sqrt(1.0 - x * x), x); }

/* log2(x) via fyl2x */
double log2(double x) {
    double r;
    __asm__("fld1\n fxch\n fyl2x" : "=t"(r) : "0"(x));
    return r;
}
double log(double x) { return log2(x) * 0.69314718055994530942; }
double log10(double x) { return log2(x) * 0.30102999566398119521; }

/* 2^x via f2xm1 + fscale */
static double exp2_(double x) {
    if (x != x) return x;
    if (x > 1100) return HUGE_VAL;
    if (x < -1100) return 0;
    double n = floor(x + 0.5);
    double f = x - n; /* -0.5 <= f <= 0.5, inside f2xm1's domain */
    double a;
    __asm__("f2xm1" : "=t"(a) : "0"(f));
    return ldexp(a + 1.0, (int)n);
}
double exp(double x) { return exp2_(x * 1.44269504088896340736); }

double pow(double x, double y) {
    if (y == 0) return 1;
    if (x == 0) return y > 0 ? 0 : HUGE_VAL;
    if (x < 0) {
        double yi = trunc(y);
        if (yi != y) return NAN;
        double r = exp2_(y * log2(-x));
        return ((int64_t)yi & 1) ? -r : r;
    }
    return exp2_(y * log2(x));
}
float powf(float x, float y) { return (float)pow(x, y); }
double hypot(double x, double y) { return sqrt(x * x + y * y); }
double fmin(double a, double b) { return a < b ? a : b; }
double fmax(double a, double b) { return a > b ? a : b; }

double ldexp(double x, int e) {
    double r;
    double de = e;
    __asm__("fscale" : "=t"(r) : "0"(x), "u"(de));
    return r;
}

double frexp(double x, int* e) {
    union { double d; uint64_t u; } v = {x};
    int ex = (int)((v.u >> 52) & 0x7FF);
    if (ex == 0) {
        if (x == 0) { *e = 0; return x; }
        x *= 18014398509481984.0; /* 2^54 */
        v.d = x;
        ex = (int)((v.u >> 52) & 0x7FF) - 54;
    } else if (ex == 0x7FF) {
        *e = 0;
        return x;
    }
    *e = ex - 1022;
    v.u = (v.u & ~(0x7FFull << 52)) | (1022ull << 52);
    return v.d;
}

double modf(double x, double* ip) {
    double t = trunc(x);
    *ip = t;
    return x - t;
}
