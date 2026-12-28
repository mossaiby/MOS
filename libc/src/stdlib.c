/* Number conversion, sorting, random numbers, environment, system(). */
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <unistd.h>
#include <sys/stat.h>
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

/* Decimal and hexadecimal floating point.  Up to 19 significant digits are
   kept exactly in an integer; the result is formed with a single correctly
   rounded operation when it is exact (the classic fast path), otherwise in
   long double, which has 11 (x86_64) or 60 (aarch64) bits more than double. */
struct fparse {
    unsigned long long m;   /* significant digits */
    int exp;                /* power of 10 (decimal) or 2 (hex) */
    int hex, neg, special;  /* special: 1 inf, 2 nan */
    int inexact;            /* nonzero digits were dropped */
    int dropped;            /* digits not kept in m (decimal) */
    const char* digits;     /* where the decimal digits start */
    const char* end;
};

static int fp_parse(const char* s, struct fparse* f) {
    const char* p = s;
    memset(f, 0, sizeof *f);
    f->end = s;
    while (isspace((unsigned char)*p)) p++;
    if (*p == '-' || *p == '+') f->neg = *p++ == '-';
    if (!strncasecmp(p, "inf", 3)) {
        f->special = 1;
        f->end = p + (strncasecmp(p, "infinity", 8) ? 3 : 8);
        return 1;
    }
    if (!strncasecmp(p, "nan", 3)) {
        f->special = 2;
        p += 3;
        if (*p == '(') {
            const char* q = p + 1;
            while (isalnum((unsigned char)*q) || *q == '_') q++;
            if (*q == ')') p = q + 1;
        }
        f->end = p;
        return 1;
    }
    int any = 0, seen_point = 0;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X') &&
        (isxdigit((unsigned char)p[2]) || (p[2] == '.' && isxdigit((unsigned char)p[3])))) {
        f->hex = 1;
        p += 2;
        for (;; p++) {
            int d;
            if (*p == '.' && !seen_point) { seen_point = 1; continue; }
            if (isdigit((unsigned char)*p)) d = *p - '0';
            else if (isxdigit((unsigned char)*p)) d = (*p | 0x20) - 'a' + 10;
            else break;
            any = 1;
            if (f->m >> 60) {           /* 16 hex digits kept */
                if (d) f->inexact = 1;
                if (!seen_point) f->exp += 4;
            } else {
                f->m = f->m * 16 + (unsigned)d;
                if (seen_point) f->exp -= 4;
            }
        }
        if (!any) return 0;
        if (*p == 'p' || *p == 'P') {
            const char* q = p + 1;
            int eneg = 0;
            long e = 0;
            if (*q == '-' || *q == '+') eneg = *q++ == '-';
            if (isdigit((unsigned char)*q)) {
                while (isdigit((unsigned char)*q)) { if (e < 100000) e = e * 10 + (*q - '0'); q++; }
                f->exp += (int)(eneg ? -e : e);
                p = q;
            }
        }
        f->end = p;
        return 1;
    }
    int digits = 0;
    f->digits = p;
    for (;; p++) {
        if (*p == '.' && !seen_point) { seen_point = 1; continue; }
        if (!isdigit((unsigned char)*p)) break;
        any = 1;
        int d = *p - '0';
        if (digits < 19) {
            if (f->m || d) digits++;
            f->m = f->m * 10 + (unsigned)d;
            if (seen_point) f->exp--;
        } else {
            if (d) f->inexact = 1;
            if (!seen_point) f->exp++;
            f->dropped++;
        }
    }
    if (!any) return 0;
    if (*p == 'e' || *p == 'E') {
        const char* q = p + 1;
        int eneg = 0;
        long e = 0;
        if (*q == '-' || *q == '+') eneg = *q++ == '-';
        if (isdigit((unsigned char)*q)) {
            while (isdigit((unsigned char)*q)) { if (e < 100000) e = e * 10 + (*q - '0'); q++; }
            f->exp += (int)(eneg ? -e : e);
            p = q;
        }
    }
    f->end = p;
    return 1;
}

