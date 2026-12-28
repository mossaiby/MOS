/* printf-style formatter shared by the kernel and MOS libc.
 * Supports: flags "-0+ #", width, precision, length hh h l ll z t j,
 * conversions d i u o x X p c s %, and (when MOS_FORMAT_FLOAT) f F e E g G, printed from
 * the exact binary value and rounded half to even as glibc does. */
#include "mos_common.h"
#include <stdint.h>

typedef struct {
    mos_putc_fn out;
    void* ctx;
    int count;
} sink;

static void emit(sink* s, char c) {
    s->out(c, s->ctx);
    s->count++;
}

static void emit_pad(sink* s, char c, int n) {
    while (n-- > 0) emit(s, c);
}

static void emit_number(sink* s, uint64_t v, int neg, unsigned base, int upper,
                        int width, int prec, int left, int zero, char sign, const char* prefix) {
    char buf[32];
    int len = 0;
    const char* digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    if (v == 0 && prec != 0) buf[len++] = '0';
    while (v) {
        buf[len++] = digits[v % base];
        v /= base;
    }
    int zeros = prec > len ? prec - len : 0;
    int plen = 0;
    while (prefix && prefix[plen]) plen++;
    char sc = neg ? '-' : sign;
    int total = len + zeros + plen + (sc ? 1 : 0);
    if (zero && !left && prec < 0) {
        zeros += width > total ? width - total : 0;
        total = width > total ? width : total;
    }
    if (!left) emit_pad(s, ' ', width - total);
    if (sc) emit(s, sc);
    for (int i = 0; i < plen; i++) emit(s, prefix[i]);
    emit_pad(s, '0', zeros);
    while (len) emit(s, buf[--len]);
    if (left) emit_pad(s, ' ', width - total);
}

#ifdef MOS_FORMAT_FLOAT
/* Exact decimal expansion of a finite double d > 0: d = 0.DIGITS x 10^point.
 * d = m x 2^k is turned into the integer m x 2^k (k >= 0) or m x 5^-k (k < 0, with -k
 * decimal places), so every digit is exact; at most 767 significant digits. */
#define FLT_DIGITS 800
static int exact_digits(double d, char* dg, int* point) {
    union { double d; uint64_t u; } cv;
    cv.d = d;
    int be = (int)((cv.u >> 52) & 0x7ff);
    uint64_t m = cv.u & ((1ull << 52) - 1);
    if (be) m |= 1ull << 52;
    else be = 1;
    int k = be - 1075;
    uint32_t w[100];
    int n = 0, frac = 0;
    w[n++] = (uint32_t)m;
    w[n++] = (uint32_t)(m >> 32);
    if (k > 0) {
        for (; k > 0; k -= 31) {
            int sh = k < 31 ? k : 31;
            uint32_t carry = 0;
            for (int i = 0; i < n; i++) {
                uint64_t v = ((uint64_t)w[i] << sh) | carry;
                w[i] = (uint32_t)v;
                carry = (uint32_t)(v >> 32);
            }
            if (carry) w[n++] = carry;
        }
    } else if (k < 0) {
        frac = -k;
        for (int e = -k; e > 0; e -= 13) {
            uint32_t f = 1;
            for (int i = 0; i < (e < 13 ? e : 13); i++) f *= 5;
            uint32_t carry = 0;
            for (int i = 0; i < n; i++) {
                uint64_t v = (uint64_t)w[i] * f + carry;
                w[i] = (uint32_t)v;
                carry = (uint32_t)(v >> 32);
            }
            if (carry) w[n++] = carry;
        }
    }
    while (n && !w[n - 1]) n--;
    char rev[FLT_DIGITS];
    int rl = 0;
    while (n) {
        uint64_t r = 0;
        for (int i = n - 1; i >= 0; i--) {
            uint64_t v = (r << 32) | w[i];
            w[i] = (uint32_t)(v / 1000000000u);
            r = v % 1000000000u;
        }
        while (n && !w[n - 1]) n--;
        for (int i = 0; i < 9 && (n || r); i++) { rev[rl++] = (char)('0' + r % 10); r /= 10; }
    }
    int len = 0;
    while (rl) dg[len++] = rev[--rl];
    *point = len - frac;
    while (len > 1 && dg[len - 1] == '0') len--;
    return len;
}

/* Rounds dg (len digits, point as above) to keep digits, half to even on the exact value. */
static int round_digits(char* dg, int len, int* point, int keep) {
    if (keep >= len) return len;
    int up;
    if (keep < 0) return 0; /* below half a unit of the last place kept: rounds to 0 */
    char c = dg[keep];
    if (c != '5') up = c > '5';
    else {
        up = 0;
        for (int i = keep + 1; i < len; i++) if (dg[i] != '0') { up = 1; break; }
        if (!up) up = keep > 0 && ((dg[keep - 1] - '0') & 1);
    }
    len = keep;
    if (up) {
        int i = keep - 1;
        while (i >= 0 && dg[i] == '9') dg[i--] = '0';
        if (i >= 0) dg[i]++;
        else {
            for (int j = len; j > 0; j--) dg[j] = dg[j - 1];
            dg[0] = '1';
            len++;
            (*point)++;
        }
    }
    return len;
}

