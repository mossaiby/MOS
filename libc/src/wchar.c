/* Wide characters, the UTF-8 multibyte encoding, wide-character classification and I/O, and
 * the one locale ("C", UTF-8). */
#include <errno.h>
#include <langinfo.h>
#include <limits.h>
#include <locale.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <wchar.h>
#include <wctype.h>

/* ------------------------------------------------------------------ strings */

size_t wcslen(const wchar_t* s) {
    const wchar_t* p = s;
    while (*p) p++;
    return (size_t)(p - s);
}
size_t wcsnlen(const wchar_t* s, size_t n) {
    size_t i = 0;
    while (i < n && s[i]) i++;
    return i;
}
wchar_t* wcscpy(wchar_t* d, const wchar_t* s) {
    wchar_t* r = d;
    while ((*d++ = *s++)) {}
    return r;
}
wchar_t* wcsncpy(wchar_t* d, const wchar_t* s, size_t n) {
    size_t i = 0;
    for (; i < n && s[i]; i++) d[i] = s[i];
    for (; i < n; i++) d[i] = 0;
    return d;
}
wchar_t* wcscat(wchar_t* d, const wchar_t* s) {
    wcscpy(d + wcslen(d), s);
    return d;
}
wchar_t* wcsncat(wchar_t* d, const wchar_t* s, size_t n) {
    wchar_t* p = d + wcslen(d);
    size_t i = 0;
    for (; i < n && s[i]; i++) p[i] = s[i];
    p[i] = 0;
    return d;
}
int wcscmp(const wchar_t* a, const wchar_t* b) {
    while (*a && *a == *b) a++, b++;
    return *a < *b ? -1 : *a > *b;
}
int wcsncmp(const wchar_t* a, const wchar_t* b, size_t n) {
    for (; n; n--, a++, b++) {
        if (*a != *b) return *a < *b ? -1 : 1;
        if (!*a) return 0;
    }
    return 0;
}
int wcscoll(const wchar_t* a, const wchar_t* b) { return wcscmp(a, b); }
size_t wcsxfrm(wchar_t* d, const wchar_t* s, size_t n) {
    size_t len = wcslen(s);
    if (n) wcsncpy(d, s, len < n ? len + 1 : n);
    return len;
}
wchar_t* wcschr(const wchar_t* s, wchar_t c) {
    for (;; s++) {
        if (*s == c) return (wchar_t*)s;
        if (!*s) return 0;
    }
}
wchar_t* wcsrchr(const wchar_t* s, wchar_t c) {
    const wchar_t* r = 0;
    for (;; s++) {
        if (*s == c) r = s;
        if (!*s) return (wchar_t*)r;
    }
}
wchar_t* wcsstr(const wchar_t* h, const wchar_t* n) {
    size_t len = wcslen(n);
    if (!len) return (wchar_t*)h;
    for (; *h; h++)
        if (*h == *n && !wcsncmp(h, n, len)) return (wchar_t*)h;
    return 0;
}
size_t wcsspn(const wchar_t* s, const wchar_t* accept) {
    size_t i = 0;
    while (s[i] && wcschr(accept, s[i])) i++;
    return i;
}
size_t wcscspn(const wchar_t* s, const wchar_t* reject) {
    size_t i = 0;
    while (s[i] && !wcschr(reject, s[i])) i++;
    return i;
}
wchar_t* wcspbrk(const wchar_t* s, const wchar_t* accept) {
    s += wcscspn(s, accept);
    return *s ? (wchar_t*)s : 0;
}
wchar_t* wcstok(wchar_t* s, const wchar_t* delim, wchar_t** save) {
    if (!s) s = *save;
    if (!s) return 0;
    s += wcsspn(s, delim);
    if (!*s) {
        *save = 0;
        return 0;
    }
    wchar_t* e = s + wcscspn(s, delim);
    if (*e) *e++ = 0;
    else e = 0;
    *save = e;
    return s;
}
wchar_t* wcsdup(const wchar_t* s) {
    size_t n = wcslen(s) + 1;
    wchar_t* d = malloc(n * sizeof(wchar_t));
    if (d) wmemcpy(d, s, n);
    return d;
}
int wcscasecmp(const wchar_t* a, const wchar_t* b) {
    for (;; a++, b++) {
        wint_t x = towlower((wint_t)*a), y = towlower((wint_t)*b);
        if (x != y) return x < y ? -1 : 1;
        if (!x) return 0;
    }
}

