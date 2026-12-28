#ifndef _WCHAR_H
#define _WCHAR_H
/* Wide characters. wchar_t holds a Unicode code point (32 bits); the multibyte encoding is
   UTF-8 in every locale (see locale.h). */
#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef unsigned int wint_t;
typedef struct { unsigned wc; int left, len; } mbstate_t;   /* a partly decoded UTF-8 sequence */

#define WEOF ((wint_t)0xFFFFFFFFu)
#ifndef WCHAR_MIN
#if defined(__WCHAR_MIN__) && defined(__WCHAR_MAX__)
#define WCHAR_MIN __WCHAR_MIN__
#define WCHAR_MAX __WCHAR_MAX__
#elif defined(__WCHAR_UNSIGNED__) || defined(__aarch64__) || defined(__arm__)
#define WCHAR_MIN 0u
#define WCHAR_MAX 0xFFFFFFFFu
#else
#define WCHAR_MIN (-0x7FFFFFFF - 1)
#define WCHAR_MAX 0x7FFFFFFF
#endif
#endif

size_t wcslen(const wchar_t* s);
size_t wcsnlen(const wchar_t* s, size_t n);
wchar_t* wcscpy(wchar_t* d, const wchar_t* s);
wchar_t* wcsncpy(wchar_t* d, const wchar_t* s, size_t n);
wchar_t* wcscat(wchar_t* d, const wchar_t* s);
wchar_t* wcsncat(wchar_t* d, const wchar_t* s, size_t n);
int wcscmp(const wchar_t* a, const wchar_t* b);
int wcsncmp(const wchar_t* a, const wchar_t* b, size_t n);
int wcscoll(const wchar_t* a, const wchar_t* b);
size_t wcsxfrm(wchar_t* d, const wchar_t* s, size_t n);
wchar_t* wcschr(const wchar_t* s, wchar_t c);
wchar_t* wcsrchr(const wchar_t* s, wchar_t c);
wchar_t* wcsstr(const wchar_t* h, const wchar_t* n);
size_t wcsspn(const wchar_t* s, const wchar_t* accept);
size_t wcscspn(const wchar_t* s, const wchar_t* reject);
wchar_t* wcspbrk(const wchar_t* s, const wchar_t* accept);
wchar_t* wcstok(wchar_t* s, const wchar_t* delim, wchar_t** save);
wchar_t* wcsdup(const wchar_t* s);
int wcscasecmp(const wchar_t* a, const wchar_t* b);

wchar_t* wmemchr(const wchar_t* s, wchar_t c, size_t n);
int wmemcmp(const wchar_t* a, const wchar_t* b, size_t n);
wchar_t* wmemcpy(wchar_t* d, const wchar_t* s, size_t n);
wchar_t* wmemmove(wchar_t* d, const wchar_t* s, size_t n);
wchar_t* wmemset(wchar_t* d, wchar_t c, size_t n);

long wcstol(const wchar_t* s, wchar_t** end, int base);
unsigned long wcstoul(const wchar_t* s, wchar_t** end, int base);
long long wcstoll(const wchar_t* s, wchar_t** end, int base);
unsigned long long wcstoull(const wchar_t* s, wchar_t** end, int base);
double wcstod(const wchar_t* s, wchar_t** end);
float wcstof(const wchar_t* s, wchar_t** end);
long double wcstold(const wchar_t* s, wchar_t** end);

/* conversions between UTF-8 and code points */
wint_t btowc(int c);
int wctob(wint_t c);
int mbsinit(const mbstate_t* ps);
size_t mbrlen(const char* s, size_t n, mbstate_t* ps);
size_t mbrtowc(wchar_t* pwc, const char* s, size_t n, mbstate_t* ps);
size_t wcrtomb(char* s, wchar_t wc, mbstate_t* ps);
size_t mbsrtowcs(wchar_t* d, const char** src, size_t n, mbstate_t* ps);
size_t mbsnrtowcs(wchar_t* d, const char** src, size_t nms, size_t n, mbstate_t* ps);
size_t wcsrtombs(char* d, const wchar_t** src, size_t n, mbstate_t* ps);
size_t wcsnrtombs(char* d, const wchar_t** src, size_t nwc, size_t n, mbstate_t* ps);
int wcwidth(wchar_t c);
int wcswidth(const wchar_t* s, size_t n);

/* wide-character I/O: UTF-8 on the byte stream */
wint_t fgetwc(FILE* f);
wint_t getwc(FILE* f);
wint_t getwchar(void);
wint_t fputwc(wchar_t c, FILE* f);
wint_t putwc(wchar_t c, FILE* f);
wint_t putwchar(wchar_t c);
wint_t ungetwc(wint_t c, FILE* f);
wchar_t* fgetws(wchar_t* s, int n, FILE* f);
int fputws(const wchar_t* s, FILE* f);
int fwide(FILE* f, int mode);

/* formatted output: the conversions of printf; %ls and %lc take wide strings and characters */
int swprintf(wchar_t* s, size_t n, const wchar_t* fmt, ...);
int vswprintf(wchar_t* s, size_t n, const wchar_t* fmt, va_list ap);
int fwprintf(FILE* f, const wchar_t* fmt, ...);
int vfwprintf(FILE* f, const wchar_t* fmt, va_list ap);
int wprintf(const wchar_t* fmt, ...);
int vwprintf(const wchar_t* fmt, va_list ap);

#ifdef __cplusplus
}
#endif
#endif
