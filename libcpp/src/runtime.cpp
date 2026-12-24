// MOS libc++ runtime: exception classes, string conversions, iostreams.
#include <stdexcept>
#include <string>
#include <iostream>
#include <system_error>
#include <functional>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <stdarg.h>
#include <cerrno>

namespace std {

static char* dup_msg(const char* s) {
    size_t n = strlen(s) + 1;
    char* d = static_cast<char*>(malloc(n));
    if (d) memcpy(d, s, n);
    return d;
}

#define MOS_ERROR_IMPL(cls)                                                        \
    cls::cls(const char* w) : m_msg(dup_msg(w)) {}                                 \
    cls::cls(const string& w) : m_msg(dup_msg(w.c_str())) {}                       \
    cls::cls(const cls& o) : exception(o), m_msg(dup_msg(o.what())) {}             \
    cls& cls::operator=(const cls& o) {                                            \
        if (this != &o) { free(m_msg); m_msg = dup_msg(o.what()); }                \
        return *this;                                                              \
    }                                                                              \
    cls::~cls() noexcept { free(m_msg); }                                          \
    const char* cls::what() const noexcept { return m_msg ? m_msg : #cls; }
MOS_ERROR_IMPL(logic_error)
MOS_ERROR_IMPL(runtime_error)
#undef MOS_ERROR_IMPL

void __throw_out_of_range(const char* w) { throw out_of_range(w); }
// referenced by GCC's libsupc++ (eh_alloc) on some targets
void __throw_out_of_range_fmt(const char* fmt, ...) {
    char b[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    throw out_of_range(b);
}
void __throw_length_error(const char* w) { throw length_error(w); }
void __throw_system_error(const char* w) { throw system_error(w); }
void __throw_bad_function_call() { throw bad_function_call(); }

// ---- string conversions
string to_string(int v) { char b[24]; snprintf(b, sizeof b, "%d", v); return b; }
string to_string(long v) { char b[24]; snprintf(b, sizeof b, "%ld", v); return b; }
string to_string(long long v) { char b[24]; snprintf(b, sizeof b, "%lld", v); return b; }
string to_string(unsigned v) { char b[24]; snprintf(b, sizeof b, "%u", v); return b; }
string to_string(unsigned long v) { char b[24]; snprintf(b, sizeof b, "%lu", v); return b; }
string to_string(unsigned long long v) { char b[24]; snprintf(b, sizeof b, "%llu", v); return b; }
string to_string(double v) { char b[48]; snprintf(b, sizeof b, "%f", v); return b; }

template <class T, class F> static T convert(const string& s, size_t* idx, F f, const char* name) {
    char* end;
    errno = 0;
    T v = f(s.c_str(), &end);
    if (end == s.c_str()) throw invalid_argument(name);
    if (errno == ERANGE) throw out_of_range(name);
    if (idx) *idx = (size_t)(end - s.c_str());
    return v;
}
long long stoll(const string& s, size_t* idx, int base) {
    return convert<long long>(s, idx, [base](const char* p, char** e) { return strtoll(p, e, base); }, "stoll");
}
long stol(const string& s, size_t* idx, int base) { return (long)stoll(s, idx, base); }
int stoi(const string& s, size_t* idx, int base) {
    long long v = stoll(s, idx, base);
    if (v < -2147483648LL || v > 2147483647LL) throw out_of_range("stoi");
    return (int)v;
}
unsigned long stoul(const string& s, size_t* idx, int base) {
    return convert<unsigned long>(s, idx, [base](const char* p, char** e) { return strtoul(p, e, base); }, "stoul");
}
double stod(const string& s, size_t* idx) {
    return convert<double>(s, idx, [](const char* p, char** e) { return strtod(p, e); }, "stod");
}

// ---- iostreams
ostream cout(stdout);
ostream cerr(stderr);
istream cin(stdin);

bool istream::read_token(string& s) {
    s.clear();
    int c;
    while ((c = fgetc(m_f)) != EOF && (c == ' ' || c == '\n' || c == '\t' || c == '\r')) {}
    while (c != EOF && c != ' ' && c != '\n' && c != '\t' && c != '\r') {
        s.push_back((char)c);
        c = fgetc(m_f);
    }
    if (s.empty()) m_fail = true;
    return !m_fail;
}
istream& istream::operator>>(string& s) { read_token(s); return *this; }
istream& istream::operator>>(int& v) {
    string t;
    if (read_token(t)) { char* e; v = (int)strtol(t.c_str(), &e, 10); if (*e) m_fail = true; }
    return *this;
}
istream& istream::operator>>(long& v) {
    string t;
    if (read_token(t)) { char* e; v = strtol(t.c_str(), &e, 10); if (*e) m_fail = true; }
    return *this;
}
istream& istream::operator>>(double& v) {
    string t;
    if (read_token(t)) { char* e; v = strtod(t.c_str(), &e); if (*e) m_fail = true; }
    return *this;
}
istream& getline(istream& in, string& s, char delim) {
    s.clear();
    int c;
    bool any = false;
    while ((c = fgetc(in.m_f)) != EOF) {
        any = true;
        if (c == delim) break;
        s.push_back((char)c);
    }
    if (!any) in.m_fail = true;
    return in;
}
istream& getline(istream& in, string& s) { return getline(in, s, '\n'); }

} // namespace std