#define FLT_OUT 1100 /* 309 integer digits, a point and FLT_DIGITS - 40 decimals */
static void put_s(char* buf, int* bl, char c) { if (*bl < FLT_OUT) buf[(*bl)++] = c; }

/* %f: digits from the integer part, then prec decimals. */
static void fmt_fixed(char* out, int* ol, const char* dg, int len, int point, int prec, int alt) {
    if (point <= 0) put_s(out, ol, '0');
    for (int i = 0; i < point; i++) put_s(out, ol, i < len ? dg[i] : '0');
    if (prec > 0 || alt) put_s(out, ol, '.');
    for (int i = 0; i < prec; i++) {
        int p = point + i;
        put_s(out, ol, p >= 0 && p < len ? dg[p] : '0');
    }
}

static void fmt_exp(char* out, int* ol, const char* dg, int len, int point, int prec, int alt, int upper) {
    put_s(out, ol, dg[0]);
    if (prec > 0 || alt) put_s(out, ol, '.');
    for (int i = 1; i <= prec; i++) put_s(out, ol, i < len ? dg[i] : '0');
    int e = dg[0] == '0' ? 0 : point - 1;
    put_s(out, ol, upper ? 'E' : 'e');
    put_s(out, ol, e < 0 ? '-' : '+');
    if (e < 0) e = -e;
    char eb[8];
    int el = 0;
    do { eb[el++] = (char)('0' + e % 10); e /= 10; } while (e);
    if (el < 2) eb[el++] = '0';
    while (el) put_s(out, ol, eb[--el]);
}

/* f F e E g G with the - 0 + space # flags. */
static void emit_float(sink* s, double d, char conv, int width, int prec, int left, int zero, char sign,
                       int alt) {
    char ldg[FLT_DIGITS], lbuf[FLT_OUT];
    int upper = conv == 'F' || conv == 'E' || conv == 'G';
    char lc = (char)(conv | 0x20);
    union { double d; uint64_t u; } cv;
    cv.d = d;
    int neg = (int)(cv.u >> 63);
    if (neg) d = -d;
    int bl = 0;
    if (d != d || d > 1.7976931348623157e308) {
        const char* t = d != d ? (upper ? "NAN" : "nan") : (upper ? "INF" : "inf");
        while (*t) lbuf[bl++] = *t++;
        zero = 0;
    } else {
        if (prec < 0) prec = 6;
        if (prec > FLT_DIGITS - 40) prec = FLT_DIGITS - 40;
        int point = 1, len = 1;
        if (d == 0) ldg[0] = '0';
        else len = exact_digits(d, ldg, &point);
        if (lc == 'f') {
            len = round_digits(ldg, len, &point, point + prec);
            fmt_fixed(lbuf, &bl, ldg, len, point, prec, alt);
        } else if (lc == 'e') {
            len = round_digits(ldg, len, &point, prec + 1);
            fmt_exp(lbuf, &bl, ldg, len, point, prec, alt, upper);
        } else {
            int P = prec ? prec : 1;
            len = round_digits(ldg, len, &point, P);
            int x = ldg[0] == '0' ? 0 : point - 1;
            if (x < P && x >= -4) fmt_fixed(lbuf, &bl, ldg, len, point, P - 1 - x, alt);
            else fmt_exp(lbuf, &bl, ldg, len, point, P - 1, alt, upper);
            if (!alt) { /* drop trailing zeros of the fraction, and a bare point */
                int e = 0;
                while (e < bl && lbuf[e] != 'e' && lbuf[e] != 'E') e++;
                int dot = 0;
                for (int i = 0; i < e; i++) if (lbuf[i] == '.') dot = 1;
                if (dot) {
                    int t = e;
                    while (t > 0 && lbuf[t - 1] == '0') t--;
                    if (t > 0 && lbuf[t - 1] == '.') t--;
                    for (int i = e; i < bl; i++) lbuf[t + i - e] = lbuf[i];
                    bl -= e - t;
                }
            }
        }
    }
    char sc = neg ? '-' : sign;
    int total = bl + (sc ? 1 : 0);
    if (!left && !zero) emit_pad(s, ' ', width - total);
    if (sc) emit(s, sc);
    if (!left && zero) emit_pad(s, '0', width - total);
    for (int i = 0; i < bl; i++) emit(s, lbuf[i]);
    if (left) emit_pad(s, ' ', width - total);
}
#endif

