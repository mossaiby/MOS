/* printf-style formatter shared by the kernel and MOS libc.
 * Supports: flags "-0+ #", width, precision, length hh h l ll z t j,
 * conversions d i u o x X p c s %, and (when MOS_FORMAT_FLOAT) f F g e. */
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
static void emit_float(sink* s, double d, int width, int prec, int left, int zero, char sign) {
    char buf[64];
    int len = 0;
    int neg = 0;
    if (prec < 0) prec = 6;
    if (prec > 17) prec = 17;
    if (d != d) { const char* n = "nan"; while (*n) buf[len++] = *n++; goto out; }
    if (d < 0) { neg = 1; d = -d; }
    if (d > 1.8e19) { const char* n = "inf"; while (*n) buf[len++] = *n++; goto out; }
    {
        double r = 0.5;
        for (int i = 0; i < prec; i++) r /= 10.0;
        d += r;
        uint64_t ip = (uint64_t)d;
        double fp = d - (double)ip;
        char ib[24];
        int il = 0;
        if (ip == 0) ib[il++] = '0';
        while (ip) { ib[il++] = (char)('0' + ip % 10); ip /= 10; }
        while (il) buf[len++] = ib[--il];
        if (prec > 0) {
            buf[len++] = '.';
            for (int i = 0; i < prec; i++) {
                fp *= 10.0;
                int dg = (int)fp;
                buf[len++] = (char)('0' + dg);
                fp -= dg;
            }
        }
    }
out:;
    char sc = neg ? '-' : sign;
    int total = len + (sc ? 1 : 0);
    if (!left && !zero) emit_pad(s, ' ', width - total);
    if (sc) emit(s, sc);
    if (!left && zero) emit_pad(s, '0', width - total);
    for (int i = 0; i < len; i++) emit(s, buf[i]);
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
        int lng = 0; /* 0 int, 1 long, 2 long long, -1 short, -2 char */
        for (;; fmt++) {
            if (*fmt == 'l') lng++;
            else if (*fmt == 'h') lng--;
            else if (*fmt == 'z' || *fmt == 't' || *fmt == 'j') lng = 2;
            else break;
        }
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
            emit_float(&s, va_arg(ap, double), width, prec, left, zero, sign);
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
