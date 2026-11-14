/* Freestanding helpers shared by the kernel, libc and host-side unit tests. */
#ifndef MOS_COMMON_H
#define MOS_COMMON_H

#include <stdarg.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*mos_putc_fn)(char c, void* ctx);
int mos_vformat(mos_putc_fn out, void* ctx, const char* fmt, va_list ap);
int mos_vsnprintf(char* buf, size_t size, const char* fmt, va_list ap);

#ifndef MOS_HOST_TEST
void* memcpy(void* d, const void* s, size_t n);
void* memmove(void* d, const void* s, size_t n);
void* memset(void* d, int c, size_t n);
int memcmp(const void* a, const void* b, size_t n);
size_t strlen(const char* s);
size_t strnlen(const char* s, size_t max);
int strcmp(const char* a, const char* b);
int strncmp(const char* a, const char* b, size_t n);
char* strcpy(char* d, const char* s);
char* strncpy(char* d, const char* s, size_t n);
char* strcat(char* d, const char* s);
char* strncat(char* d, const char* s, size_t n);
char* strchr(const char* s, int c);
char* strrchr(const char* s, int c);
char* strstr(const char* h, const char* n);
void* memchr(const void* s, int c, size_t n);
size_t strlcpy(char* d, const char* s, size_t n);
#endif

#ifdef __cplusplus
}
#endif

#endif
