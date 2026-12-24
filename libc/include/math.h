#ifndef _MATH_H
#define _MATH_H
#ifdef __cplusplus
extern "C" {
#endif
#define M_PI 3.14159265358979323846
#define M_E 2.7182818284590452354
#define M_SQRT2 1.41421356237309504880
#define HUGE_VAL __builtin_huge_val()
#define INFINITY __builtin_inff()
#define NAN __builtin_nanf("")
#define isnan(x) __builtin_isnan(x)
#define isinf(x) __builtin_isinf(x)
#define isfinite(x) __builtin_isfinite(x)
#define signbit(x) __builtin_signbit(x)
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
double frexp(double x, int* e);
double modf(double x, double* ip);
#ifdef __cplusplus
}
#endif
#endif
