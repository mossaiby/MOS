/* fnmatch: shell-style wildcard patterns (* ? [set] [!set] [a-z], \ escapes). */
#include <fnmatch.h>
#include <ctype.h>

static int fold(int c, int flags) { return flags & FNM_CASEFOLD ? tolower(c) : c; }

/* Matches a bracket expression at p (just after '['). Returns the character after ']',
 * with *ok set to whether c matched, or 0 if the bracket is not closed (then '[' is literal). */
static const char* bracket(const char* p, int c, int flags, int* ok) {
    int neg = *p == '!' || *p == '^';
    if (neg) p++;
    int match = 0;
    int first = 1;
    while (*p && (*p != ']' || first)) {
        first = 0;
        int lo = (unsigned char)*p;
        if (lo == '\\' && !(flags & FNM_NOESCAPE) && p[1]) lo = (unsigned char)*++p;
        p++;
        int hi = lo;
        if (*p == '-' && p[1] && p[1] != ']') {
            p++;
            hi = (unsigned char)*p;
            if (hi == '\\' && !(flags & FNM_NOESCAPE) && p[1]) hi = (unsigned char)*++p;
            p++;
        }
        if (fold(lo, flags) <= fold(c, flags) && fold(c, flags) <= fold(hi, flags)) match = 1;
    }
    if (*p != ']') return 0;
    *ok = match != neg;
    return p + 1;
}

static int match(const char* p, const char* s, const char* start, int flags) {
    for (;;) {
        int leading = (flags & FNM_PERIOD) && *s == '.' &&
                      (s == start || ((flags & FNM_PATHNAME) && s[-1] == '/'));
        switch (*p) {
        case 0:
            return *s ? FNM_NOMATCH : 0;
        case '?':
            if (!*s || leading || ((flags & FNM_PATHNAME) && *s == '/')) return FNM_NOMATCH;
            p++, s++;
            break;
        case '*':
            while (*p == '*') p++;
            if (leading) return FNM_NOMATCH;
            for (;;) { /* try every split, shortest first */
                if (!match(p, s, start, flags & ~FNM_PERIOD)) return 0;
                if (!*s || ((flags & FNM_PATHNAME) && *s == '/')) return FNM_NOMATCH;
                s++;
            }
        case '[': {
            if (!*s || leading || ((flags & FNM_PATHNAME) && *s == '/')) return FNM_NOMATCH;
            int ok = 0;
            const char* q = bracket(p + 1, (unsigned char)*s, flags, &ok);
            if (!q) { /* unclosed: a literal '[' */
                if (*s != '[') return FNM_NOMATCH;
                p++, s++;
                break;
            }
            if (!ok) return FNM_NOMATCH;
            p = q, s++;
            break;
        }
        case '\\':
            if (!(flags & FNM_NOESCAPE) && p[1]) p++;
            /* fall through */
        default:
            if (fold((unsigned char)*p, flags) != fold((unsigned char)*s, flags)) return FNM_NOMATCH;
            p++, s++;
            break;
        }
    }
}

int fnmatch(const char* pattern, const char* string, int flags) {
    return match(pattern, string, string, flags);
}