wchar_t* wmemchr(const wchar_t* s, wchar_t c, size_t n) {
    for (; n; n--, s++)
        if (*s == c) return (wchar_t*)s;
    return 0;
}
int wmemcmp(const wchar_t* a, const wchar_t* b, size_t n) {
    for (; n; n--, a++, b++)
        if (*a != *b) return *a < *b ? -1 : 1;
    return 0;
}
wchar_t* wmemcpy(wchar_t* d, const wchar_t* s, size_t n) {
    memcpy(d, s, n * sizeof(wchar_t));
    return d;
}
wchar_t* wmemmove(wchar_t* d, const wchar_t* s, size_t n) {
    memmove(d, s, n * sizeof(wchar_t));
    return d;
}
wchar_t* wmemset(wchar_t* d, wchar_t c, size_t n) {
    for (size_t i = 0; i < n; i++) d[i] = c;
    return d;
}

/* ------------------------------------------------------------------ UTF-8 */

static mbstate_t g_mbrtowc, g_mbrlen, g_wcrtomb, g_mbsrtowcs, g_wcsrtombs;

int mbsinit(const mbstate_t* ps) { return !ps || !ps->left; }

size_t mbrtowc(wchar_t* pwc, const char* s, size_t n, mbstate_t* ps) {
    if (!ps) ps = &g_mbrtowc;
    if (!s) {
        s = "";
        n = 1;
        pwc = 0;
    }
    if (!n) return (size_t)-2;
    const unsigned char* p = (const unsigned char*)s;
    unsigned wc = ps->wc;
    int left = ps->left, len = ps->len;
    size_t used = 0;
    if (!left) {
        unsigned c = p[used++];
        if (c < 0x80) {
            if (pwc) *pwc = (wchar_t)c;
            return c ? 1 : 0;
        }
        if (c >= 0xC2 && c <= 0xDF) { wc = c & 0x1F; left = 1; }
        else if (c >= 0xE0 && c <= 0xEF) { wc = c & 0x0F; left = 2; }
        else if (c >= 0xF0 && c <= 0xF4) { wc = c & 0x07; left = 3; }
        else goto bad;
        len = left + 1;
    }
    while (left && used < n) {
        unsigned c = p[used++];
        if ((c & 0xC0) != 0x80) goto bad;
        wc = (wc << 6) | (c & 0x3F);
        left--;
    }
    if (left) {
        ps->wc = wc;
        ps->left = left;
        ps->len = len;
        return (size_t)-2;
    }
    ps->wc = 0;
    ps->left = 0;
    /* overlong forms, UTF-16 surrogates and values above U+10FFFF are not UTF-8 */
    if ((len == 3 && wc < 0x800) || (len == 4 && wc < 0x10000) || (wc >= 0xD800 && wc <= 0xDFFF) || wc > 0x10FFFF)
        goto bad;
    if (pwc) *pwc = (wchar_t)wc;
    return wc ? used : 0;
bad:
    ps->wc = 0;
    ps->left = 0;
    errno = EILSEQ;
    return (size_t)-1;
}

size_t mbrlen(const char* s, size_t n, mbstate_t* ps) { return mbrtowc(0, s, n, ps ? ps : &g_mbrlen); }

