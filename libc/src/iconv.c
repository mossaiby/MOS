/* iconv: decode one character from the source charset, encode it in the target one. */
#include <iconv.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <wchar.h>

enum { ASCII, LATIN1, UTF8, UTF16, UTF16LE, UTF16BE, UCS2, UTF32, UTF32LE, UTF32BE };
enum { ON_FAIL_ERROR, ON_FAIL_TRANSLIT, ON_FAIL_IGNORE };

struct conv {
    int from, to, fail;
    int in_order;               /* UTF-16/32 input: 0 not seen a BOM yet, 1 little, 2 big-endian */
    int bom_written;
};

static int lookup(const char* name, int* fail) {
    char n[32];
    size_t k = 0;
    const char* p = name;
    for (; *p && *p != '/' && k < sizeof n - 1; p++)
        if (*p != '-' && *p != '_') n[k++] = (char)toupper((unsigned char)*p);
    n[k] = 0;
    if (fail) {
        *fail = ON_FAIL_ERROR;
        const char* s = strstr(name, "//");
        for (; s; s = strstr(s + 2, "//")) {
            if (!strncasecmp(s + 2, "TRANSLIT", 8)) *fail = ON_FAIL_TRANSLIT;
            else if (!strncasecmp(s + 2, "IGNORE", 6)) *fail = ON_FAIL_IGNORE;
        }
    }
    static const struct { const char* n; int c; } names[] = {
        {"ASCII", ASCII}, {"USASCII", ASCII}, {"ANSIX3.41968", ASCII}, {"646", ASCII},
        {"ISO88591", LATIN1}, {"LATIN1", LATIN1}, {"L1", LATIN1}, {"ISO885911987", LATIN1},
        {"UTF8", UTF8}, {"", UTF8},
        {"UTF16", UTF16}, {"UTF16LE", UTF16LE}, {"UTF16BE", UTF16BE},
        {"UCS2", UCS2}, {"UCS2LE", UTF16LE}, {"UCS2BE", UTF16BE},
        {"UTF32", UTF32}, {"UTF32LE", UTF32LE}, {"UTF32BE", UTF32BE},
        {"UCS4", UTF32BE}, {"UCS4LE", UTF32LE}, {"UCS4BE", UTF32BE}, {"WCHART", UTF32LE},
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (!strcmp(n, names[i].n)) return names[i].c;
    return -1;
}

iconv_t iconv_open(const char* to, const char* from) {
    int fail, t = lookup(to, &fail), f = lookup(from, 0);
    if (t < 0 || f < 0) { errno = EINVAL; return (iconv_t)-1; }
    struct conv* c = calloc(1, sizeof *c);
    if (!c) return (iconv_t)-1;
    c->from = f; c->to = t; c->fail = fail;
    return c;
}

int iconv_close(iconv_t cd) {
    if (cd == (iconv_t)-1 || !cd) { errno = EBADF; return -1; }
    free(cd);
    return 0;
}

static unsigned get16(const unsigned char* p, int big) { return big ? p[0] << 8 | p[1] : p[1] << 8 | p[0]; }
static unsigned long get32(const unsigned char* p, int big) {
    return big ? (unsigned long)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]
               : (unsigned long)p[3] << 24 | p[2] << 16 | p[1] << 8 | p[0];
}

/* Decodes one character: its length (>0), 0 for a byte-order mark taken (length in *used),
   -1 invalid (EILSEQ), -2 incomplete (EINVAL). */
static int decode(struct conv* c, const unsigned char* p, size_t n, unsigned long* ch, size_t* used) {
    switch (c->from) {
    case ASCII:
        if (p[0] > 127) return -1;
        *ch = p[0];
        return 1;
    case LATIN1:
        *ch = p[0];
        return 1;
    case UTF8: {
        mbstate_t st;
        memset(&st, 0, sizeof st);
        wchar_t w;
        size_t r = mbrtowc(&w, (const char*)p, n, &st);
        if (r == (size_t)-1) return -1;
        if (r == (size_t)-2) return -2;
        *ch = (unsigned long)w;
        return r ? (int)r : 1;
    }
    case UTF16: case UTF16LE: case UTF16BE: case UCS2: {
        if (n < 2) return -2;
        int big = c->from == UTF16BE || ((c->from == UTF16 || c->from == UCS2) && c->in_order != 1);
        unsigned u = get16(p, big);
        if ((c->from == UTF16 || c->from == UCS2) && !c->in_order) {
            c->in_order = 2;
            if (u == 0xFEFF || u == 0xFFFE) { c->in_order = u == 0xFEFF ? 2 : 1; *used = 2; return 0; }
        }
        if (u >= 0xDC00 && u < 0xE000) return -1;
        if (u >= 0xD800 && u < 0xDC00) {
            if (c->from == UCS2) return -1;
            if (n < 4) return -2;
            unsigned lo = get16(p + 2, big);
            if (lo < 0xDC00 || lo >= 0xE000) return -1;
            *ch = 0x10000 + ((unsigned long)(u - 0xD800) << 10) + (lo - 0xDC00);
            return 4;
        }
        *ch = u;
        return 2;
    }
    default: {
        if (n < 4) return -2;
        int big = c->from == UTF32BE || (c->from == UTF32 && c->in_order != 1);
        unsigned long u = get32(p, big);
        if (c->from == UTF32 && !c->in_order) {
            c->in_order = 2;
            if (u == 0xFEFF || u == 0xFFFE0000UL) { c->in_order = u == 0xFEFF ? 2 : 1; *used = 4; return 0; }
        }
        if (u > 0x10FFFF || (u >= 0xD800 && u < 0xE000)) return -1;
        *ch = u;
        return 4;
    }
    }
}