int mos_vformat(mos_putc_fn out, void* ctx, const char* fmt, va_list ap) {
    sink s = {out, ctx, 0};
    for (; *fmt; fmt++) {
        if (*fmt != '%') {
            emit(&s, *fmt);
            continue;
        }
        fmt++;
        int left = 0, zero = 0, alt = 0;
        char sign = 0;
        for (;; fmt++) {
            if (*fmt == '-') left = 1;
            else if (*fmt == '0') zero = 1;
            else if (*fmt == '+') sign = '+';
            else if (*fmt == ' ') { if (!sign) sign = ' '; }
            else if (*fmt == '#') alt = 1;
            else break;
        }
        int width = 0;
        if (*fmt == '*') {
            width = va_arg(ap, int);
            if (width < 0) { left = 1; width = -width; }
            fmt++;
        } else {
            while (*fmt >= '0' && *fmt <= '9') width = width * 10 + (*fmt++ - '0');
        }
        int prec = -1;
        if (*fmt == '.') {
            fmt++;
            prec = 0;
            if (*fmt == '*') { prec = va_arg(ap, int); fmt++; }
            else while (*fmt >= '0' && *fmt <= '9') prec = prec * 10 + (*fmt++ - '0');
        }
        /* 0 int, 1 long, 2 long long, -1 short, -2 char; then lng >= 1 means a 64-bit argument.
           On 32-bit targets long, size_t and ptrdiff_t are 32 bits, except that the kernel's
           %lx/%lu/%ld always take 64-bit values (its addresses and sizes are uint64_t). */
        int lng = 0;
        for (;; fmt++) {
            if (*fmt == 'l') lng++;
            else if (*fmt == 'h') lng--;
            else if (*fmt == 'z' || *fmt == 't') lng = sizeof(size_t) == 8 ? 2 : 0;
            else if (*fmt == 'j') lng = 2;
            else break;
        }
#if !defined(MOS_KERNEL)
        if (lng == 1 && sizeof(long) == 4) lng = 0;
#endif
        char c = *fmt;
        if (!c) break;
        switch (c) {
        case 'd':
        case 'i': {
            int64_t v;
            if (lng >= 1) v = va_arg(ap, int64_t);
            else v = va_arg(ap, int);
            if (lng == -1) v = (short)v;
            if (lng == -2) v = (signed char)v;
            uint64_t u = v < 0 ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;
            emit_number(&s, u, v < 0, 10, 0, width, prec, left, zero, sign, 0);
            break;
        }
        case 'u':
        case 'x':
        case 'X':
        case 'o': {
            uint64_t v;
            if (lng >= 1) v = va_arg(ap, uint64_t);
            else v = va_arg(ap, unsigned);
            if (lng == -1) v = (unsigned short)v;
            if (lng == -2) v = (unsigned char)v;
            unsigned base = c == 'u' ? 10 : c == 'o' ? 8 : 16;
            const char* pre = 0;
            if (alt && v && base == 16) pre = c == 'X' ? "0X" : "0x";
            if (alt && base == 8) pre = "0";
            emit_number(&s, v, 0, base, c == 'X', width, prec, left, zero, 0, pre);
            break;
        }
        case 'p': {
            uint64_t v = (uint64_t)(uintptr_t)va_arg(ap, void*);
            emit_number(&s, v, 0, 16, 0, width, 16, left, 0, 0, "0x");
            break;
        }
        case 'c': {
            char ch = (char)va_arg(ap, int);
            if (!left) emit_pad(&s, ' ', width - 1);
            emit(&s, ch);
            if (left) emit_pad(&s, ' ', width - 1);
            break;
        }
        case 's': {
            const char* str = va_arg(ap, const char*);
            if (!str) str = "(null)";
            int len = 0;
            while (str[len] && (prec < 0 || len < prec)) len++;
            if (!left) emit_pad(&s, ' ', width - len);
            for (int i = 0; i < len; i++) emit(&s, str[i]);
            if (left) emit_pad(&s, ' ', width - len);
            break;
        }
#ifdef MOS_FORMAT_FLOAT
        case 'f':
        case 'F':
        case 'g':
        case 'G':
        case 'e':
        case 'E':
            emit_float(&s, va_arg(ap, double), c, width, prec, left, zero, sign, alt);
            break;
#endif
        case '%':
            emit(&s, '%');
            break;
        default:
            emit(&s, '%');
            emit(&s, c);
            break;
        }
    }
    return s.count;
}

typedef struct {
    char* buf;
    size_t size;
    size_t pos;
} strsink;

static void str_out(char c, void* ctx) {
    strsink* ss = (strsink*)ctx;
    if (ss->pos + 1 < ss->size) ss->buf[ss->pos] = c;
    ss->pos++;
}

int mos_vsnprintf(char* buf, size_t size, const char* fmt, va_list ap) {
    strsink ss = {buf, size, 0};
    int n = mos_vformat(str_out, &ss, fmt, ap);
    if (size) buf[ss.pos < size ? ss.pos : size - 1] = 0;
    return n;
}