static const double g_pow10d[] = {
    1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11,
    1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22,
};

#if __LDBL_MAX_EXP__ > 1024
static long double pow10l_(int n) {
    long double r = 1, b = 10;
    while (n) {
        if (n & 1) r *= b;
        b *= b;
        n >>= 1;
    }
    return r;
}
#endif

#if __LDBL_MAX_EXP__ <= 1024
/* Unsigned big integers, 32-bit words, enough for 10^(343+800) * 2^1076 * 2^56. */
typedef struct { int n; unsigned w[200]; } big;

static void big_set(big* b, unsigned long long v) {
    b->n = 0;
    while (v) { b->w[b->n++] = (unsigned)v; v >>= 32; }
}

static void big_mul(big* b, unsigned k) {
    unsigned long long c = 0;
    for (int i = 0; i < b->n; i++) {
        c += (unsigned long long)b->w[i] * k;
        b->w[i] = (unsigned)c;
        c >>= 32;
    }
    if (c) b->w[b->n++] = (unsigned)c;
}

static void big_pow10(big* b, int e) {
    static const unsigned p[9] = {1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000};
    for (; e >= 9; e -= 9) big_mul(b, 1000000000u);
    if (e) big_mul(b, p[e]);
}

static void big_shl(big* b, int s) {
    if (!b->n || !s) return;
    int words = s / 32, bits = s % 32;
    if (bits) {
        unsigned c = 0;
        for (int i = 0; i < b->n; i++) {
            unsigned w = b->w[i];
            b->w[i] = w << bits | c;
            c = w >> (32 - bits);
        }
        if (c) b->w[b->n++] = c;
    }
    if (words) {
        memmove(b->w + words, b->w, (size_t)b->n * sizeof b->w[0]);
        memset(b->w, 0, (size_t)words * sizeof b->w[0]);
        b->n += words;
    }
}

static int big_cmp(const big* a, const big* b) {
    if (a->n != b->n) return a->n < b->n ? -1 : 1;
    for (int i = a->n - 1; i >= 0; i--)
        if (a->w[i] != b->w[i]) return a->w[i] < b->w[i] ? -1 : 1;
    return 0;
}

/* the parsed number (m, plus half a digit if digits were dropped, times 10^e10 * 2^e2)
   against c * 2^q: -1, 0 or 1 */
static int fp_cmp(const struct fparse* f, int e10, int e2, unsigned long long c, int q) {
    big a, b;
    int sticky = f->inexact;
    big_set(&a, f->m);
    if (f->dropped) { /* all the digits, up to 800 (a midpoint has fewer significant ones) */
        big_set(&a, 0);
        int n = 0, used = 0;
        sticky = 0;
        for (const char* p = f->digits; n < 19 + f->dropped; p++) {
            if (*p == '.') continue;
            unsigned d = (unsigned)(*p - '0');
            if (!n && !d && !a.n) continue; /* leading zeros */
            n++;
            if (used < 800) {
                big_mul(&a, 10);
                if (d) {
                    if (!a.n) a.n = 1, a.w[0] = 0;
                    unsigned long long t = (unsigned long long)a.w[0] + d;
                    a.w[0] = (unsigned)t;
                    for (int i = 1; t >> 32; i++) {
                        if (i == a.n) a.w[a.n++] = 0;
                        t = (unsigned long long)a.w[i] + 1;
                        a.w[i] = (unsigned)t;
                    }
                }
                used++;
            } else if (d) {
                sticky = 1;
            }
        }
        e10 -= used - (n - f->dropped); /* the kept 19 digits' exponent, less the extra digits used */
    }
    if (sticky) { big_mul(&a, 2); a.w[0] |= 1; q++; } /* 2a+1 against c*2^(q+1) */
    big_set(&b, c);
    if (e10 >= 0) big_pow10(&a, e10);
    else big_pow10(&b, -e10);
    q -= e2;
    if (q >= 0) big_shl(&b, q);
    else big_shl(&a, -q);
    return big_cmp(&a, &b);
}

