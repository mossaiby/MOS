/* Number conversion, sorting, random numbers, environment, system(). */
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <mos/mos.h>
#include "libc_internal.h"

static unsigned long long parse_unsigned(const char* s, char** end, int base, int* neg, int* ok) {
    const char* p = s;
    while (isspace((unsigned char)*p)) p++;
    *neg = 0;
    if (*p == '-' || *p == '+') *neg = *p++ == '-';
    if ((base == 0 || base == 16) && p[0] == '0' && (p[1] == 'x' || p[1] == 'X') && isxdigit((unsigned char)p[2])) {
        p += 2;
        base = 16;
    } else if (base == 0 && p[0] == '0') {
        base = 8;
    } else if (base == 0) {
        base = 10;
    }
    unsigned long long v = 0;
    int any = 0, overflow = 0;
    for (;; p++) {
        int d;
        if (isdigit((unsigned char)*p)) d = *p - '0';
        else if (isalpha((unsigned char)*p)) d = tolower((unsigned char)*p) - 'a' + 10;
        else break;
        if (d >= base) break;
        if (v > (ULLONG_MAX - (unsigned)d) / (unsigned)base) overflow = 1;
        v = v * (unsigned)base + (unsigned)d;
        any = 1;
    }
    if (end) *end = (char*)(any ? p : s);
    *ok = !overflow;
    return overflow ? ULLONG_MAX : v;
}

long long strtoll(const char* s, char** end, int base) {
    int neg, ok;
    unsigned long long v = parse_unsigned(s, end, base, &neg, &ok);
    if (!ok || (!neg && v > (unsigned long long)LLONG_MAX) || (neg && v > (unsigned long long)LLONG_MAX + 1)) {
        errno = ERANGE;
        return neg ? LLONG_MIN : LLONG_MAX;
    }
    return neg ? (long long)(0 - v) : (long long)v;
}

unsigned long long strtoull(const char* s, char** end, int base) {
    int neg, ok;
    unsigned long long v = parse_unsigned(s, end, base, &neg, &ok);
    if (!ok) { errno = ERANGE; return ULLONG_MAX; }
    return neg ? 0 - v : v;
}

long strtol(const char* s, char** end, int base) { return (long)strtoll(s, end, base); }
unsigned long strtoul(const char* s, char** end, int base) { return (unsigned long)strtoull(s, end, base); }
int atoi(const char* s) { return (int)strtol(s, 0, 10); }
long atol(const char* s) { return strtol(s, 0, 10); }
long long atoll(const char* s) { return strtoll(s, 0, 10); }

double strtod(const char* s, char** end) {
    const char* p = s;
    while (isspace((unsigned char)*p)) p++;
    int neg = 0;
    if (*p == '-' || *p == '+') neg = *p++ == '-';
    if (!strncasecmp(p, "inf", 3)) {
        if (end) *end = (char*)(p + (strncasecmp(p, "infinity", 8) ? 3 : 8));
        return neg ? -__builtin_inf() : __builtin_inf();
    }
    if (!strncasecmp(p, "nan", 3)) {
        if (end) *end = (char*)(p + 3);
        return __builtin_nan("");
    }
    double v = 0;
    int any = 0;
    while (isdigit((unsigned char)*p)) { v = v * 10 + (*p++ - '0'); any = 1; }
    if (*p == '.') {
        p++;
        double scale = 0.1;
        while (isdigit((unsigned char)*p)) { v += (*p++ - '0') * scale; scale *= 0.1; any = 1; }
    }
    if (any && (*p == 'e' || *p == 'E')) {
        const char* q = p + 1;
        int eneg = 0, e = 0;
        if (*q == '-' || *q == '+') eneg = *q++ == '-';
        if (isdigit((unsigned char)*q)) {
            while (isdigit((unsigned char)*q)) e = e * 10 + (*q++ - '0');
            double f = 1;
            double b = 10;
            while (e) { if (e & 1) f *= b; b *= b; e >>= 1; }
            v = eneg ? v / f : v * f;
            p = q;
        }
    }
    if (end) *end = (char*)(any ? p : s);
    return neg ? -v : v;
}
float strtof(const char* s, char** end) { return (float)strtod(s, end); }
double atof(const char* s) { return strtod(s, 0); }

int abs(int x) { return x < 0 ? -x : x; }
long labs(long x) { return x < 0 ? -x : x; }
long long llabs(long long x) { return x < 0 ? -x : x; }
div_t div(int a, int b) { div_t r = {a / b, a % b}; return r; }
ldiv_t ldiv(long a, long b) { ldiv_t r = {a / b, a % b}; return r; }

static unsigned long long g_rand = 1;
int rand(void) {
    g_rand = g_rand * 6364136223846793005ULL + 1442695040888963407ULL;
    return (int)((g_rand >> 33) & RAND_MAX);
}
void srand(unsigned seed) { g_rand = seed; }

static void swap_bytes(char* a, char* b, size_t n) {
    while (n--) { char t = *a; *a++ = *b; *b++ = t; }
}