/* Encodes one character: its length, 0 when the charset cannot hold it, -1 no room. */
static int encode(int to, unsigned long ch, unsigned char* o, size_t n) {
    switch (to) {
    case ASCII: case LATIN1:
        if (ch > (to == ASCII ? 127u : 255u)) return 0;
        if (!n) return -1;
        o[0] = (unsigned char)ch;
        return 1;
    case UTF8: {
        char b[8];
        mbstate_t st;
        memset(&st, 0, sizeof st);
        size_t k = wcrtomb(b, (wchar_t)ch, &st);
        if (k == (size_t)-1) return 0;
        if (k > n) return -1;
        memcpy(o, b, k);
        return (int)k;
    }
    case UTF16: case UTF16LE: case UTF16BE: case UCS2: {
        int big = to != UTF16LE;
        unsigned u[2];
        int k = 1;
        if (ch >= 0x10000) {
            if (to == UCS2) return 0;
            u[0] = 0xD800 + (unsigned)((ch - 0x10000) >> 10);
            u[1] = 0xDC00 + (unsigned)((ch - 0x10000) & 0x3FF);
            k = 2;
        } else u[0] = (unsigned)ch;
        if (n < (size_t)k * 2) return -1;
        for (int i = 0; i < k; i++) {
            o[2 * i + !big] = (unsigned char)(u[i] >> 8);
            o[2 * i + big] = (unsigned char)u[i];
        }
        return k * 2;
    }
    default: {
        if (n < 4) return -1;
        int big = to != UTF32LE;
        for (int i = 0; i < 4; i++) o[big ? i : 3 - i] = (unsigned char)(ch >> (24 - 8 * i));
        return 4;
    }
    }
}

size_t iconv(iconv_t cd, char** inbuf, size_t* inleft, char** outbuf, size_t* outleft) {
    if (cd == (iconv_t)-1 || !cd) { errno = EBADF; return (size_t)-1; }
    struct conv* c = cd;
    if (!inbuf || !*inbuf) {               /* back to the initial state */
        c->in_order = 0;
        c->bom_written = 0;
        return 0;
    }
    size_t lossy = 0;
    while (*inleft) {
        const unsigned char* p = (const unsigned char*)*inbuf;
        unsigned long ch = 0;
        size_t bom = 0;
        int k = decode(c, p, *inleft, &ch, &bom);
        if (k == 0) { *inbuf += bom; *inleft -= bom; continue; }
        if (k < 0) { errno = k == -1 ? EILSEQ : EINVAL; return (size_t)-1; }
        unsigned char tmp[8];
        size_t pre = 0;
        if ((c->to == UTF16 || c->to == UTF32) && !c->bom_written) {   /* a big-endian BOM first */
            pre = (size_t)encode(c->to, 0xFEFF, tmp, sizeof tmp);
        }
        int w = encode(c->to, ch, tmp + pre, sizeof tmp - pre);
        if (w == 0) {
            if (c->fail == ON_FAIL_ERROR) { errno = EILSEQ; return (size_t)-1; }
            lossy++;
            w = c->fail == ON_FAIL_TRANSLIT ? encode(c->to, '?', tmp + pre, sizeof tmp - pre) : 0;
        }
        if (!outbuf || !*outbuf || pre + (size_t)w > *outleft) { errno = E2BIG; return (size_t)-1; }
        memcpy(*outbuf, tmp, pre + (size_t)w);
        *outbuf += pre + (size_t)w;
        *outleft -= pre + (size_t)w;
        if (pre) c->bom_written = 1;
        *inbuf += k;
        *inleft -= (size_t)k;
    }
    return lossy;
}