static long double fp_exact(const struct fparse* f) {
    int e10 = f->hex ? 0 : f->exp, e2 = f->hex ? f->exp : 0;
    if (e10 > 310 || e2 > 1100) return __builtin_inf();
    if (e10 < -343 || e2 < -1200) return 0;
    /* an estimate a few ulps off, then corrected one ulp at a time */
    double z = (double)f->m;
    if (f->hex) z = ldexpl(z, e2);
    for (int t = e10; t > 0; t -= 22) z *= g_pow10d[t > 22 ? 22 : t];
    for (int t = e10; t < 0; t += 22) z /= g_pow10d[-t > 22 ? 22 : -t];
    if (z - z != 0) z = __DBL_MAX__;
    if (z == 0) z = __DBL_DENORM_MIN__;
    union { double d; unsigned long long u; } b = {z};
    for (;;) {
        int ex = (int)(b.u >> 52), k = ex ? ex - 1075 : -1074;
        unsigned long long m = b.u & ((1ull << 52) - 1);
        if (ex) m |= 1ull << 52;
        int c = fp_cmp(f, e10, e2, 2 * m + 1, k - 1); /* halfway to the next double up */
        if (c > 0 || (c == 0 && (m & 1))) {
            if (b.u == 0x7fefffffffffffffull) return __builtin_inf();
            b.u++;
            continue;
        }
        if (m == 1ull << 52 && ex > 1) c = fp_cmp(f, e10, e2, 4 * m - 1, k - 2); /* the gap below halves */
        else c = fp_cmp(f, e10, e2, 2 * m - 1, k - 1);
        if (c < 0 || (c == 0 && (m & 1))) {
            if (b.u == 1) return 0;
            b.u--;
            continue;
        }
        return b.d;
    }
}
#endif

static long double fp_value(const struct fparse* f) {
    if (f->m == 0) return 0;
#if __LDBL_MAX_EXP__ <= 1024 /* long double is double (ARMv7): no spare bits, round exactly */
    return fp_exact(f);
#else
    long double v = (long double)f->m;
    if (f->inexact) v += 0.5L;   /* sticky: break ties upward */
    if (f->hex) return ldexpl(v, f->exp);
    int e = f->exp;
    if (e > 5000) return v * 1e4000L * 1e4000L;
    if (e < -5100) return 0;
    if (e >= 0) return v * pow10l_(e);
    while (e < -4000) { v /= 1e4000L; e += 4000; }
    return v / pow10l_(-e);
#endif
}

long double strtold(const char* s, char** end) {
    struct fparse f;
    int ok = fp_parse(s, &f);
    if (end) *end = (char*)f.end;
    if (!ok) return 0;
    long double v = f.special == 1 ? (long double)__builtin_inf()
                  : f.special == 2 ? (long double)__builtin_nan("") : fp_value(&f);
    if (!f.special && f.m && (v == 0 || v - v != 0)) errno = ERANGE;
    return f.neg ? -v : v;
}