size_t wcrtomb(char* s, wchar_t wc, mbstate_t* ps) {
    (void)ps;
    (void)g_wcrtomb;
    char tmp[4];
    if (!s) {
        s = tmp;
        wc = 0;
    }
    uint32_t c = (uint32_t)wc;
    if (c < 0x80) {
        s[0] = (char)c;
        return 1;
    }
    if (c < 0x800) {
        s[0] = (char)(0xC0 | (c >> 6));
        s[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    }
    if ((c >= 0xD800 && c <= 0xDFFF) || c > 0x10FFFF) {
        errno = EILSEQ;
        return (size_t)-1;
    }
    if (c < 0x10000) {
        s[0] = (char)(0xE0 | (c >> 12));
        s[1] = (char)(0x80 | ((c >> 6) & 0x3F));
        s[2] = (char)(0x80 | (c & 0x3F));
        return 3;
    }
    s[0] = (char)(0xF0 | (c >> 18));
    s[1] = (char)(0x80 | ((c >> 12) & 0x3F));
    s[2] = (char)(0x80 | ((c >> 6) & 0x3F));
    s[3] = (char)(0x80 | (c & 0x3F));
    return 4;
}

size_t mbsnrtowcs(wchar_t* d, const char** src, size_t nms, size_t n, mbstate_t* ps) {
    if (!ps) ps = &g_mbsrtowcs;
    const char* s = *src;
    size_t count = 0;
    while (!d || count < n) {
        wchar_t wc;
        size_t r = mbrtowc(&wc, s, nms, ps);
        if (r == (size_t)-1) {
            if (d) *src = s;
            return r;
        }
        if (r == (size_t)-2) {   /* the limit cut a character */
            if (d) *src = s + nms;
            return count;
        }
        if (r == 0) {
            if (d) {
                d[count] = 0;
                *src = 0;
            }
            return count;
        }
        if (d) d[count] = wc;
        count++;
        s += r;
        nms -= r;
    }
    *src = s;
    return count;
}
size_t mbsrtowcs(wchar_t* d, const char** src, size_t n, mbstate_t* ps) {
    return mbsnrtowcs(d, src, (size_t)-1, n, ps);
}

size_t wcsnrtombs(char* d, const wchar_t** src, size_t nwc, size_t n, mbstate_t* ps) {
    (void)ps;
    (void)g_wcsrtombs;
    const wchar_t* s = *src;
    size_t count = 0;
    for (; nwc; nwc--, s++) {
        char tmp[4];
        size_t r = wcrtomb(tmp, *s, 0);
        if (r == (size_t)-1) {
            if (d) *src = s;
            return r;
        }
        if (!*s) {
            if (d) {
                if (count >= n) break;
                d[count] = 0;
                *src = 0;
            }
            return count;
        }
        if (d) {
            if (count + r > n) break;
            memcpy(d + count, tmp, r);
        }
        count += r;
    }
    if (d) *src = s;
    return count;
}
size_t wcsrtombs(char* d, const wchar_t** src, size_t n, mbstate_t* ps) {
    return wcsnrtombs(d, src, (size_t)-1, n, ps);
}

wint_t btowc(int c) { return c >= 0 && c < 0x80 ? (wint_t)c : WEOF; }
int wctob(wint_t c) { return c < 0x80 ? (int)c : EOF; }

int mblen(const char* s, size_t n) {
    static mbstate_t st;
    if (!s) {
        memset(&st, 0, sizeof st);
        return 0;
    }
    size_t r = mbrtowc(0, s, n, &st);
    if (r == (size_t)-2) {
        memset(&st, 0, sizeof st);
        errno = EILSEQ;
        return -1;
    }
    return (int)r;
}
int mbtowc(wchar_t* pwc, const char* s, size_t n) {
    if (!s) return 0;
    mbstate_t st = {0, 0, 0};
    size_t r = mbrtowc(pwc, s, n, &st);
    if (r == (size_t)-2) {
        errno = EILSEQ;
        return -1;
    }
    return (int)r;
}
int wctomb(char* s, wchar_t wc) {
    if (!s) return 0;
    return (int)wcrtomb(s, wc, 0);
}
size_t mbstowcs(wchar_t* d, const char* s, size_t n) {
    mbstate_t st = {0, 0, 0};
    return mbsrtowcs(d, &s, n, &st);
}
size_t wcstombs(char* d, const wchar_t* s, size_t n) {
    return wcsrtombs(d, &s, n, 0);
}

/* ------------------------------------------------------------------ classification */

static int in(wint_t c, wint_t lo, wint_t hi) { return c >= lo && c <= hi; }

/* letters with an upper and a lower case form: the mapping is an offset, or alternating
   pairs (even code upper, odd lower) */
wint_t towlower(wint_t c) {
    if (in(c, 'A', 'Z')) return c + 32;
    if (c < 0x80) return c;
    if (in(c, 0xC0, 0xDE) && c != 0xD7) return c + 32;
    if (in(c, 0x100, 0x137) || in(c, 0x14A, 0x177)) return c | 1;
    if (in(c, 0x139, 0x148) || in(c, 0x179, 0x17E)) return (c & 1) ? c + 1 : c;
    if (c == 0x178) return 0xFF;
    if (in(c, 0x391, 0x3A9) && c != 0x3A2) return c + 32;
    if (in(c, 0x410, 0x42F)) return c + 32;
    if (in(c, 0x400, 0x40F)) return c + 80;
    return c;
}
wint_t towupper(wint_t c) {
    if (in(c, 'a', 'z')) return c - 32;
    if (c < 0x80) return c;
    if (in(c, 0xE0, 0xFE) && c != 0xF7) return c - 32;
    if (c == 0xFF) return 0x178;
    if (in(c, 0x100, 0x137) || in(c, 0x14A, 0x177)) return c & ~1u;
    if (in(c, 0x139, 0x148) || in(c, 0x179, 0x17E)) return (c & 1) ? c : c - 1;
    if (in(c, 0x3B1, 0x3C9) && c != 0x3C2) return c - 32;
    if (in(c, 0x430, 0x44F)) return c - 32;
    if (in(c, 0x450, 0x45F)) return c - 80;
    return c;
}
int iswupper(wint_t c) { return towlower(c) != c; }
int iswlower(wint_t c) { return towupper(c) != c || c == 0xDF || c == 0x3C2; }

int iswspace(wint_t c) {
    return c == ' ' || in(c, '\t', '\r') || c == 0x85 || c == 0x1680 || in(c, 0x2000, 0x2006) ||
           in(c, 0x2008, 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x205F || c == 0x3000;
}
int iswblank(wint_t c) { return c == ' ' || c == '\t' || c == 0x1680 || in(c, 0x2000, 0x2006) || in(c, 0x2008, 0x200A) || c == 0x205F || c == 0x3000; }
int iswcntrl(wint_t c) { return c < 0x20 || in(c, 0x7F, 0x9F) || c == 0x2028 || c == 0x2029; }
int iswdigit(wint_t c) { return in(c, '0', '9'); }
int iswxdigit(wint_t c) { return in(c, '0', '9') || in(c | 32, 'a', 'f'); }
int iswprint(wint_t c) {
    if (c < 0xFF) return in(c, 0x20, 0x7E) || c >= 0xA0;
    if (in(c, 0xD800, 0xDFFF) || c > 0x10FFFF || c == 0x2028 || c == 0x2029) return 0;
    return (c & 0xFFFE) != 0xFFFE;
}
/* punctuation and symbols outside ASCII: Latin-1 symbols, general punctuation, currency,
   arrows, mathematical operators, box drawing and other symbol blocks, CJK punctuation */
static int sym(wint_t c) {
    return (in(c, 0xA1, 0xBF) && c != 0xAA && c != 0xB5 && c != 0xBA) || c == 0xD7 || c == 0xF7 ||
           in(c, 0x2010, 0x2027) || in(c, 0x2030, 0x205E) || in(c, 0x2070, 0x2BFF) || in(c, 0x3001, 0x303F) ||
           in(c, 0xFF01, 0xFF0F) || in(c, 0xFF1A, 0xFF20) || in(c, 0xFF3B, 0xFF40) || in(c, 0xFF5B, 0xFF65) ||
           in(c, 0x1F000, 0x1FAFF);
}
int iswalpha(wint_t c) {
    if (c < 0x80) return in(c | 32, 'a', 'z');
    return iswprint(c) && !iswspace(c) && !sym(c) && c >= 0xAA && !in(c, 0x300, 0x36F);
}
int iswalnum(wint_t c) { return iswalpha(c) || iswdigit(c); }
int iswpunct(wint_t c) {
    if (c < 0x80) return in(c, 0x21, 0x7E) && !in(c | 32, 'a', 'z') && !in(c, '0', '9');
    return sym(c);
}
int iswgraph(wint_t c) { return iswprint(c) && !iswspace(c); }

static const char* const g_classes[] = {"alnum", "alpha", "blank", "cntrl", "digit", "graph",
                                        "lower", "print", "punct", "space", "upper", "xdigit"};
wctype_t wctype(const char* name) {
    for (int i = 0; i < 12; i++)
        if (!strcmp(name, g_classes[i])) return i + 1;
    return 0;
}
int iswctype(wint_t c, wctype_t t) {
    switch (t) {
    case 1: return iswalnum(c);
    case 2: return iswalpha(c);
    case 3: return iswblank(c);
    case 4: return iswcntrl(c);
    case 5: return iswdigit(c);
    case 6: return iswgraph(c);
    case 7: return iswlower(c);
    case 8: return iswprint(c);
    case 9: return iswpunct(c);
    case 10: return iswspace(c);
    case 11: return iswupper(c);
    case 12: return iswxdigit(c);
    }
    return 0;
}
wctrans_t wctrans(const char* name) { return !strcmp(name, "tolower") ? 1 : !strcmp(name, "toupper") ? 2 : 0; }
wint_t towctrans(wint_t c, wctrans_t t) { return t == 1 ? towlower(c) : t == 2 ? towupper(c) : c; }

/* columns on a terminal: 0 for combining marks, 2 for East Asian wide characters, -1 when
   not printable */
int wcwidth(wchar_t wc) {
    wint_t c = (wint_t)wc;
    if (!c) return 0;
    if (!iswprint(c)) return -1;
    if (in(c, 0x300, 0x36F) || in(c, 0x200B, 0x200F) || in(c, 0xFE00, 0xFE0F) || in(c, 0x20D0, 0x20FF)) return 0;
    if (in(c, 0x1100, 0x115F) || in(c, 0x2E80, 0x303E) || in(c, 0x3041, 0x33FF) || in(c, 0x3400, 0x4DBF) ||
        in(c, 0x4E00, 0x9FFF) || in(c, 0xA000, 0xA4CF) || in(c, 0xAC00, 0xD7A3) || in(c, 0xF900, 0xFAFF) ||
        in(c, 0xFE30, 0xFE4F) || in(c, 0xFF00, 0xFF60) || in(c, 0xFFE0, 0xFFE6) || in(c, 0x1F300, 0x1F64F) ||
        in(c, 0x1F900, 0x1F9FF) || in(c, 0x20000, 0x3FFFD))
        return 2;
    return 1;
}
int wcswidth(const wchar_t* s, size_t n) {
    int w = 0;
    for (; n && *s; n--, s++) {
        int c = wcwidth(*s);
        if (c < 0) return -1;
        w += c;
    }
    return w;
}

/* ------------------------------------------------------------------ numbers */

/* the narrow functions do the work on a UTF-8 copy; *end is mapped back by counting */
static char* narrow(const wchar_t* s, char* buf, size_t cap) {
    size_t i = 0;
    while (s[i] && i + 1 < cap) {
        buf[i] = s[i] < 0x80 ? (char)s[i] : '\x01';   /* numbers are ASCII */
        i++;
    }
    buf[i] = 0;
    return buf;
}
#define WCONV(name, type, call)                                                     \
    type name {                                                                     \
        char buf[256], *e;                                                          \
        narrow(s, buf, sizeof buf);                                                 \
        type v = call;                                                              \
        if (end) *end = (wchar_t*)s + (e - buf);                                    \
        return v;                                                                   \
    }
WCONV(wcstol(const wchar_t* s, wchar_t** end, int base), long, strtol(buf, &e, base))
WCONV(wcstoul(const wchar_t* s, wchar_t** end, int base), unsigned long, strtoul(buf, &e, base))
WCONV(wcstoll(const wchar_t* s, wchar_t** end, int base), long long, strtoll(buf, &e, base))
WCONV(wcstoull(const wchar_t* s, wchar_t** end, int base), unsigned long long, strtoull(buf, &e, base))
WCONV(wcstod(const wchar_t* s, wchar_t** end), double, strtod(buf, &e))
WCONV(wcstof(const wchar_t* s, wchar_t** end), float, strtof(buf, &e))
WCONV(wcstold(const wchar_t* s, wchar_t** end), long double, strtold(buf, &e))

/* ------------------------------------------------------------------ I/O */

wint_t fgetwc(FILE* f) {
    mbstate_t st = {0, 0, 0};
    for (;;) {
        int c = fgetc(f);
        if (c == EOF) return WEOF;
        char ch = (char)c;
        wchar_t wc;
        size_t r = mbrtowc(&wc, &ch, 1, &st);
        if (r == (size_t)-1) return WEOF;
        if (r != (size_t)-2) return (wint_t)wc;
    }
}
wint_t getwc(FILE* f) { return fgetwc(f); }
wint_t getwchar(void) { return fgetwc(stdin); }
wint_t fputwc(wchar_t c, FILE* f) {
    char buf[4];
    size_t n = wcrtomb(buf, c, 0);
    if (n == (size_t)-1) return WEOF;
    return fwrite(buf, 1, n, f) == n ? (wint_t)c : WEOF;
}
wint_t putwc(wchar_t c, FILE* f) { return fputwc(c, f); }
wint_t putwchar(wchar_t c) { return fputwc(c, stdout); }
wint_t ungetwc(wint_t c, FILE* f) {
    if (c == WEOF || c >= 0x80) return WEOF;   /* one byte of push-back */
    return ungetc((int)c, f) == EOF ? WEOF : c;
}
wchar_t* fgetws(wchar_t* s, int n, FILE* f) {
    int i = 0;
    while (i + 1 < n) {
        wint_t c = fgetwc(f);
        if (c == WEOF) break;
        s[i++] = (wchar_t)c;
        if (c == '\n') break;
    }
    if (!i) return 0;
    s[i] = 0;
    return s;
}
int fputws(const wchar_t* s, FILE* f) {
    for (; *s; s++)
        if (fputwc(*s, f) == WEOF) return -1;
    return 0;
}
int fwide(FILE* f, int mode) {
    (void)f;
    return mode;
}

/* Formatted output. Each conversion of the wide format is done by snprintf (a narrow copy of
   the conversion), except %ls and %lc, whose arguments are converted to UTF-8 first; the
   output is decoded back into wide characters. */
typedef struct { wchar_t* s; size_t n, len; } WOut;

static void wout_utf8(WOut* o, const char* p, size_t n) {
    mbstate_t st = {0, 0, 0};
    while (n) {
        wchar_t wc;
        size_t r = mbrtowc(&wc, p, n, &st);
        if (r == (size_t)-1 || r == (size_t)-2) { wc = 0xFFFD; r = 1; }
        if (!r) r = 1;
        if (o->len + 1 < o->n) o->s[o->len] = wc;
        o->len++;
        p += r;
        n -= r;
    }
}

static int vwformat(WOut* o, const wchar_t* fmt, va_list ap) {
    char spec[48], tmp[512];
    while (*fmt) {
        if (*fmt != L'%') {
            if (o->len + 1 < o->n) o->s[o->len] = *fmt;
            o->len++;
            fmt++;
            continue;
        }
        const wchar_t* start = fmt++;
        if (*fmt == L'%') {
            if (o->len + 1 < o->n) o->s[o->len] = L'%';
            o->len++;
            fmt++;
            continue;
        }
        /* copy flags, width and precision (with * taken from the arguments) */
        size_t k = 0;
        int left = 0, width = 0, prec = -1;
        spec[k++] = '%';
        while (*fmt && wcschr(L"-+ #0", *fmt) && k < 20) {
            if (*fmt == L'-') left = 1;
            spec[k++] = (char)*fmt++;
        }
        for (int part = 0; part < 2; part++) {
            int v = 0;
            if (part == 1) {
                if (*fmt != L'.') break;
                spec[k++] = '.';
                fmt++;
            }
            if (*fmt == L'*') {
                v = va_arg(ap, int);
                fmt++;
            } else {
                while (*fmt >= L'0' && *fmt <= L'9') v = v * 10 + (int)(*fmt++ - L'0');
            }
            if (part == 0 && v < 0) { left = 1; v = -v; spec[k++] = '-'; }
            if (part == 0) width = v;
            else prec = v < 0 ? -1 : v;
            if (part == 0 && width) k += (size_t)snprintf(spec + k, sizeof spec - k, "%d", width);
            if (part == 1) {
                if (prec < 0) k--;   /* a negative precision counts as none */
                else k += (size_t)snprintf(spec + k, sizeof spec - k, "%d", prec);
            }
        }
        int lng = 0, half = 0, big = 0;
        for (;; fmt++) {
            if (*fmt == L'l') lng++;
            else if (*fmt == L'h') half++;
            else if (*fmt == L'z' || *fmt == L't' || *fmt == L'j') lng = 2;
            else if (*fmt == L'L') big = 1;
            else break;
        }
        wchar_t conv = *fmt;
        if (!conv) break;
        fmt++;
        int n = 0;
        switch (conv) {
        case L'd': case L'i':
            memcpy(spec + k, "lld", 4);
            n = snprintf(tmp, sizeof tmp, spec, lng >= 2 ? va_arg(ap, long long) : lng ? (long long)va_arg(ap, long)
                                                 : half ? (long long)(half > 1 ? (signed char)va_arg(ap, int) : (short)va_arg(ap, int))
                                                        : (long long)va_arg(ap, int));
            break;
        case L'u': case L'x': case L'X': case L'o': {
            spec[k] = 'l';
            spec[k + 1] = 'l';
            spec[k + 2] = (char)conv;
            spec[k + 3] = 0;
            unsigned long long v = lng >= 2 ? va_arg(ap, unsigned long long) : lng ? (unsigned long long)va_arg(ap, unsigned long)
                                   : half ? (unsigned long long)(half > 1 ? (unsigned char)va_arg(ap, unsigned) : (unsigned short)va_arg(ap, unsigned))
                                          : (unsigned long long)va_arg(ap, unsigned);
            n = snprintf(tmp, sizeof tmp, spec, v);
            break;
        }
        case L'f': case L'F': case L'e': case L'E': case L'g': case L'G': case L'a': case L'A':
            spec[k] = (char)conv;
            spec[k + 1] = 0;
            n = snprintf(tmp, sizeof tmp, spec, big ? (double)va_arg(ap, long double) : va_arg(ap, double));
            break;
        case L'p':
            memcpy(spec + k, "p", 2);
            n = snprintf(tmp, sizeof tmp, spec, va_arg(ap, void*));
            break;
        case L'c':
        case L's': {
            /* width and precision count characters, so these are done here */
            wchar_t one[2] = {0, 0};
            wchar_t* conv_w = 0;
            const wchar_t* w;
            if (conv == L'c') {
                one[0] = lng ? (wchar_t)va_arg(ap, wint_t) : (wchar_t)(unsigned char)va_arg(ap, int);
                w = one;
                prec = -1;
            } else if (lng) {
                w = va_arg(ap, const wchar_t*);
                if (!w) w = L"(null)";
            } else {
                const char* a = va_arg(ap, const char*);
                if (!a) a = "(null)";
                size_t len = strlen(a);
                conv_w = malloc((len + 1) * sizeof(wchar_t));
                if (!conv_w) return -1;
                WOut t = {conv_w, len + 1, 0};
                wout_utf8(&t, a, len);
                conv_w[t.len] = 0;
                w = conv_w;
            }
            size_t len = conv == L'c' ? 1 : wcslen(w);
            if (prec >= 0 && (size_t)prec < len) len = (size_t)prec;
            size_t pad = (size_t)width > len ? (size_t)width - len : 0;
            for (size_t i = 0; i < pad + len; i++) {
                size_t j = left ? i : i - pad;
                wchar_t c = (left ? i < len : i >= pad) ? w[j] : L' ';
                if (o->len + 1 < o->n) o->s[o->len] = c;
                o->len++;
            }
            free(conv_w);
            continue;
        }
        case L'n':
            *va_arg(ap, int*) = (int)o->len;
            continue;
        default:   /* unknown: copy it as it is */
            for (; start < fmt; start++) {
                if (o->len + 1 < o->n) o->s[o->len] = *start;
                o->len++;
            }
            continue;
        }
        if (n < 0) return -1;
        wout_utf8(o, tmp, (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1);
    }
    return 0;
}

int vswprintf(wchar_t* s, size_t n, const wchar_t* fmt, va_list ap) {
    WOut o = {s, n, 0};
    int r = vwformat(&o, fmt, ap);
    if (n) s[o.len < n ? o.len : n - 1] = 0;
    if (r < 0 || o.len >= n) {   /* C: a result that does not fit is an error */
        if (r >= 0) errno = EOVERFLOW;
        return -1;
    }
    return (int)o.len;
}
int swprintf(wchar_t* s, size_t n, const wchar_t* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vswprintf(s, n, fmt, ap);
    va_end(ap);
    return r;
}
int vfwprintf(FILE* f, const wchar_t* fmt, va_list ap) {
    va_list ap2;
    va_copy(ap2, ap);
    WOut o = {0, 0, 0};
    if (vwformat(&o, fmt, ap2) < 0) {
        va_end(ap2);
        return -1;
    }
    va_end(ap2);
    wchar_t* buf = malloc((o.len + 1) * sizeof(wchar_t));
    if (!buf) return -1;
    WOut o2 = {buf, o.len + 1, 0};
    vwformat(&o2, fmt, ap);
    buf[o2.len] = 0;
    int r = fputws(buf, f) < 0 ? -1 : (int)o2.len;
    free(buf);
    return r;
}
int fwprintf(FILE* f, const wchar_t* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vfwprintf(f, fmt, ap);
    va_end(ap);
    return r;
}
int vwprintf(const wchar_t* fmt, va_list ap) { return vfwprintf(stdout, fmt, ap); }
int wprintf(const wchar_t* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vfwprintf(stdout, fmt, ap);
    va_end(ap);
    return r;
}

/* ------------------------------------------------------------------ the locale */

static char g_dot[] = ".", g_empty[] = "";
static struct lconv g_lconv = {
    g_dot, g_empty, g_empty, g_empty, g_empty, g_empty, g_empty, g_empty, g_empty, g_empty,
    CHAR_MAX, CHAR_MAX, CHAR_MAX, CHAR_MAX, CHAR_MAX, CHAR_MAX, CHAR_MAX, CHAR_MAX,
    CHAR_MAX, CHAR_MAX, CHAR_MAX, CHAR_MAX, CHAR_MAX, CHAR_MAX,
};
static char g_cname[] = "C";
static char g_utf8name[] = "C.UTF-8";
static char* g_current = g_cname;

static int known(const char* name) {
    if (!*name || !strcmp(name, "C") || !strcmp(name, "POSIX")) return 1;
    size_t n = strlen(name);
    return (n >= 5 && !strcasecmp(name + n - 5, "UTF-8")) || (n >= 4 && !strcasecmp(name + n - 4, "utf8"));
}

char* setlocale(int category, const char* name) {
    if (category < 0 || category > LC_ALL) return 0;
    if (!name) return g_current;
    if (!known(name)) return 0;
    /* "" takes the name from the environment (LC_ALL, then LANG); the result is the same locale */
    if (!*name) {
        const char* e = getenv("LC_ALL");
        if (!e || !*e) e = getenv("LANG");
        name = e && *e && known(e) ? e : "C";
    }
    g_current = (!strcmp(name, "C") || !strcmp(name, "POSIX") || !*name) ? g_cname : g_utf8name;
    return g_current;
}
struct lconv* localeconv(void) { return &g_lconv; }

struct __locale { int dummy; };
static struct __locale g_locale_obj;
locale_t newlocale(int mask, const char* name, locale_t base) {
    (void)mask;
    (void)base;
    if (!name || !known(name)) {
        errno = ENOENT;
        return 0;
    }
    return &g_locale_obj;
}
locale_t duplocale(locale_t l) { return l == LC_GLOBAL_LOCALE ? &g_locale_obj : l; }
void freelocale(locale_t l) { (void)l; }
locale_t uselocale(locale_t l) {
    (void)l;
    return LC_GLOBAL_LOCALE;
}

char* nl_langinfo(nl_item item) {
    static char codeset[] = "UTF-8", radix[] = ".", dtfmt[] = "%a %b %e %H:%M:%S %Y", dfmt[] = "%m/%d/%y",
                tfmt[] = "%H:%M:%S", yes[] = "^[yY]", no[] = "^[nN]";
    switch (item) {
    case CODESET: return codeset;
    case RADIXCHAR: return radix;
    case D_T_FMT: return dtfmt;
    case D_FMT: return dfmt;
    case T_FMT: return tfmt;
    case YESEXPR: return yes;
    case NOEXPR: return no;
    }
    return g_empty;
}
