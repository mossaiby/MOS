/* fnmatch and glob: shell-style wildcard patterns (* ? [set] [!set] [a-z], \ escapes). */
#include <fnmatch.h>
#include <glob.h>
#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <sys/stat.h>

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

/* ------------------------------------------------------------ glob */
typedef struct {
    char** v;
    size_t n, cap;
    int flags;
    int (*errfunc)(const char*, int);
    int error;
} found_t;

static int magic(const char* s, size_t n, int flags) {
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '*' || s[i] == '?' || s[i] == '[') return 1;
        if (s[i] == '\\' && !(flags & GLOB_NOESCAPE) && i + 1 < n) i++;
    }
    return 0;
}

/* Copies n characters of a pattern without its backslash escapes. */
static void unescape(char* d, const char* s, size_t n, int flags) {
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\\' && !(flags & GLOB_NOESCAPE) && i + 1 < n) i++;
        *d++ = s[i];
    }
    *d = 0;
}

static int add(found_t* f, const char* path) {
    if (f->n + 1 >= f->cap) {
        size_t cap = f->cap ? f->cap * 2 : 16;
        char** v = realloc(f->v, cap * sizeof *v);
        if (!v) return -1;
        f->v = v, f->cap = cap;
    }
    size_t len = strlen(path);
    int mark = 0;
    struct stat st;
    if ((f->flags & GLOB_MARK) && len && path[len - 1] != '/' && stat(path, &st) == 0 && S_ISDIR(st.st_mode))
        mark = 1;
    char* s = malloc(len + mark + 1);
    if (!s) return -1;
    memcpy(s, path, len);
    if (mark) s[len++] = '/';
    s[len] = 0;
    f->v[f->n++] = s;
    return 0;
}

/* Expands the pattern rest below the directory path (len characters used in path,
 * which has room for PATH_CAP). */
#define PATH_CAP 1024
static int expand(found_t* f, char* path, size_t len, const char* rest) {
    while (*rest == '/') { /* keep the slashes */
        if (len + 1 >= PATH_CAP) return 0;
        path[len++] = *rest++;
    }
    path[len] = 0;
    if (!*rest) return add(f, path);
    const char* end = strchr(rest, '/');
    size_t n = end ? (size_t)(end - rest) : strlen(rest);
    if (!magic(rest, n, f->flags)) {
        if (len + n >= PATH_CAP) return 0;
        unescape(path + len, rest, n, f->flags);
        size_t l2 = strlen(path);
        struct stat st;
        if (!end) return stat(path, &st) == 0 ? add(f, path) : 0;
        if (stat(path, &st) || !S_ISDIR(st.st_mode)) return 0;
        return expand(f, path, l2, end);
    }
    char pat[256];
    if (n >= sizeof pat) return 0;
    memcpy(pat, rest, n);
    pat[n] = 0;
    DIR* d = opendir(len ? path : ".");
    if (!d) {
        if ((f->errfunc && f->errfunc(len ? path : ".", errno)) || (f->flags & GLOB_ERR)) {
            f->error = GLOB_ABORTED;
            return -1;
        }
        return 0;
    }
    int r = 0;
    struct dirent* e;
    int fl = FNM_PERIOD | (f->flags & GLOB_NOESCAPE ? FNM_NOESCAPE : 0);
    while (!r && (e = readdir(d))) {
        if (fnmatch(pat, e->d_name, fl)) continue;
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue; /* even for .* */
        size_t el = strlen(e->d_name);
        if (len + el + 1 >= PATH_CAP) continue;
        memcpy(path + len, e->d_name, el + 1);
        if (end) {
            struct stat st;
            if (stat(path, &st) || !S_ISDIR(st.st_mode)) continue;
            r = expand(f, path, len + el, end);
        } else {
            r = add(f, path);
        }
    }
    closedir(d);
    path[len] = 0;
    return r;
}

static int cmp(const void* a, const void* b) { return strcmp(*(char* const*)a, *(char* const*)b); }

int glob(const char* pattern, int flags, int (*errfunc)(const char*, int), glob_t* g) {
    if (!(flags & GLOB_APPEND)) {
        g->gl_pathc = 0;
        g->gl_pathv = 0;
        if (!(flags & GLOB_DOOFFS)) g->gl_offs = 0;
    }
    size_t offs = flags & GLOB_DOOFFS ? g->gl_offs : 0;
    found_t f = {0, 0, 0, flags, errfunc, 0};
    char* path = malloc(PATH_CAP);
    if (!path) return GLOB_NOSPACE;
    int r = expand(&f, path, 0, pattern);
    free(path);
    if (r && !f.error) f.error = GLOB_NOSPACE;
    if (!f.error && f.n == 0) {
        if (flags & GLOB_NOCHECK) {
            if (add(&f, pattern)) f.error = GLOB_NOSPACE;
        } else {
            f.error = GLOB_NOMATCH;
        }
    }
    if (!f.error && !(flags & GLOB_NOSORT)) qsort(f.v, f.n, sizeof *f.v, cmp);
    if (!f.error) {
        size_t old = g->gl_pathc;
        char** v = realloc(g->gl_pathv, (offs + old + f.n + 1) * sizeof *v);
        if (!v) {
            f.error = GLOB_NOSPACE;
        } else {
            if (!old) for (size_t i = 0; i < offs; i++) v[i] = 0;
            memcpy(v + offs + old, f.v, f.n * sizeof *v);
            v[offs + old + f.n] = 0;
            g->gl_pathv = v;
            g->gl_pathc = old + f.n;
            f.n = 0;
        }
    }
    for (size_t i = 0; i < f.n; i++) free(f.v[i]);
    free(f.v);
    return f.error;
}

void globfree(glob_t* g) {
    if (!g->gl_pathv) return;
    for (size_t i = 0; i < g->gl_pathc; i++) free(g->gl_pathv[g->gl_offs + i]);
    free(g->gl_pathv);
    g->gl_pathv = 0;
    g->gl_pathc = 0;
}