static void qsort_r(char* base, size_t n, size_t sz, int (*cmp)(const void*, const void*)) {
    while (n > 8) {
        char* mid = base + (n / 2) * sz;
        char* last = base + (n - 1) * sz;
        if (cmp(mid, base) < 0) swap_bytes(mid, base, sz);
        if (cmp(last, mid) < 0) {
            swap_bytes(last, mid, sz);
            if (cmp(mid, base) < 0) swap_bytes(mid, base, sz);
        }
        swap_bytes(mid, last - sz, sz); /* pivot at n-2 */
        char* piv = last - sz;
        size_t i = 0, j = n - 2;
        for (;;) {
            while (cmp(base + (++i) * sz, piv) < 0) {}
            while (j > 0 && cmp(piv, base + (--j) * sz) < 0) {}
            if (i >= j) break;
            swap_bytes(base + i * sz, base + j * sz, sz);
        }
        swap_bytes(base + i * sz, piv, sz);
        /* recurse into the smaller part */
        size_t left = i, right = n - i - 1;
        if (left < right) {
            qsort_r(base, left, sz, cmp);
            base += (i + 1) * sz;
            n = right;
        } else {
            qsort_r(base + (i + 1) * sz, right, sz, cmp);
            n = left;
        }
    }
    for (size_t i = 1; i < n; i++)
        for (size_t j = i; j > 0 && cmp(base + (j - 1) * sz, base + j * sz) > 0; j--)
            swap_bytes(base + (j - 1) * sz, base + j * sz, sz);
}

void qsort(void* base, size_t n, size_t size, int (*cmp)(const void*, const void*)) {
    if (n > 1 && size) qsort_r((char*)base, n, size, cmp);
}

void* bsearch(const void* key, const void* base, size_t n, size_t size, int (*cmp)(const void*, const void*)) {
    const char* b = (const char*)base;
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        int c = cmp(key, b + mid * size);
        if (c == 0) return (void*)(b + mid * size);
        if (c < 0) hi = mid;
        else lo = mid + 1;
    }
    return 0;
}

/* ---- environment: copy-on-first-write private array */
static char** g_env;
static int g_env_n, g_env_cap;

void __mos_env_init(void) {}

/* Make environ our own malloc'd array (once, or again if the program replaced environ). */
static int env_own(void) {
    if (g_env && environ == g_env) return 0;
    int n = 0;
    while (environ && environ[n]) n++;
    int cap = n + 16;
    char** e = (char**)calloc((size_t)cap, sizeof(char*));
    if (!e) { errno = ENOMEM; return -1; }
    for (int i = 0; i < n; i++) {
        if (!(e[i] = strdup(environ[i]))) {
            while (i--) free(e[i]);
            free(e);
            errno = ENOMEM;
            return -1;
        }
    }
    g_env = environ = e; /* an older array the program dropped is not ours to free */
    g_env_n = n;
    g_env_cap = cap;
    return 0;
}

static int env_find(const char* name, size_t len) {
    for (int i = 0; environ && environ[i]; i++)
        if (!strncmp(environ[i], name, len) && environ[i][len] == '=') return i;
    return -1;
}

char* getenv(const char* name) {
    size_t len = strlen(name);
    int i = env_find(name, len);
    return i < 0 ? 0 : environ[i] + len + 1;
}

int setenv(const char* name, const char* value, int overwrite) {
    if (!name || !*name || strchr(name, '=')) { errno = EINVAL; return -1; }
    if (env_own()) return -1;
    size_t len = strlen(name);
    int i = env_find(name, len);
    if (i >= 0 && !overwrite) return 0;
    if (!value) value = "";
    char* kv = (char*)malloc(len + strlen(value) + 2);
    if (!kv) return -1;
    strcpy(kv, name);
    kv[len] = '=';
    strcpy(kv + len + 1, value);
    if (i >= 0) {
        free(g_env[i]);
        g_env[i] = kv;
        return 0;
    }
    if (g_env_n + 1 >= g_env_cap) {
        char** n = (char**)realloc(g_env, (size_t)g_env_cap * 2 * sizeof(char*));
        if (!n) { /* keep the old array intact and don't leak the new string */
            free(kv);
            errno = ENOMEM;
            return -1;
        }
        g_env_cap *= 2;
        g_env = environ = n;
    }
    g_env[g_env_n++] = kv;
    g_env[g_env_n] = 0;
    return 0;
}

int unsetenv(const char* name) {
    if (!name || !*name || strchr(name, '=')) { errno = EINVAL; return -1; }
    if (env_own()) return -1;
    int i = env_find(name, strlen(name));
    if (i < 0) return 0;
    free(g_env[i]);
    memmove(&g_env[i], &g_env[i + 1], (size_t)(g_env_n - i) * sizeof(char*));
    g_env_n--;
    return 0;
}

int system(const char* cmd) {
    if (!cmd) return 1;
    char* argv[] = {(char*)"sh", (char*)"-c", (char*)cmd, 0};
    pid_t pid = mos_spawn("/bin/sh", argv, environ, 0, 0);
    if (pid < 0) return -1;
    int st = 0;
    waitpid(pid, &st, 0);
    return st;
}