double strtod(const char* s, char** end) {
    struct fparse f;
    int ok = fp_parse(s, &f);
    if (end) *end = (char*)f.end;
    if (!ok) return 0;
    double v;
    if (f.special == 1) v = __builtin_inf();
    else if (f.special == 2) v = __builtin_nan("");
    else if (!f.hex && !f.inexact && f.m < (1ull << 53) && f.exp >= -22 && f.exp <= 22)
        v = f.exp >= 0 ? (double)f.m * g_pow10d[f.exp] : (double)f.m / g_pow10d[-f.exp];
    else
        v = (double)fp_value(&f);
    if (!f.special && f.m && (v == 0 || v - v != 0)) errno = ERANGE;
    return f.neg ? -v : v;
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

#include <fcntl.h>

static unsigned g_tmp_seq;

/* Fills the trailing XXXXXX of tmpl; returns 0, or -1 for a bad template. */
static int fill_template(char* tmpl, unsigned n) {
    size_t len = strlen(tmpl);
    if (len < 6 || strcmp(tmpl + len - 6, "XXXXXX")) { errno = EINVAL; return -1; }
    static const char set[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    unsigned long v = (unsigned long)getpid() * 2654435761u + n * 40503u + (unsigned long)mos_uptime_ms();
    for (int i = 0; i < 6; i++) { tmpl[len - 6 + i] = set[v % 36]; v /= 36; }
    return 0;
}

int mkstemp(char* tmpl) {
    for (int tries = 0; tries < 100; tries++) {
        if (fill_template(tmpl, ++g_tmp_seq)) return -1;
        int fd = open(tmpl, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0 || errno != EEXIST) return fd;
        memcpy(tmpl + strlen(tmpl) - 6, "XXXXXX", 6);
    }
    errno = EEXIST;
    return -1;
}

char* mktemp(char* tmpl) {
    for (int tries = 0; tries < 100; tries++) {
        if (fill_template(tmpl, ++g_tmp_seq)) { tmpl[0] = 0; return tmpl; }
        struct stat st;
        if (stat(tmpl, &st) < 0) return tmpl;
        memcpy(tmpl + strlen(tmpl) - 6, "XXXXXX", 6);
    }
    tmpl[0] = 0;
    return tmpl;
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

/* stores a copy of s, unlike POSIX, which keeps s itself: later changes to s are not seen */
int putenv(char* s) {
    char* eq = s ? strchr(s, '=') : 0;
    if (!eq || eq == s) { errno = EINVAL; return -1; }
    size_t n = (size_t)(eq - s);
    char name[256];
    if (n >= sizeof name) { errno = EINVAL; return -1; }
    memcpy(name, s, n);
    name[n] = 0;
    return setenv(name, eq + 1, 1);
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

/* MOS has no symbolic links, so the canonical name is the absolute path with
   ".", ".." and repeated slashes removed; the file must exist. */
char* realpath(const char* path, char* resolved) {
    char buf[PATH_MAX];
    if (!path) { errno = EINVAL; return 0; }
    if (!*path) { errno = ENOENT; return 0; }
    size_t n = 0;
    if (*path != '/') {
        if (!getcwd(buf, sizeof buf)) return 0;
        n = strlen(buf);
        if (n == 1) n = 0;           /* "/" */
    }
    const char* p = path;
    while (*p) {
        while (*p == '/') p++;
        const char* q = p;
        while (*q && *q != '/') q++;
        size_t len = (size_t)(q - p);
        if (len == 0) break;
        if (len == 1 && p[0] == '.') {
        } else if (len == 2 && p[0] == '.' && p[1] == '.') {
            while (n > 0 && buf[n - 1] != '/') n--;
            if (n > 0) n--;
        } else {
            if (n + 1 + len >= sizeof buf) { errno = ENAMETOOLONG; return 0; }
            buf[n++] = '/';
            memcpy(buf + n, p, len);
            n += len;
        }
        p = q;
    }
    if (n == 0) buf[n++] = '/';
    buf[n] = 0;
    struct stat st;
    if (stat(buf, &st) < 0) return 0;
    if (!resolved && !(resolved = malloc(PATH_MAX))) { errno = ENOMEM; return 0; }
    memcpy(resolved, buf, n + 1);
    return resolved;
}

#include <inttypes.h>
intmax_t strtoimax(const char* s, char** end, int base) { return strtoll(s, end, base); }
uintmax_t strtoumax(const char* s, char** end, int base) { return strtoull(s, end, base); }
