/* Freestanding string/memory routines shared by kernel and libc. */
#include "mos_common.h"
#include <stdint.h>

/* Word-sized accesses that may alias anything (memcpy is called on every kind of object). */
typedef uint64_t __attribute__((may_alias)) mos_u64a;
typedef uint32_t __attribute__((may_alias)) mos_u32a;

#if !defined(__x86_64__)
/* Forward copy with the widest access both pointers allow: 64-bit words when the two
 * pointers share their alignment modulo 8, 32-bit words when they share it modulo 4
 * (window pixel rows often differ by 4), bytes otherwise. Only aligned accesses are made,
 * so this is also safe on device and non-cacheable memory (framebuffers). */
static void copy_fwd(unsigned char* dp, const unsigned char* sp, size_t n) {
    uintptr_t diff = (uintptr_t)dp ^ (uintptr_t)sp;
    if (n >= 16 && (diff & 7) == 0) {
        while ((uintptr_t)dp & 7) *dp++ = *sp++, n--;
        mos_u64a* d8 = (mos_u64a*)dp;
        const mos_u64a* s8 = (const mos_u64a*)sp;
        for (; n >= 32; n -= 32, d8 += 4, s8 += 4) {
            uint64_t a = s8[0], b = s8[1], c = s8[2], e = s8[3];
            d8[0] = a; d8[1] = b; d8[2] = c; d8[3] = e;
        }
        for (; n >= 8; n -= 8) *d8++ = *s8++;
        dp = (unsigned char*)d8;
        sp = (const unsigned char*)s8;
    } else if (n >= 8 && (diff & 3) == 0) {
        while ((uintptr_t)dp & 3) *dp++ = *sp++, n--;
        mos_u32a* d4 = (mos_u32a*)dp;
        const mos_u32a* s4 = (const mos_u32a*)sp;
        for (; n >= 16; n -= 16, d4 += 4, s4 += 4) {
            uint32_t a = s4[0], b = s4[1], c = s4[2], e = s4[3];
            d4[0] = a; d4[1] = b; d4[2] = c; d4[3] = e;
        }
        for (; n >= 4; n -= 4) *d4++ = *s4++;
        dp = (unsigned char*)d4;
        sp = (const unsigned char*)s4;
    }
    while (n--) *dp++ = *sp++;
}
#endif

/* Backward copy (overlapping memmove with d > s), same access widths as copy_fwd. */
static void copy_bwd(unsigned char* dp, const unsigned char* sp, size_t n) {
    dp += n;
    sp += n;
    uintptr_t diff = (uintptr_t)dp ^ (uintptr_t)sp;
    if (n >= 16 && (diff & 7) == 0) {
        while ((uintptr_t)dp & 7) *--dp = *--sp, n--;
        for (; n >= 8; n -= 8) { dp -= 8; sp -= 8; *(mos_u64a*)dp = *(const mos_u64a*)sp; }
    } else if (n >= 8 && (diff & 3) == 0) {
        while ((uintptr_t)dp & 3) *--dp = *--sp, n--;
        for (; n >= 4; n -= 4) { dp -= 4; sp -= 4; *(mos_u32a*)dp = *(const mos_u32a*)sp; }
    }
    while (n--) *--dp = *--sp;
}

void* memcpy(void* d, const void* s, size_t n) {
    unsigned char* dp = (unsigned char*)d;
    const unsigned char* sp = (const unsigned char*)s;
#if defined(__x86_64__)
    if (n >= 64 && (((uintptr_t)dp ^ (uintptr_t)sp) & 7) == 0) {
        while ((uintptr_t)dp & 7) *dp++ = *sp++, n--;
        size_t q = n / 8;
        __asm__ volatile("rep movsq" : "+D"(dp), "+S"(sp), "+c"(q)::"memory");
        n &= 7;
    }
    __asm__ volatile("rep movsb" : "+D"(dp), "+S"(sp), "+c"(n)::"memory");
#else
    copy_fwd(dp, sp, n);
#endif
    return d;
}

void* memmove(void* d, const void* s, size_t n) {
    unsigned char* dp = (unsigned char*)d;
    const unsigned char* sp = (const unsigned char*)s;
    if (dp == sp || n == 0) return d;
    if (dp < sp || dp >= sp + n) return memcpy(d, s, n);
    copy_bwd(dp, sp, n);
    return d;
}

void* memset(void* d, int c, size_t n) {
    unsigned char* dp = (unsigned char*)d;
#if defined(__x86_64__)
    __asm__ volatile("rep stosb" : "+D"(dp), "+c"(n) : "a"(c) : "memory");
#else
    uint64_t v = (unsigned char)c * 0x0101010101010101ull;
    while (n && ((uintptr_t)dp & 7)) *dp++ = (unsigned char)c, n--;
    for (; n >= 8; n -= 8, dp += 8) *(uint64_t*)dp = v;
    while (n--) *dp++ = (unsigned char)c;
#endif
    return d;
}

int memcmp(const void* a, const void* b, size_t n) {
    const unsigned char* x = (const unsigned char*)a;
    const unsigned char* y = (const unsigned char*)b;
    for (size_t i = 0; i < n; i++)
        if (x[i] != y[i]) return x[i] - y[i];
    return 0;
}

void* memchr(const void* s, int c, size_t n) {
    const unsigned char* p = (const unsigned char*)s;
    for (size_t i = 0; i < n; i++)
        if (p[i] == (unsigned char)c) return (void*)(p + i);
    return 0;
}

size_t strlen(const char* s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

size_t strnlen(const char* s, size_t max) {
    size_t n = 0;
    while (n < max && s[n]) n++;
    return n;
}

int strcmp(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

int strncmp(const char* a, const char* b, size_t n) {
    for (; n; n--, a++, b++) {
        if (*a != *b) return (unsigned char)*a - (unsigned char)*b;
        if (!*a) return 0;
    }
    return 0;
}

char* strcpy(char* d, const char* s) {
    char* r = d;
    while ((*d++ = *s++)) {}
    return r;
}

char* strncpy(char* d, const char* s, size_t n) {
    size_t i = 0;
    for (; i < n && s[i]; i++) d[i] = s[i];
    for (; i < n; i++) d[i] = 0;
    return d;
}

size_t strlcpy(char* d, const char* s, size_t n) {
    size_t len = strlen(s);
    if (n) {
        size_t c = len < n - 1 ? len : n - 1;
        memcpy(d, s, c);
        d[c] = 0;
    }
    return len;
}

char* strcat(char* d, const char* s) {
    strcpy(d + strlen(d), s);
    return d;
}

char* strncat(char* d, const char* s, size_t n) {
    char* p = d + strlen(d);
    while (n-- && *s) *p++ = *s++;
    *p = 0;
    return d;
}

char* strchr(const char* s, int c) {
    for (;; s++) {
        if (*s == (char)c) return (char*)s;
        if (!*s) return 0;
    }
}

char* strrchr(const char* s, int c) {
    const char* r = 0;
    for (;; s++) {
        if (*s == (char)c) r = s;
        if (!*s) return (char*)r;
    }
}

char* strstr(const char* h, const char* n) {
    size_t nl = strlen(n);
    if (!nl) return (char*)h;
    for (; *h; h++)
        if (*h == *n && !strncmp(h, n, nl)) return (char*)h;
    return 0;
}
