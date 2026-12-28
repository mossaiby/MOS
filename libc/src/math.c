/* Math library: SSE2 for basic arithmetic, x87 instructions for transcendental functions. */
#include <math.h>
#include <stdint.h>

double fabs(double x) { return __builtin_fabs(x); }
float fabsf(float x) { return __builtin_fabsf(x); }
#if defined(__x86_64__)
double sqrt(double x) { double r; __asm__("sqrtsd %1, %0" : "=x"(r) : "x"(x)); return r; }
float sqrtf(float x) { float r; __asm__("sqrtss %1, %0" : "=x"(r) : "x"(x)); return r; }
#elif defined(__arm__)
double sqrt(double x) { double r; __asm__("vsqrt.f64 %P0, %P1" : "=w"(r) : "w"(x)); return r; }
float sqrtf(float x) { float r; __asm__("vsqrt.f32 %0, %1" : "=t"(r) : "t"(x)); return r; }
#else
double sqrt(double x) { double r; __asm__("fsqrt %d0, %d1" : "=w"(r) : "w"(x)); return r; }
float sqrtf(float x) { float r; __asm__("fsqrt %s0, %s1" : "=w"(r) : "w"(x)); return r; }
#endif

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

#if defined(__x86_64__)
double fmod(double x, double y) {
    double r;
    __asm__("1: fprem\n fnstsw %%ax\n testb $4, %%ah\n jnz 1b" : "=t"(r) : "0"(x), "u"(y) : "ax", "cc");
    return r;
}
#else
/* Exact: subtract the largest power-of-two multiple of |y| that fits, until |x| < |y|. */
double fmod(double x, double y) {
    if (y == 0 || x != x || y != y || x - x != 0) return NAN;
    double ax = fabs(x), ay = fabs(y);
    while (ax >= ay) {
        double t = ay;
        while (t * 2 <= ax) t *= 2;
        ax -= t;
    }
    return x < 0 ? -ax : ax;
}
#endif
float fmodf(float x, float y) { return (float)fmod(x, y); }

#if defined(__x86_64__)
double sin(double x) { double r; __asm__("fsin" : "=t"(r) : "0"(x)); return r; }
double cos(double x) { double r; __asm__("fcos" : "=t"(r) : "0"(x)); return r; }
double tan(double x) { double r, one; __asm__("fptan" : "=t"(one), "=u"(r) : "0"(x)); return r; }
#else
/* Reduce to |r| <= pi/4 (Cody-Waite, pi/2 in three parts), then Taylor polynomials. */
static double sin_poly(double r) {
    double r2 = r * r;
    return r + r * r2 * (-1.0 / 6 + r2 * (1.0 / 120 + r2 * (-1.0 / 5040 + r2 * (1.0 / 362880 +
               r2 * (-1.0 / 39916800 + r2 * (1.0 / 6227020800.0 + r2 * (-1.0 / 1307674368000.0)))))));
}
static double cos_poly(double r) {
    double r2 = r * r;
    return 1 + r2 * (-0.5 + r2 * (1.0 / 24 + r2 * (-1.0 / 720 + r2 * (1.0 / 40320 + r2 * (-1.0 / 3628800 +
               r2 * (1.0 / 479001600 + r2 * (-1.0 / 87178291200.0)))))));
}
static int trig_reduce(double x, double* r) {
    double n = floor(x * 0.63661977236758134308 + 0.5);   /* x / (pi/2) */
    *r = ((x - n * 1.57079632673412561417) - n * 6.07710050650619224932e-11) - n * 2.02226624879595063154e-21;
    return (int)fmod(n, 4.0) & 3;
}
double sin(double x) {
    if (x != x || x - x != 0) return NAN;
    double r;
    switch (trig_reduce(x, &r)) {
    case 0: return sin_poly(r);
    case 1: return cos_poly(r);
    case 2: return -sin_poly(r);
    default: return -cos_poly(r);
    }
}
double cos(double x) {
    if (x != x || x - x != 0) return NAN;
    double r;
    switch (trig_reduce(x, &r)) {
    case 0: return cos_poly(r);
    case 1: return -sin_poly(r);
    case 2: return -cos_poly(r);
    default: return sin_poly(r);
    }
}
double tan(double x) { return sin(x) / cos(x); }
#endif
float sinf(float x) { return (float)sin(x); }
float cosf(float x) { return (float)cos(x); }
/* the compiler turns sin(x) and cos(x) of the same x into one of these */
void sincos(double x, double* s, double* c) { *s = sin(x); *c = cos(x); }
void sincosf(float x, float* s, float* c) { *s = sinf(x); *c = cosf(x); }

