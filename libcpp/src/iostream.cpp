// MOS libc++ iostreams: formatting and parsing for ostream/istream, and the standard streams.
#include <iostream>
#include <cstdlib>
#include <cstring>
#include <cerrno>

namespace std {

ostream cout(stdout);
ostream cerr(stderr);
ostream clog(stderr);
istream cin(stdin);

// ---- ostream

void ostream::out(const char* s, size_t n) {
    if (!m_f) { setstate(badbit); return; }
    if (n && fwrite(s, 1, n, m_f) != n) setstate(badbit);
    if (m_flags & unitbuf) fflush(m_f);
}

ostream& ostream::pad(const char* s, size_t n, size_t prefix) {
    streamsize w = m_width;
    m_width = 0;
    if (w <= (streamsize)n) { out(s, n); return *this; }
    size_t fillc = (size_t)w - n;
    char fb[64];
    memset(fb, m_fill, sizeof fb);
    auto put_fill = [&] {
        for (size_t k = fillc; k;) { size_t c = k < sizeof fb ? k : sizeof fb; out(fb, c); k -= c; }
    };
    fmtflags adj = m_flags & adjustfield;
    if (adj == left) { out(s, n); put_fill(); }
    else if (adj == internal) { out(s, prefix); put_fill(); out(s + prefix, n - prefix); }
    else { put_fill(); out(s, n); }
    return *this;
}

ostream& ostream::operator<<(bool b) {
    if (m_flags & boolalpha) return b ? pad("true", 4, 0) : pad("false", 5, 0);
    return *this << (int)b;
}

ostream& ostream::operator<<(const void* p) {
    char buf[24];
    int n = snprintf(buf, sizeof buf, "%p", p);
    return pad(buf, (size_t)n, 2);
}

ostream& ostream::put_int(bool neg, unsigned long long mag, unsigned long long bits) {
    char buf[32];
    char* e = buf + sizeof buf;
    char* p = e;
    fmtflags base = m_flags & basefield;
    bool up = m_flags & uppercase;
    if (base == hex || base == oct) {
        unsigned sh = base == hex ? 4 : 3;
        unsigned long long v = bits;
        do { *--p = (up ? "0123456789ABCDEF" : "0123456789abcdef")[v & ((1u << sh) - 1)]; v >>= sh; } while (v);
        size_t prefix = 0;
        if (m_flags & showbase) {
            if (base == hex && bits) { *--p = up ? 'X' : 'x'; *--p = '0'; prefix = 2; }
            else if (base == oct && *p != '0') *--p = '0';
        }
        return pad(p, (size_t)(e - p), prefix);
    }
    do { *--p = (char)('0' + mag % 10); mag /= 10; } while (mag);
    size_t prefix = 0;
    if (neg) { *--p = '-'; prefix = 1; }
    else if (m_flags & showpos) { *--p = '+'; prefix = 1; }
    return pad(p, (size_t)(e - p), prefix);
}

ostream& ostream::put_float(double v) {
    char fmt[16];
    int k = 0;
    fmt[k++] = '%';
    if (m_flags & showpos) fmt[k++] = '+';
    if (m_flags & showpoint) fmt[k++] = '#';
    fmtflags ff = m_flags & floatfield;
    bool up = m_flags & uppercase;
    char conv = ff == fixed ? 'f' : ff == scientific ? 'e' : 'g';
    if (up) conv = (char)(conv - 32);
    streamsize prec = m_prec < 0 ? 6 : m_prec;
    if (prec > 700) prec = 700;
    if (ff == (fixed | scientific)) { conv = 'g'; prec = 17; } // hexfloat: printed exactly, in decimal
    fmt[k++] = '.';
    fmt[k++] = '*';
    fmt[k++] = conv;
    fmt[k] = 0;
    char small[128];
    int n = snprintf(small, sizeof small, fmt, (int)prec, v);
    const char* s = small;
    string big;
    if (n >= (int)sizeof small) {
        big.resize((size_t)n);
        snprintf(&big[0], (size_t)n + 1, fmt, (int)prec, v);
        s = big.data();
    }
    size_t prefix = (s[0] == '-' || s[0] == '+') ? 1 : 0;
    return pad(s, (size_t)n, prefix);
}

// ---- istream

int istream::in_get() { return m_f ? fgetc(m_f) : EOF; }
void istream::in_unget(int c) { if (m_f && c != EOF) ungetc(c, m_f); }

static bool is_space(int c) { return c == ' ' || c == '\n' || c == '\t' || c == '\r' || c == '\v' || c == '\f'; }

bool istream::skip_ws() {
    if (fail()) return false;
    int c;
    if (m_flags & skipws) {
        while ((c = in_get()) != EOF && is_space(c)) {}
    } else {
        c = in_get();
    }
    if (c == EOF) { setstate(eofbit | failbit); return false; }
    in_unget(c);
    return true;
}

istream& ws(istream& in) {
    int c;
    while ((c = in.in_get()) != EOF && is_space(c)) {}
    if (c == EOF) in.setstate(ios_base::eofbit);
    else in.in_unget(c);
    return in;
}

istream& istream::operator>>(string& s) {
    streamsize w = m_width;
    m_width = 0;
    if (!skip_ws()) return *this;
    s.clear();
    int c = 0;
    while ((w <= 0 || (streamsize)s.size() < w) && (c = in_get()) != EOF) {
        if (is_space(c)) { in_unget(c); return *this; }
        s.push_back((char)c);
    }
    if (c == EOF) setstate(eofbit);
    return *this;
}

istream& istream::operator>>(char& ch) {
    if (!skip_ws()) return *this;
    ch = (char)in_get();
    return *this;
}

// Collects the characters of a number: a sign, digits of the current base (with 0x after
// a hexadecimal 0), and for floating point a fraction and an exponent, or inf/nan.
bool istream::read_number(string& t, bool flt) {
    m_width = 0;
    if (!skip_ws()) return false;
    t.clear();
    fmtflags base = m_flags & basefield;
    int c = in_get();
    if (c == '+' || c == '-') { t.push_back((char)c); c = in_get(); }
    auto digit = [&](int ch) {
        if (flt || base == dec) return ch >= '0' && ch <= '9';
        if (base == oct) return ch >= '0' && ch <= '7';
        if (base == hex) return (ch >= '0' && ch <= '9') || ((ch | 32) >= 'a' && (ch | 32) <= 'f');
        return (ch >= '0' && ch <= '9') || ((ch | 32) >= 'a' && (ch | 32) <= 'f'); // base 0: any
    };
    if (flt && c != EOF && ((c | 32) == 'i' || (c | 32) == 'n')) {
        while (c != EOF && ((c | 32) >= 'a' && (c | 32) <= 'z')) { t.push_back((char)c); c = in_get(); }
    } else {
        bool any = false;
        if (!flt && c == '0') {
            t.push_back('0'); any = true; c = in_get();
            if ((base == hex || base == 0) && (c | 32) == 'x') { t.push_back((char)c); c = in_get(); }
        }
        while (c != EOF && digit(c)) { t.push_back((char)c); any = true; c = in_get(); }
        if (flt && c == '.') {
            t.push_back('.'); c = in_get();
            while (c != EOF && digit(c)) { t.push_back((char)c); any = true; c = in_get(); }
        }
        if (flt && any && (c | 32) == 'e') {
            t.push_back((char)c); c = in_get();
            if (c == '+' || c == '-') { t.push_back((char)c); c = in_get(); }
            while (c != EOF && digit(c)) { t.push_back((char)c); c = in_get(); }
        }
        if (!any) { if (c != EOF) in_unget(c); setstate(failbit); return false; }
    }
    if (c == EOF) setstate(eofbit);
    else in_unget(c);
    return true;
}

static int num_base(ios_base::fmtflags f) {
    f &= ios_base::basefield;
    return f == ios_base::hex ? 16 : f == ios_base::oct ? 8 : f == ios_base::dec ? 10 : 0;
}

template <class T> istream& istream::get_signed(T& v, long long lo, long long hi) {
    string t;
    if (!read_number(t, false)) { v = 0; return *this; }
    char* e;
    errno = 0;
    long long r = strtoll(t.c_str(), &e, num_base(m_flags));
    if (*e) { v = 0; setstate(failbit); }
    else if (errno == ERANGE || r < lo || r > hi) { v = (T)(r < 0 ? lo : hi); setstate(failbit); }
    else v = (T)r;
    return *this;
}

template <class T> istream& istream::get_unsigned(T& v, unsigned long long hi) {
    string t;
    if (!read_number(t, false)) { v = 0; return *this; }
    char* e;
    errno = 0;
    unsigned long long r = strtoull(t.c_str(), &e, num_base(m_flags));
    if (*e) { v = 0; setstate(failbit); }
    else if (errno == ERANGE || r > hi) { v = (T)hi; setstate(failbit); }
    else v = (T)r;
    return *this;
}

istream& istream::operator>>(short& v) { return get_signed(v, -32768, 32767); }
istream& istream::operator>>(int& v) { return get_signed(v, -2147483647 - 1, 2147483647); }
istream& istream::operator>>(long& v) { return get_signed(v, (long long)(-9223372036854775807L - 1), 9223372036854775807L); }
istream& istream::operator>>(long long& v) { return get_signed(v, -9223372036854775807LL - 1, 9223372036854775807LL); }
istream& istream::operator>>(unsigned short& v) { return get_unsigned(v, 65535); }
istream& istream::operator>>(unsigned& v) { return get_unsigned(v, 4294967295u); }
istream& istream::operator>>(unsigned long& v) { return get_unsigned(v, ~0ull); }
istream& istream::operator>>(unsigned long long& v) { return get_unsigned(v, ~0ull); }

istream& istream::operator>>(bool& v) {
    if (m_flags & boolalpha) {
        string t;
        if (*this >> t) {
            if (t == "true") v = true;
            else if (t == "false") v = false;
            else { v = false; setstate(failbit); }
        }
        return *this;
    }
    long long r;
    get_signed(r, -9223372036854775807LL - 1, 9223372036854775807LL);
    if (fail()) { v = false; return *this; }
    if (r != 0 && r != 1) { v = true; setstate(failbit); }
    else v = r;
    return *this;
}

istream& istream::operator>>(double& v) {
    string t;
    if (!read_number(t, true)) { v = 0; return *this; }
    char* e;
    v = strtod(t.c_str(), &e);
    if (*e) { v = 0; setstate(failbit); }
    return *this;
}
istream& istream::operator>>(float& v) { double d; *this >> d; v = (float)d; return *this; }
istream& istream::operator>>(long double& v) { double d; *this >> d; v = d; return *this; }

int istream::get() {
    m_gcount = 0;
    int c = in_get();
    if (c == EOF) setstate(eofbit | failbit);
    else m_gcount = 1;
    m_last = c;
    return c;
}

istream& istream::get(char& c) {
    int r = get();
    if (r != EOF) c = (char)r;
    return *this;
}

istream& istream::get(char* s, streamsize n, char delim) {
    m_gcount = 0;
    int c = 0;
    while (m_gcount + 1 < n && (c = in_get()) != EOF) {
        if (c == (unsigned char)delim) { in_unget(c); break; }
        s[m_gcount++] = (char)c;
    }
    if (n > 0) s[m_gcount] = 0;
    if (c == EOF) setstate(eofbit);
    if (!m_gcount) setstate(failbit);
    return *this;
}

istream& istream::getline(char* s, streamsize n, char delim) {
    m_gcount = 0;
    streamsize len = 0;
    int c = 0;
    for (;;) {
        c = in_get();
        if (c == EOF) { setstate(eofbit); break; }
        m_gcount++;
        if (c == (unsigned char)delim) break;
        if (len + 1 >= n) { in_unget(c); m_gcount--; setstate(failbit); break; }
        s[len++] = (char)c;
    }
    if (n > 0) s[len] = 0;
    if (!m_gcount) setstate(failbit);
    return *this;
}

int istream::peek() {
    m_gcount = 0;
    if (fail()) return EOF;
    int c = in_get();
    if (c == EOF) setstate(eofbit);
    else in_unget(c);
    return c;
}

istream& istream::unget() {
    m_gcount = 0;
    clear(rdstate() & ~eofbit);
    if (m_last == EOF) setstate(badbit);
    else in_unget(m_last);
    m_last = EOF;
    return *this;
}

istream& istream::ignore(streamsize n, int delim) {
    m_gcount = 0;
    while (n == 0x7fffffffffffffffL || m_gcount < n) {
        int c = in_get();
        if (c == EOF) { setstate(eofbit); break; }
        m_gcount++;
        if (c == delim) break;
    }
    return *this;
}

istream& istream::read(char* s, streamsize n) {
    m_gcount = 0;
    while (m_gcount < n) {
        int c = in_get();
        if (c == EOF) { setstate(eofbit | failbit); break; }
        s[m_gcount++] = (char)c;
    }
    return *this;
}

istream& getline(istream& in, string& s, char delim) {
    s.clear();
    in.m_gcount = 0;
    if (in.fail()) return in;
    int c;
    while ((c = in.in_get()) != EOF) {
        in.m_gcount++;
        if (c == (unsigned char)delim) return in;
        s.push_back((char)c);
    }
    in.setstate(ios_base::eofbit);
    if (!in.m_gcount) in.setstate(ios_base::failbit);
    return in;
}
istream& getline(istream& in, string& s) { return getline(in, s, '\n'); }

} // namespace std