#if defined(__x86_64__)
double atan2(double y, double x) {
    double r;
    __asm__("fpatan" : "=t"(r) : "0"(x), "u"(y) : "st(1)");
    return r;
}
#else
static double atan_small(double x) {   /* |x| <= 1 */
    /* two argument halvings: atan(x) = 2 atan(x / (1 + sqrt(1 + x^2))) -> |x| <= 0.2 */
    double a = x / (1 + sqrt(1 + x * x));
    a = a / (1 + sqrt(1 + a * a));
    double a2 = a * a, term = a, sum = a;
    for (int k = 3; k < 40; k += 2) {
        term *= -a2;
        sum += term / k;
    }
    return 4 * sum;
}
double atan2(double y, double x) {
    const double PI = 3.14159265358979323846;
    if (x != x || y != y) return NAN;
    if (x == 0) return y > 0 ? PI / 2 : y < 0 ? -PI / 2 : (__builtin_signbit(x) ? (__builtin_signbit(y) ? -PI : PI) : y);
    double ax = fabs(x), ay = fabs(y), r;
    if (ay - ay != 0 && ax - ax != 0) r = PI / 4;       /* both infinite */
    else if (ax - ax != 0) r = 0;
    else if (ay - ay != 0) r = PI / 2;
    else r = ay <= ax ? atan_small(ay / ax) : PI / 2 - atan_small(ax / ay);
    if (x < 0) r = PI - r;
    return __builtin_signbit(y) ? -r : r;
}
#endif
float atan2f(float y, float x) { return (float)atan2(y, x); }
double atan(double x) { return atan2(x, 1.0); }
double asin(double x) { return atan2(x, sqrt(1.0 - x * x)); }
double acos(double x) { return atan2(sqrt(1.0 - x * x), x); }

/* log2(x) via fyl2x */
#if defined(__x86_64__)
double log2(double x) {
    double r;
    __asm__("fld1\n fxch\n fyl2x" : "=t"(r) : "0"(x));
    return r;
}
#else
double log2(double x) {
    if (x != x || x < 0) return NAN;
    if (x == 0) return -HUGE_VAL;
    if (x - x != 0) return x;
    int e;
    double m = frexp(x, &e);                 /* [0.5, 1) */
    if (m < 0.70710678118654752440) m *= 2, e--;
    double s = (m - 1) / (m + 1), s2 = s * s, term = s, sum = s;   /* ln m = 2 atanh(s) */
    for (int k = 3; k < 40; k += 2) {
        term *= s2;
        sum += term / k;
    }
    return e + 2 * sum * 1.44269504088896340736;
}
#endif
double log(double x) { return log2(x) * 0.69314718055994530942; }
double log10(double x) { return log2(x) * 0.30102999566398119521; }

/* 2^x via f2xm1 + fscale */
static double exp2_(double x) {
    if (x != x) return x;
    if (x > 1100) return HUGE_VAL;
    if (x < -1100) return 0;
    double n = floor(x + 0.5);
    double f = x - n; /* -0.5 <= f <= 0.5, inside f2xm1's domain */
#if defined(__x86_64__)
    double a;
    __asm__("f2xm1" : "=t"(a) : "0"(f));
    return ldexp(a + 1.0, (int)n);
#else
    double t = f * 0.69314718055994530942, term = 1, sum = 1;   /* e^(f ln 2) */
    for (int k = 1; k < 20; k++) {
        term *= t / k;
        sum += term;
    }
    return ldexp(sum, (int)n);
#endif
}
double exp(double x) { return exp2_(x * 1.44269504088896340736); }
double sinh(double x) {
    if (fabs(x) < 1e-5) return x + x * x * x / 6;
    double e = exp(x);
    return (e - 1 / e) / 2;
}
double cosh(double x) {
    double e = exp(x);
    return (e + 1 / e) / 2;
}
double tanh(double x) {
    if (x > 20) return 1;
    if (x < -20) return -1;
    if (fabs(x) < 1e-5) return x - x * x * x / 3;
    double e = exp(2 * x);
    return (e - 1) / (e + 1);
}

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

#if defined(__x86_64__)
double ldexp(double x, int e) {
    double r;
    double de = e;
    __asm__("fscale" : "=t"(r) : "0"(x), "u"(de));
    return r;
}
#else
double ldexp(double x, int e) {
    while (e > 1000) x *= 0x1p1000, e -= 1000;
    while (e < -1000) x *= 0x1p-1000, e += 1000;
    union { double d; uint64_t u; } p;
    if (e >= -1022) p.u = (uint64_t)(e + 1023) << 52;   /* exact power of two */
    else { x *= 0x1p-1000; p.u = (uint64_t)(e + 1000 + 1023) << 52; }
    return x * p.d;
}
#endif

float ldexpf(float x, int e) { return (float)ldexp(x, e); }

/* Scaling by powers of two up to 2^60 is exact until the result is subnormal. */
long double ldexpl(long double x, int e) {
    while (e > 0 && x != 0) {
        int k = e > 60 ? 60 : e;
        x *= (long double)(1ull << k);
        e -= k;
    }
    while (e < 0 && x != 0) {
        int k = -e > 60 ? 60 : -e;
        x /= (long double)(1ull << k);
        e += k;
    }
    return x;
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
