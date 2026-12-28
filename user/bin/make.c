/* make: maintain programs from a Makefile.
 *
 * A POSIX make with the GNU extensions most Makefiles use: =, :=, ?=, += and define;
 * $(VAR), ${VAR}, $(VAR:a=b) and the automatic variables $@ $< $^ $? $* (and their D/F
 * forms); pattern rules (%.o: %.c), static pattern rules and suffix rules (.c.o:);
 * .PHONY; include; ifeq,
 * ifneq, ifdef, ifndef, else, endif; export; the functions subst, patsubst, strip,
 * findstring, filter, filter-out, sort, word, words, wordlist, firstword, lastword, dir,
 * notdir, suffix, basename, addprefix, addsuffix, join, wildcard, foreach, if, or, and,
 * call, eval, shell, origin, value, error, warning and info.
 *
 * Recipes run one line at a time through /bin/sh -c; a recipe is expanded as a whole when it
 * starts. -j N runs up to N recipes at once (-j alone: as many as are ready, up to 64): the
 * dependency graph is walked again after each job ends, and every target whose prerequisites
 * are all made starts while a job slot is free, for all the goals at once. A failed job
 * stops new ones (unless -k) and make waits for those still running.
 *
 * With -j N, make is a job server, as GNU make is: a pipe holds N - 1 tokens, and MAKEFLAGS
 * gives its two descriptors to the recipes (--jobserver-auth=R,W; the kernel passes them on,
 * see MOS_SPAWN_INHERIT). A sub-make finds them there and takes a token for every job beyond
 * its first, giving it back when the job ends, so the makes of a recursive build run N jobs
 * between them. A sub-make given its own -j leaves the job server and says so. A sub-make
 * with no free token waits for one of its own jobs to end before it looks again.
 * MOS file times have whole seconds, so a target whose prerequisite was rebuilt in this run
 * is rebuilt as well.
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <mos/mos.h>

/* ------------------------------------------------------------------ strings */

typedef struct { char* s; size_t n, cap; } Buf;

static void* xmalloc(size_t n) {
    void* p = malloc(n ? n : 1);
    if (!p) { fputs("make: out of memory\n", stderr); exit(2); }
    return p;
}
static void* xrealloc(void* p, size_t n) {
    p = realloc(p, n ? n : 1);
    if (!p) { fputs("make: out of memory\n", stderr); exit(2); }
    return p;
}
static char* xstrndup(const char* s, size_t n) {
    char* d = xmalloc(n + 1);
    memcpy(d, s, n);
    d[n] = 0;
    return d;
}
static char* xstrdup(const char* s) { return xstrndup(s, strlen(s)); }

static void bput(Buf* b, const char* s, size_t n) {
    if (b->n + n + 1 > b->cap) {
        b->cap = (b->n + n + 1) * 2;
        b->s = xrealloc(b->s, b->cap);
    }
    memcpy(b->s + b->n, s, n);
    b->n += n;
    b->s[b->n] = 0;
}
static void bputs(Buf* b, const char* s) { bput(b, s, strlen(s)); }
static void bputc(Buf* b, char c) { bput(b, &c, 1); }
static char* bdone(Buf* b) {
    if (!b->s) return xstrdup("");
    return b->s;
}
/* append a word, separated by one space */
static void bword(Buf* b, const char* w, size_t n) {
    if (b->n) bputc(b, ' ');
    bput(b, w, n);
}

/* words: iterate over whitespace-separated words */
static const char* next_word(const char* s, size_t* len) {
    while (*s && isspace((unsigned char)*s)) s++;
    if (!*s) return 0;
    const char* e = s;
    while (*e && !isspace((unsigned char)*e)) e++;
    *len = (size_t)(e - s);
    return s;
}
#define FOR_WORDS(w, n, str) for (const char* w = next_word((str), &n); w; w = next_word(w + n, &n))

static char* trim(char* s) {
    while (isspace((unsigned char)*s)) s++;
    char* e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) e--;
    *e = 0;
    return s;
}

/* ------------------------------------------------------------------ diagnostics */

static const char* g_file = "";
static int g_line;

static void fatal(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (g_line) fprintf(stderr, "%s:%d: ", g_file, g_line);
    else fputs("make: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputs(".  Stop.\n", stderr);
    va_end(ap);
    exit(2);
}

/* ------------------------------------------------------------------ variables */

enum { O_DEFAULT, O_ENV, O_FILE, O_CMDLINE, O_OVERRIDE, O_AUTO };
static const char* origin_name[] = {"default", "environment", "file", "command line", "override", "automatic"};

typedef struct Var {
    char* name;
    char* value;
    int recursive;   /* = (expanded when used) rather than := */
    int origin;
    int exported;
    struct Var* next;
} Var;

#define VHASH 256
static Var* g_vars[VHASH];

static unsigned hash(const char* s) {
    unsigned h = 5381;
    while (*s) h = h * 33 + (unsigned char)*s++;
    return h % VHASH;
}
static Var* var_find(const char* name) {
    for (Var* v = g_vars[hash(name)]; v; v = v->next)
        if (!strcmp(v->name, name)) return v;
    return 0;
}
static Var* var_set(const char* name, const char* value, int recursive, int origin) {
    Var* v = var_find(name);
    if (v) {
        if (v->origin > origin && v->origin != O_AUTO) return v; /* command line beats the file */
        free(v->value);
    } else {
        v = xmalloc(sizeof *v);
        memset(v, 0, sizeof *v);
        v->name = xstrdup(name);
        unsigned h = hash(name);
        v->next = g_vars[h];
        g_vars[h] = v;
    }
    v->value = xstrdup(value);
    v->recursive = recursive;
    v->origin = origin;
    return v;
}

static char* expand(const char* s);

/* the value of a variable, expanded */
static char* var_value(const char* name) {
    Var* v = var_find(name);
    if (!v) return xstrdup("");
    if (!v->recursive) return xstrdup(v->value);
    static int depth;
    if (++depth > 100) fatal("Recursive variable '%s' references itself (eventually)", name);
    char* r = expand(v->value);
    depth--;
    return r;
}

/* ------------------------------------------------------------------ patterns */

/* Does word w (length n) match pattern p (with at most one %)? The stem goes to *stem. */
static int pmatch(const char* p, const char* w, size_t n, const char** stem, size_t* stemlen) {
    const char* pc = strchr(p, '%');
    if (!pc) return strlen(p) == n && !memcmp(p, w, n);
    size_t pre = (size_t)(pc - p), suf = strlen(pc + 1);
    if (n < pre + suf) return 0;
    if (memcmp(w, p, pre) || memcmp(w + n - suf, pc + 1, suf)) return 0;
    if (stem) { *stem = w + pre; *stemlen = n - pre - suf; }
    return 1;
}
/* p with its % replaced by the stem */
static void psubst(Buf* b, const char* p, const char* stem, size_t stemlen) {
    const char* pc = strchr(p, '%');
    if (!pc) { bputs(b, p); return; }
    bput(b, p, (size_t)(pc - p));
    bput(b, stem, stemlen);
    bputs(b, pc + 1);
}
static char* patsubst(const char* pat, const char* rep, const char* text) {
    Buf b = {0};
    size_t n;
    FOR_WORDS(w, n, text) {
        const char* stem;
        size_t sl;
        if (pmatch(pat, w, n, &stem, &sl)) {
            Buf t = {0};
            if (strchr(pat, '%')) psubst(&t, rep, stem, sl);
            else bputs(&t, rep);
            bword(&b, t.s ? t.s : "", t.n);
            free(t.s);
        } else {
            bword(&b, w, n);
        }
    }
    return bdone(&b);
}

/* shell-style wildcard match (* ? [...]) for $(wildcard) */
static int glob_match(const char* p, const char* s) {
    for (; *p; p++, s++) {
        if (*p == '*') {
            while (p[1] == '*') p++;
            if (!p[1]) return 1;
            for (; *s; s++)
                if (glob_match(p + 1, s)) return 1;
            return glob_match(p + 1, s);
        }
        if (!*s) return 0;
        if (*p == '?') continue;
        if (*p == '[') {
            const char* q = p + 1;
            int neg = *q == '!' || *q == '^', ok = 0;
            if (neg) q++;
            for (; *q && *q != ']'; q++) {
                if (q[1] == '-' && q[2] && q[2] != ']') {
                    if (*s >= *q && *s <= q[2]) ok = 1;
                    q += 2;
                } else if (*q == *s) ok = 1;
            }
            if (!*q || ok == neg) return 0;
            p = q;
            continue;
        }
        if (*p != *s) return 0;
    }
    return !*s;
}
static int cmp_str(const void* a, const void* b) { return strcmp(*(char* const*)a, *(char* const*)b); }

static void wildcard1(Buf* out, const char* pat) {
    if (!strpbrk(pat, "*?[")) {
        struct stat st;
        if (stat(pat, &st) == 0) bword(out, pat, strlen(pat));
        return;
    }
    const char* slash = strrchr(pat, '/');
    char dir[512];
    const char* base = pat;
    if (slash) {
        size_t dl = (size_t)(slash - pat);
        if (dl >= sizeof dir) return;
        memcpy(dir, pat, dl);
        dir[dl] = 0;
        if (!dl) strcpy(dir, "/");
        base = slash + 1;
    } else {
        strcpy(dir, ".");
    }
    DIR* d = opendir(dir);
    if (!d) return;
    char** names = 0;
    int count = 0;
    struct dirent* e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' && base[0] != '.') continue;
        if (!glob_match(base, e->d_name)) continue;
        names = xrealloc(names, sizeof(char*) * (size_t)(count + 1));
        Buf p = {0};
        if (slash) { bput(&p, pat, (size_t)(slash - pat) + 1); }
        bputs(&p, e->d_name);
        names[count++] = bdone(&p);
    }
    closedir(d);
    qsort(names, (size_t)count, sizeof(char*), cmp_str);
    for (int i = 0; i < count; i++) {
        bword(out, names[i], strlen(names[i]));
        free(names[i]);
    }
    free(names);
}

/* ------------------------------------------------------------------ running commands */

static int g_silent, g_ignore, g_dry, g_keep_going, g_always;
static int g_recipes; /* recipes started: none means "Nothing to be done" for a recipe-less goal */

static void export_vars(void) {
    for (int i = 0; i < VHASH; i++)
        for (Var* v = g_vars[i]; v; v = v->next)
            if (v->exported) {
                char* val = var_value(v->name);
                setenv(v->name, val, 1);
                free(val);
            }
}

/* $(shell cmd): its standard output with newlines turned into spaces */
static char* shell_output(const char* cmd) {
    int fds[2];
    if (pipe(fds) < 0) return xstrdup("");
    export_vars();
    char* argv[] = {(char*)"sh", (char*)"-c", (char*)cmd, 0};
    int stdio[3] = {0, fds[1], 2};
    fflush(stdout);
    pid_t pid = mos_spawn("/bin/sh", argv, environ, stdio, 0);
    close(fds[1]);
    Buf b = {0};
    char tmp[512];
    ssize_t r;
    while ((r = read(fds[0], tmp, sizeof tmp)) > 0) bput(&b, tmp, (size_t)r);
    close(fds[0]);
    if (pid > 0) {
        int st;
        waitpid(pid, &st, 0);
    }
    char* s = bdone(&b);
    size_t n = strlen(s);
    while (n && s[n - 1] == '\n') s[--n] = 0;
    for (char* p = s; *p; p++)
        if (*p == '\n') *p = ' ';
    return s;
}

/* ------------------------------------------------------------------ expansion */

/* split the arguments of a function at top-level commas (at most max pieces) */
static int split_args(const char* s, char** out, int max) {
    int n = 0, depth = 0;
    const char* start = s;
    for (const char* p = s;; p++) {
        if (*p == '(' || *p == '{') depth++;
        else if ((*p == ')' || *p == '}') && depth) depth--;
        if ((*p == ',' && !depth && n < max - 1) || !*p) {
            out[n++] = xstrndup(start, (size_t)(p - start));
            if (!*p) break;
            start = p + 1;
        }
    }
    return n;
}

static char* func_call(const char* name, const char* args);
static void parse_text(char* text);
struct Target;
static struct Target** g_cur_targets;
static int g_ncur;
static struct Pattern* g_cur_pattern;

/* expand a $(...) body: a function, a substitution reference or a variable */
static char* expand_ref(const char* body) {
    /* function: name followed by whitespace */
    size_t i = 0;
    while (body[i] && (isalnum((unsigned char)body[i]) || body[i] == '-')) i++;
    if (i && (body[i] == ' ' || body[i] == '\t')) {
        char name[32];
        if (i < sizeof name) {
            memcpy(name, body, i);
            name[i] = 0;
            char* r = func_call(name, body + i + 1);
            if (r) return r;
        }
    }
    char* e = expand(body);
    /* substitution reference: VAR:a=b */
    char* colon = strchr(e, ':');
    if (colon && strchr(colon, '=')) {
        *colon = 0;
        char* eq = strchr(colon + 1, '=');
        *eq = 0;
        const char* from = colon + 1;
        const char* to = eq + 1;
        char* val = var_value(e);
        char* r;
        if (strchr(from, '%')) {
            r = patsubst(from, to, val);
        } else {
            Buf p = {0}, q = {0};
            bputc(&p, '%'); bputs(&p, from);
            bputc(&q, '%'); bputs(&q, to);
            r = patsubst(p.s, q.s, val);
            free(p.s);
            free(q.s);
        }
        free(val);
        free(e);
        return r;
    }
    /* automatic variables with D/F: $(@D) $(<F) ... */
    size_t len = strlen(e);
    if (len == 2 && strchr("@<^?*%", e[0]) && (e[1] == 'D' || e[1] == 'F')) {
        char n1[2] = {e[0], 0};
        char* val = var_value(n1);
        Buf b = {0};
        size_t n;
        FOR_WORDS(w, n, val) {
            const char* sl = 0;
            for (size_t k = 0; k < n; k++)
                if (w[k] == '/') sl = w + k;
            if (e[1] == 'D') {
                if (sl) bword(&b, w, (size_t)(sl - w) ? (size_t)(sl - w) : 1);
                else bword(&b, ".", 1);
            } else {
                if (sl) bword(&b, sl + 1, (size_t)(w + n - sl - 1));
                else bword(&b, w, n);
            }
        }
        free(val);
        free(e);
        return bdone(&b);
    }
    char* r = var_value(e);
    free(e);
    return r;
}

static char* expand(const char* s) {
    Buf b = {0};
    while (*s) {
        if (*s != '$') {
            const char* d = strchr(s, '$');
            size_t n = d ? (size_t)(d - s) : strlen(s);
            bput(&b, s, n);
            s += n;
            continue;
        }
        s++;
        if (*s == '$') { bputc(&b, '$'); s++; continue; }
        if (!*s) break;
        if (*s == '(' || *s == '{') {
            char open = *s, close = open == '(' ? ')' : '}';
            int depth = 1;
            const char* start = ++s;
            while (*s && depth) {
                if (*s == open) depth++;
                else if (*s == close) depth--;
                if (depth) s++;
            }
            if (!*s) fatal("unterminated variable reference");
            char* body = xstrndup(start, (size_t)(s - start));
            s++;
            char* r = expand_ref(body);
            bputs(&b, r);
            free(r);
            free(body);
            continue;
        }
        char name[2] = {*s++, 0};
        char* r = var_value(name);
        bputs(&b, r);
        free(r);
    }
    return bdone(&b);
}

/* the functions; returns 0 when name is not a function (then it is a variable name) */
static char* func_call(const char* name, const char* args) {
    char* a[3] = {0, 0, 0};
    Buf b = {0};
    size_t n;
#define ARGS(k) split_args(args, a, k)
#define E(i) (a[i] = expand_free(a[i]))
    char* r = 0;
    if (!strcmp(name, "subst") || !strcmp(name, "patsubst")) {
        if (ARGS(3) < 3) fatal("insufficient number of arguments to function '%s'", name);
        for (int i = 0; i < 3; i++) { char* t = expand(a[i]); free(a[i]); a[i] = t; }
        if (name[0] == 's') {
            size_t fl = strlen(a[0]);
            const char* p = a[2];
            if (!fl) bputs(&b, p);
            else {
                const char* q;
                while ((q = strstr(p, a[0]))) {
                    bput(&b, p, (size_t)(q - p));
                    bputs(&b, a[1]);
                    p = q + fl;
                }
                bputs(&b, p);
            }
            r = bdone(&b);
        } else {
            char* pat = trim(a[0]);
            char* rep = trim(a[1]);
            r = patsubst(pat, rep, a[2]);
        }
    } else if (!strcmp(name, "strip")) {
        char* t = expand(args);
        FOR_WORDS(w, n, t) bword(&b, w, n);
        free(t);
        r = bdone(&b);
    } else if (!strcmp(name, "findstring")) {
        ARGS(2);
        for (int i = 0; i < 2; i++) { char* t = expand(a[i] ? a[i] : ""); free(a[i]); a[i] = t; }
        r = xstrdup(strstr(a[1], a[0]) ? a[0] : "");
    } else if (!strcmp(name, "filter") || !strcmp(name, "filter-out")) {
        ARGS(2);
        for (int i = 0; i < 2; i++) { char* t = expand(a[i] ? a[i] : ""); free(a[i]); a[i] = t; }
        int out = name[6] == '-';
        FOR_WORDS(w, n, a[1]) {
            int hit = 0;
            size_t pn;
            FOR_WORDS(p, pn, a[0]) {
                char* pat = xstrndup(p, pn);
                if (pmatch(pat, w, n, 0, 0)) hit = 1;
                free(pat);
                if (hit) break;
            }
            if (hit != out) bword(&b, w, n);
        }
        r = bdone(&b);
    } else if (!strcmp(name, "sort")) {
        char* t = expand(args);
        char** words = 0;
        int count = 0;
        FOR_WORDS(w, n, t) {
            words = xrealloc(words, sizeof(char*) * (size_t)(count + 1));
            words[count++] = xstrndup(w, n);
        }
        qsort(words, (size_t)count, sizeof(char*), cmp_str);
        for (int i = 0; i < count; i++) {
            if (!i || strcmp(words[i], words[i - 1])) bword(&b, words[i], strlen(words[i]));
        }
        for (int i = 0; i < count; i++) free(words[i]);
        free(words);
        free(t);
        r = bdone(&b);
    } else if (!strcmp(name, "word") || !strcmp(name, "wordlist")) {
        int three = name[4] == 'l';
        ARGS(three ? 3 : 2);
        for (int i = 0; i < (three ? 3 : 2); i++) { char* t = expand(a[i] ? a[i] : ""); free(a[i]); a[i] = t; }
        long from = atol(a[0]), to = three ? atol(a[1]) : from;
        const char* text = a[three ? 2 : 1];
        long k = 0;
        FOR_WORDS(w, n, text) {
            k++;
            if (k >= from && k <= to) bword(&b, w, n);
        }
        r = bdone(&b);
    } else if (!strcmp(name, "words") || !strcmp(name, "firstword") || !strcmp(name, "lastword")) {
        char* t = expand(args);
        long k = 0;
        const char* last = 0;
        size_t lastn = 0;
        FOR_WORDS(w, n, t) {
            if (!k && name[0] == 'f') bword(&b, w, n);
            k++;
            last = w;
            lastn = n;
        }
        if (name[0] == 'w') {
            char num[24];
            snprintf(num, sizeof num, "%ld", k);
            bputs(&b, num);
        } else if (name[0] == 'l' && last) {
            bword(&b, last, lastn);
        }
        free(t);
        r = bdone(&b);
    } else if (!strcmp(name, "dir") || !strcmp(name, "notdir") || !strcmp(name, "suffix") ||
               !strcmp(name, "basename")) {
        char* t = expand(args);
        FOR_WORDS(w, n, t) {
            const char* sl = 0;
            const char* dot = 0;
            for (size_t k = 0; k < n; k++) {
                if (w[k] == '/') { sl = w + k; dot = 0; }
                else if (w[k] == '.') dot = w + k;
            }
            if (!strcmp(name, "dir")) {
                if (sl) bword(&b, w, (size_t)(sl - w) + 1);
                else bword(&b, "./", 2);
            } else if (!strcmp(name, "notdir")) {
                if (sl) bword(&b, sl + 1, (size_t)(w + n - sl - 1));
                else bword(&b, w, n);
            } else if (!strcmp(name, "suffix")) {
                if (dot) bword(&b, dot, (size_t)(w + n - dot));
            } else {
                bword(&b, w, dot ? (size_t)(dot - w) : n);
            }
        }
        free(t);
        r = bdone(&b);
    } else if (!strcmp(name, "addprefix") || !strcmp(name, "addsuffix")) {
        ARGS(2);
        for (int i = 0; i < 2; i++) { char* t = expand(a[i] ? a[i] : ""); free(a[i]); a[i] = t; }
        int pre = name[3] == 'p';
        FOR_WORDS(w, n, a[1]) {
            Buf t = {0};
            if (pre) bputs(&t, a[0]);
            bput(&t, w, n);
            if (!pre) bputs(&t, a[0]);
            bword(&b, t.s, t.n);
            free(t.s);
        }
        r = bdone(&b);
    } else if (!strcmp(name, "join")) {
        ARGS(2);
        for (int i = 0; i < 2; i++) { char* t = expand(a[i] ? a[i] : ""); free(a[i]); a[i] = t; }
        size_t n1, n2;
        const char* w1 = next_word(a[0], &n1);
        const char* w2 = next_word(a[1], &n2);
        while (w1 || w2) {
            Buf t = {0};
            if (w1) bput(&t, w1, n1);
            if (w2) bput(&t, w2, n2);
            bword(&b, t.s, t.n);
            free(t.s);
            if (w1) w1 = next_word(w1 + n1, &n1);
            if (w2) w2 = next_word(w2 + n2, &n2);
        }
        r = bdone(&b);
    } else if (!strcmp(name, "wildcard")) {
        char* t = expand(args);
        FOR_WORDS(w, n, t) {
            char* p = xstrndup(w, n);
            wildcard1(&b, p);
            free(p);
        }
        free(t);
        r = bdone(&b);
    } else if (!strcmp(name, "foreach")) {
        if (ARGS(3) < 3) fatal("insufficient number of arguments to function 'foreach'");
        char* var = expand(a[0]);
        char* v = trim(var);
        char* list = expand(a[1]);
        Var* old = var_find(v);
        char* saved = old ? xstrdup(old->value) : 0;
        int saved_rec = old ? old->recursive : 0, saved_origin = old ? old->origin : 0;
        FOR_WORDS(w, n, list) {
            char* word = xstrndup(w, n);
            var_set(v, word, 0, O_AUTO);
            free(word);
            char* t = expand(a[2]);
            if (*t) bword(&b, t, strlen(t));
            free(t);
        }
        if (saved) {
            Var* x = var_set(v, saved, saved_rec, O_AUTO);
            x->origin = saved_origin;
            free(saved);
        } else {
            var_set(v, "", 0, O_AUTO);
        }
        free(var);
        free(list);
        r = bdone(&b);
    } else if (!strcmp(name, "if")) {
        ARGS(3);
        char* c = expand(a[0] ? a[0] : "");
        int yes = *trim(c) != 0;
        free(c);
        r = expand(yes ? (a[1] ? a[1] : "") : (a[2] ? a[2] : ""));
    } else if (!strcmp(name, "or") || !strcmp(name, "and")) {
        char* parts[16];
        int k = split_args(args, parts, 16);
        int and_ = name[0] == 'a';
        r = xstrdup("");
        for (int i = 0; i < k; i++) {
            char* t = expand(parts[i]);
            char* tt = trim(t);
            free(r);
            r = xstrdup(tt);
            free(t);
            if (and_ ? !*r : *r != 0) {
                for (int j = i; j < k; j++) free(parts[j]);
                k = 0;
                break;
            }
            free(parts[i]);
        }
        (void)k;
    } else if (!strcmp(name, "call")) {
        char* parts[10];
        int k = split_args(args, parts, 10);
        char* fname = expand(parts[0]);
        char* saved[10] = {0};
        for (int i = 1; i < 10; i++) {
            char num[4];
            snprintf(num, sizeof num, "%d", i);
            Var* old = var_find(num);
            saved[i] = old ? xstrdup(old->value) : 0;
            char* val = i < k ? expand(parts[i]) : xstrdup("");
            var_set(num, val, 0, O_AUTO);
            free(val);
        }
        var_set("0", trim(fname), 0, O_AUTO);
        Var* f = var_find(trim(fname));
        r = f ? expand(f->value) : xstrdup("");
        for (int i = 1; i < 10; i++) {
            char num[4];
            snprintf(num, sizeof num, "%d", i);
            var_set(num, saved[i] ? saved[i] : "", 0, O_AUTO);
            free(saved[i]);
        }
        for (int i = 0; i < k; i++) free(parts[i]);
        free(fname);
    } else if (!strcmp(name, "eval")) {
        char* t = expand(args);
        struct Target** saved_cur = g_cur_targets;
        int saved_ncur = g_ncur;
        void* saved_pat = g_cur_pattern;
        int saved_line = g_line;
        g_cur_targets = 0;
        parse_text(t);
        free(g_cur_targets);
        g_cur_targets = saved_cur;
        g_ncur = saved_ncur;
        g_cur_pattern = saved_pat;
        g_line = saved_line;
        free(t);
        r = xstrdup("");
    } else if (!strcmp(name, "shell")) {
        char* t = expand(args);
        r = shell_output(t);
        free(t);
    } else if (!strcmp(name, "origin") || !strcmp(name, "value")) {
        char* t = expand(args);
        Var* v = var_find(trim(t));
        if (name[0] == 'o') r = xstrdup(v ? origin_name[v->origin] : "undefined");
        else r = xstrdup(v ? v->value : "");
        free(t);
    } else if (!strcmp(name, "error") || !strcmp(name, "warning") || !strcmp(name, "info")) {
        char* t = expand(args);
        if (name[0] == 'e') fatal("%s", t);
        if (name[0] == 'w') fprintf(stderr, "%s:%d: %s\n", g_file, g_line, t);
        else printf("%s\n", t);
        free(t);
        r = xstrdup("");
    }
    for (int i = 0; i < 3; i++) free(a[i]);
    if (!r) free(b.s);
    return r;
#undef ARGS
#undef E
}

/* ------------------------------------------------------------------ rules */

typedef struct Target {
    char* name;
    char** deps;      /* normal prerequisites */
    int ndeps;
    char** order;     /* order-only prerequisites (after |) */
    int norder;
    char** cmds;
    int ncmds;
    int has_rule;     /* named as a target in a rule */
    int phony;
    int state;        /* 0 new or waiting, 1 being visited, 2 done, 3 its recipe is running */
    int pass;         /* the graph walk that last visited it */
    int resolved;     /* xdeps/xcmds/xstem and mtime are set */
    int circular;     /* the circular-dependency message was printed */
    char** xdeps;     /* prerequisites, pattern rule's included */
    int nxdeps;
    char** xcmds;     /* the recipe (the rule's or a pattern's) */
    int nxcmds;
    char* xstem;
    int result;       /* 0 ok, nonzero failed */
    int remade;       /* recipe ran in this run */
    time_t mtime;     /* 0 when the file does not exist */
    char* path;       /* where VPATH or vpath found it, when not here */
    char* stem;       /* from a static pattern rule */
    const char* file; /* where its recipe was defined */
    int line;
    struct Target* next;
} Target;

typedef struct Pattern {
    char* target;     /* with % */
    char** deps;
    int ndeps;
    char** cmds;
    int ncmds;
    struct Pattern* next;
} Pattern;

#define THASH 512
static Target* g_targets[THASH];
static Pattern* g_patterns;      /* from the Makefile, in order */
static Pattern* g_builtin;       /* built-in rules, tried last */
static char* g_default_goal;

static Target* target_find(const char* name) {
    unsigned h = hash(name) % THASH;
    for (Target* t = g_targets[h]; t; t = t->next)
        if (!strcmp(t->name, name)) return t;
    return 0;
}
static Target* target_get(const char* name) {
    Target* t = target_find(name);
    if (t) return t;
    t = xmalloc(sizeof *t);
    memset(t, 0, sizeof *t);
    t->name = xstrdup(name);
    unsigned h = hash(name) % THASH;
    t->next = g_targets[h];
    g_targets[h] = t;
    return t;
}
static void push(char*** arr, int* n, const char* s) {
    *arr = xrealloc(*arr, sizeof(char*) * (size_t)(*n + 1));
    (*arr)[(*n)++] = xstrdup(s);
}

static Pattern* pattern_add(Pattern** list, const char* target, const char* deps) {
    Pattern* p = xmalloc(sizeof *p);
    memset(p, 0, sizeof *p);
    p->target = xstrdup(target);
    size_t n;
    FOR_WORDS(w, n, deps) {
        char* d = xstrndup(w, n);
        push(&p->deps, &p->ndeps, d);
        free(d);
    }
    Pattern** tail = list;
    while (*tail) tail = &(*tail)->next;
    *tail = p;
    return p;
}


static const char* g_suffixes = ".o .c .s .S .a .h";

static int is_suffix(const char* s, size_t n) {
    size_t m;
    FOR_WORDS(w, m, g_suffixes)
        if (m == n && !memcmp(w, s, n)) return 1;
    return 0;
}

/* .c.o -> %.o: %.c and .c -> %: %.c */
static int suffix_rule(const char* t, char* target, char* dep) {
    if (t[0] != '.' || strchr(t, '/') || strchr(t, '%')) return 0;
    const char* second = strchr(t + 1, '.');
    if (!second) {
        if (!is_suffix(t, strlen(t))) return 0;
        strcpy(target, "%");
        snprintf(dep, 64, "%%%s", t);
        return 1;
    }
    if (strchr(second + 1, '.')) return 0;
    if (!is_suffix(t, (size_t)(second - t)) || !is_suffix(second, strlen(second))) return 0;
    snprintf(target, 64, "%%%s", second);
    snprintf(dep, 64, "%%%.*s", (int)(second - t), t);
    return 1;
}

static char* arch_expand(const char* s);
static void vpath_directive(char* rest);

static void add_rule(char* targets, char* deps, const char* inline_cmd) {
    g_ncur = 0;
    g_cur_pattern = 0;
    char* order = strchr(deps, '|');
    if (order) *order++ = 0;
    /* lib.a(a.o b.o) -> lib.a(a.o) lib.a(b.o) */
    char* xt = 0, *xd = 0, *xo = 0;
    if (strchr(targets, '(')) targets = xt = arch_expand(targets);
    if (strchr(deps, '(')) deps = xd = arch_expand(deps);
    if (order && strchr(order, '(')) order = xo = arch_expand(order);
    /* static pattern rule: targets: target-pattern: prerequisite-patterns */
    char* static_pat = 0;
    char* colon = strchr(deps, ':');
    if (colon) {
        *colon = 0;
        static_pat = trim(deps);
        deps = colon + 1;
        if (!strchr(static_pat, '%')) fatal("target pattern contains no '%%'");
    }
    size_t n;
    FOR_WORDS(w, n, targets) {
        char* t = xstrndup(w, n);
        char st[64], sd[64];
        if (!strcmp(t, ".PHONY")) {
            size_t m;
            FOR_WORDS(d, m, deps) {
                char* dn = xstrndup(d, m);
                target_get(dn)->phony = 1;
                free(dn);
            }
            g_ncur = 0;
            free(t);
            continue;
        }
        if (!strcmp(t, ".SILENT")) { g_silent = 1; free(t); continue; }
        if (!strcmp(t, ".IGNORE")) { g_ignore = 1; free(t); continue; }
        if (!strcmp(t, ".SUFFIXES")) {
            if (!*trim(deps)) g_suffixes = "";
            else {
                Buf b = {0};
                bputs(&b, g_suffixes);
                bword(&b, deps, strlen(deps));
                g_suffixes = bdone(&b);
            }
            free(t);
            continue;
        }
        if (strchr(t, '%')) {
            g_cur_pattern = pattern_add(&g_patterns, t, deps);
            if (inline_cmd) push(&g_cur_pattern->cmds, &g_cur_pattern->ncmds, inline_cmd);
            free(t);
            continue;
        }
        if (!*trim(deps) && suffix_rule(t, st, sd)) {
            g_cur_pattern = pattern_add(&g_patterns, st, sd);
            if (inline_cmd) push(&g_cur_pattern->cmds, &g_cur_pattern->ncmds, inline_cmd);
            free(t);
            continue;
        }
        /* other special targets (.PRECIOUS, .SECONDARY, .DEFAULT, ...) are accepted and ignored */
        int special = t[0] == '.' && isupper((unsigned char)t[1]);
        Target* tg = target_get(t);
        tg->has_rule = 1;
        size_t m;
        char* tdeps = deps;
        if (static_pat) {
            const char* stem;
            size_t sl;
            if (!pmatch(static_pat, t, strlen(t), &stem, &sl))
                fatal("target '%s' doesn't match the target pattern", t);
            Buf b = {0};
            FOR_WORDS(d, m, deps) {
                char* dp = xstrndup(d, m);
                Buf one = {0};
                psubst(&one, dp, stem, sl);
                bword(&b, one.s ? one.s : "", one.n);
                free(one.s);
                free(dp);
            }
            tdeps = bdone(&b);
            /* the stem is $* in the recipe: keep it with the target */
            free(tg->stem);
            tg->stem = xstrndup(stem, sl);
        }
        FOR_WORDS(d, m, tdeps) {
            char* dn = xstrndup(d, m);
            push(&tg->deps, &tg->ndeps, dn);
            free(dn);
        }
        if (order) {
            FOR_WORDS(d, m, order) {
                char* dn = xstrndup(d, m);
                push(&tg->order, &tg->norder, dn);
                free(dn);
            }
        }
        if (tdeps != deps) free(tdeps);
        if (!special) {
            if (!g_default_goal) g_default_goal = xstrdup(t);
            g_cur_targets = xrealloc(g_cur_targets, sizeof(Target*) * (size_t)(g_ncur + 1));
            g_cur_targets[g_ncur++] = tg;
            if (inline_cmd) {
                if (tg->ncmds) {
                    fprintf(stderr, "%s:%d: warning: overriding recipe for target '%s'\n", g_file, g_line, t);
                    tg->ncmds = 0;
                }
                push(&tg->cmds, &tg->ncmds, inline_cmd);
                tg->file = g_file;
                tg->line = g_line;
            }
        }
        free(t);
    }
    free(xt);
    free(xd);
    free(xo);
}

static int g_recipe_started; /* the current rule got recipe lines already (for override warnings) */

static void add_recipe_line(const char* line) {
    if (g_cur_pattern) {
        push(&g_cur_pattern->cmds, &g_cur_pattern->ncmds, line);
        return;
    }
    for (int i = 0; i < g_ncur; i++) {
        Target* t = g_cur_targets[i];
        if (!g_recipe_started && t->ncmds && t->file && (t->file != g_file || t->line < g_line)) {
            fprintf(stderr, "%s:%d: warning: overriding recipe for target '%s'\n", g_file, g_line, t->name);
            t->ncmds = 0;
        }
        push(&t->cmds, &t->ncmds, line);
        t->file = g_file;
        t->line = g_line;
    }
    g_recipe_started = 1;
}

/* ------------------------------------------------------------------ parsing */

typedef struct { int active, taken, parent; } Cond;
#define MAXCOND 32

static void parse_file(const char* path, int must_exist);

static char* read_file(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) return 0;
    Buf b = {0};
    char tmp[4096];
    size_t r;
    while ((r = fread(tmp, 1, sizeof tmp, f)) > 0) bput(&b, tmp, r);
    fclose(f);
    return bdone(&b);
}

/* strip a comment (# not preceded by a backslash) */
static void strip_comment(char* s) {
    for (char* p = s; *p; p++) {
        if (*p == '\\' && p[1] == '#') { memmove(p, p + 1, strlen(p)); continue; }
        if (*p == '#') { *p = 0; return; }
    }
}

/* ifeq (a,b) / ifeq "a" "b" / ifeq 'a' 'b' */
static int eval_ifeq(char* s) {
    s = trim(s);
    char* x = 0;
    char* y = 0;
    if (*s == '(') {
        int depth = 0;
        char* comma = 0;
        char* end = 0;
        for (char* p = s + 1; *p; p++) {
            if (*p == '(') depth++;
            else if (*p == ')') {
                if (!depth) { end = p; break; }
                depth--;
            } else if (*p == ',' && !depth && !comma) comma = p;
        }
        if (!comma || !end) fatal("invalid syntax in conditional");
        *comma = 0;
        *end = 0;
        x = expand(trim(s + 1));
        y = expand(trim(comma + 1));
    } else if (*s == '"' || *s == '\'') {
        char q = *s;
        char* e1 = strchr(s + 1, q);
        if (!e1) fatal("invalid syntax in conditional");
        *e1 = 0;
        char* s2 = e1 + 1;
        while (isspace((unsigned char)*s2)) s2++;
        char q2 = *s2;
        char* e2 = (q2 == '"' || q2 == '\'') ? strchr(s2 + 1, q2) : 0;
        if (!e2) fatal("invalid syntax in conditional");
        *e2 = 0;
        x = expand(s + 1);
        y = expand(s2 + 1);
    } else {
        fatal("invalid syntax in conditional");
    }
    int eq = !strcmp(x, y);
    free(x);
    free(y);
    return eq;
}

static int eval_cond(const char* kw, char* rest) {
    if (!strcmp(kw, "ifeq")) return eval_ifeq(rest);
    if (!strcmp(kw, "ifneq")) return !eval_ifeq(rest);
    char* name = expand(trim(rest));
    Var* v = var_find(trim(name));
    int def = v && v->value[0];
    free(name);
    return !strcmp(kw, "ifdef") ? def : !def;
}

static int keyword(const char* s, const char* kw, char** rest) {
    size_t n = strlen(kw);
    if (strncmp(s, kw, n)) return 0;
    if (s[n] && !isspace((unsigned char)s[n]) && !(s[n] == '(' && kw[0] == 'i')) return 0;
    *rest = (char*)s + n;
    return 1;
}

/* NAME op VALUE, op one of = := ::= ?= += ; returns 1 if it was an assignment */
static int try_assign(char* line, int origin, int exported) {
    /* find the first = and make sure no : (rule) or ; comes before it, except as part of := */
    char* p = line;
    int depth = 0;
    for (; *p; p++) {
        if (*p == '(' || *p == '{') depth++;
        else if ((*p == ')' || *p == '}') && depth) depth--;
        else if (depth) continue;
        else if (*p == '=') break;
        else if (*p == ':' && (p[1] == '=' || (p[1] == ':' && p[2] == '='))) break;
        else if (*p == ':' || *p == ';') return 0;
    }
    if (!*p) return 0;
    char* op = p;
    char kind = '=';
    char* value;
    if (*p == ':') {
        kind = ':';
        value = p[1] == ':' ? p + 3 : p + 2;
    } else {
        if (p > line && (p[-1] == '?' || p[-1] == '+' || p[-1] == '!')) { kind = p[-1]; op = p - 1; }
        value = p + 1;
    }
    *op = 0;
    char* rawname = trim(line);
    char* name = expand(rawname);
    char* nm = trim(name);
    while (isspace((unsigned char)*value)) value++;
    if (!*nm) fatal("empty variable name");
    Var* v = var_find(nm);
    Var* set = 0;
    switch (kind) {
    case '=': set = var_set(nm, value, 1, origin); break;
    case ':': {
        char* e = expand(value);
        set = var_set(nm, e, 0, origin);
        free(e);
        break;
    }
    case '?':
        if (!v) set = var_set(nm, value, 1, origin);
        break;
    case '+':
        if (!v) set = var_set(nm, value, 1, origin);
        else if (v->origin <= origin) {
            Buf b = {0};
            bputs(&b, v->value);
            char* add = v->recursive ? xstrdup(value) : expand(value);
            if (*add) bword(&b, add, strlen(add));
            free(add);
            int rec = v->recursive;
            set = var_set(nm, bdone(&b), rec, origin);
            free(b.s);
        }
        break;
    case '!': {
        char* e = expand(value);
        char* out = shell_output(e);
        set = var_set(nm, out, 0, origin);
        free(out);
        free(e);
        break;
    }
    }
    if (exported && (set || (set = var_find(nm)))) set->exported = 1;
    free(name);
    return 1;
}

static void parse_text(char* text) {
    Cond conds[MAXCOND];
    int ncond = 0;
    int active = 1;
    char* define_name = 0;
    Buf define_val = {0};
    int define_export = 0;
    int line_no = 0;
    char* p = text;
    g_ncur = 0;
    g_cur_pattern = 0;
    while (*p) {
        /* one logical line: join backslash-newline continuations */
        Buf lb = {0};
        int first_line = line_no + 1;
        for (;;) {
            char* nl = strchr(p, '\n');
            size_t n = nl ? (size_t)(nl - p) : strlen(p);
            if (n && p[n - 1] == '\r') n--;
            line_no++;
            int cont = n && p[n - 1] == '\\';
            if (cont) {
                /* an even number of backslashes is not a continuation */
                size_t k = 0;
                while (k < n && p[n - 1 - k] == '\\') k++;
                cont = k & 1;
            }
            bput(&lb, p, cont ? n - 1 : n);
            p = nl ? nl + 1 : p + strlen(p);
            if (!cont || !*p) break;
            /* the next line's leading whitespace becomes one space */
            while (*p == ' ' || *p == '\t') p++;
            if (lb.n && lb.s[lb.n - 1] != ' ') bputc(&lb, ' ');
        }
        char* line = bdone(&lb);
        g_line = first_line;

        if (define_name) {
            char* t = xstrdup(line);
            char* tt = trim(t);
            if (!strcmp(tt, "endef")) {
                if (active) {
                    Var* v = var_set(define_name, define_val.s ? define_val.s : "", 1, O_FILE);
                    if (define_export) v->exported = 1;
                }
                free(define_name);
                define_name = 0;
                free(define_val.s);
                define_val = (Buf){0};
            } else {
                if (define_val.n) bputc(&define_val, '\n');
                bputs(&define_val, line);
            }
            free(t);
            free(line);
            continue;
        }

        if (line[0] == '\t' && (g_ncur || g_cur_pattern)) {
            if (active) add_recipe_line(line + 1);
            free(line);
            continue;
        }
        strip_comment(line);
        char* s = trim(line);
        char* rest;
        if (!*s) { free(line); continue; }

        /* conditionals are processed even when inactive */
        if (keyword(s, "ifeq", &rest) || keyword(s, "ifneq", &rest) || keyword(s, "ifdef", &rest) ||
            keyword(s, "ifndef", &rest)) {
            if (ncond == MAXCOND) fatal("conditionals nested too deeply");
            char kw[8];
            size_t kl = (size_t)(rest - s);
            memcpy(kw, s, kl);
            kw[kl] = 0;
            int v = active ? eval_cond(kw, rest) : 0;
            conds[ncond++] = (Cond){v, v, active};
            active = active && v;
            free(line);
            continue;
        }
        if (keyword(s, "else", &rest)) {
            if (!ncond) fatal("extraneous 'else'");
            Cond* c = &conds[ncond - 1];
            rest = trim(rest);
            int v;
            if (!*rest) v = !c->taken;
            else {
                char* r2;
                char kw[8] = "";
                if (keyword(rest, "ifeq", &r2) || keyword(rest, "ifneq", &r2) || keyword(rest, "ifdef", &r2) ||
                    keyword(rest, "ifndef", &r2)) {
                    size_t kl = (size_t)(r2 - rest);
                    memcpy(kw, rest, kl);
                    kw[kl] = 0;
                    v = !c->taken && c->parent ? eval_cond(kw, r2) : 0;
                } else {
                    fatal("extraneous text after 'else' directive");
                    v = 0;
                }
            }
            if (v) c->taken = 1;
            c->active = v;
            active = c->parent && v;
            free(line);
            continue;
        }
        if (!strcmp(s, "endif")) {
            if (!ncond) fatal("extraneous 'endif'");
            active = conds[--ncond].parent;
            free(line);
            continue;
        }
        if (!active) { free(line); continue; }

        int exported = 0;
        int origin = O_FILE;
        if (keyword(s, "override", &rest)) { s = trim(rest); origin = O_OVERRIDE; }
        if (keyword(s, "export", &rest)) {
            exported = 1;
            s = trim(rest);
            if (!*s) { /* export with no names: export everything defined so far */
                for (int i = 0; i < VHASH; i++)
                    for (Var* v = g_vars[i]; v; v = v->next) v->exported = 1;
                free(line);
                continue;
            }
        }
        if (keyword(s, "unexport", &rest)) {
            char* names = expand(rest);
            size_t n;
            FOR_WORDS(w, n, names) {
                char* nm = xstrndup(w, n);
                Var* v = var_find(nm);
                if (v) v->exported = 0;
                free(nm);
            }
            free(names);
            free(line);
            continue;
        }
        if (keyword(s, "define", &rest)) {
            char* nm = trim(rest);
            size_t l = strlen(nm);
            if (l && nm[l - 1] == '=') { nm[--l] = 0; if (l && (nm[l-1] == ':' || nm[l-1] == '?' || nm[l-1] == '+')) nm[--l] = 0; }
            char* e = expand(trim(nm));
            define_name = xstrdup(trim(e));
            free(e);
            define_export = exported;
            g_ncur = 0;
            g_cur_pattern = 0;
            free(line);
            continue;
        }
        if (keyword(s, "vpath", &rest) && !strchr("=:+?!", rest[strspn(rest, " \t")] ? rest[strspn(rest, " \t")] : '#')) {
            vpath_directive(rest);
            free(line);
            continue;
        }
        if (keyword(s, "include", &rest) || keyword(s, "-include", &rest) || keyword(s, "sinclude", &rest)) {
            int must = s[0] == 'i';
            char* files = expand(rest);
            size_t n;
            const char* saved_file = g_file;
            int saved_line = g_line;
            FOR_WORDS(w, n, files) {
                char* f = xstrndup(w, n);
                parse_file(f, must);
                free(f);
            }
            g_file = saved_file;
            g_line = saved_line;
            g_ncur = 0;
            g_cur_pattern = 0;
            free(files);
            free(line);
            continue;
        }
        if (try_assign(s, origin, exported)) {
            g_ncur = 0;
            g_cur_pattern = 0;
            free(line);
            continue;
        }
        if (exported) { /* export NAME... */
            char* names = expand(s);
            size_t n;
            FOR_WORDS(w, n, names) {
                char* nm = xstrndup(w, n);
                Var* v = var_find(nm);
                if (!v) v = var_set(nm, "", 1, O_FILE);
                v->exported = 1;
                free(nm);
            }
            free(names);
            free(line);
            continue;
        }

        /* a rule: targets : prerequisites [; recipe] */
        char* semi = 0;
        {
            int depth = 0;
            for (char* q = s; *q; q++) {
                if (*q == '(' || *q == '{') depth++;
                else if ((*q == ')' || *q == '}') && depth) depth--;
                else if (*q == ';' && !depth) { semi = q; break; }
            }
        }
        char* inline_cmd = 0;
        if (semi) {
            *semi = 0;
            inline_cmd = semi + 1;
            while (*inline_cmd == ' ' || *inline_cmd == '\t') inline_cmd++;
        }
        char* ex = expand(s);
        char* colon = 0;
        for (char* q = ex; *q; q++)
            if (*q == ':') { colon = q; break; }
        if (!colon) {
            /* a lone macro call that expanded to nothing is fine */
            if (*trim(ex)) fatal("missing separator");
            free(ex);
            free(line);
            continue;
        }
        *colon = 0;
        char* deps = colon + 1;
        if (*deps == ':') deps++; /* double-colon rules are treated as ordinary ones */
        if (strchr(deps, '=')) { /* target-specific variable: applied globally */
            try_assign(deps, O_FILE, 0);
            free(ex);
            free(line);
            g_ncur = 0;
            g_cur_pattern = 0;
            continue;
        }
        g_recipe_started = inline_cmd != 0;
        add_rule(ex, deps, inline_cmd);
        free(ex);
        free(line);
    }
    if (ncond) fatal("missing 'endif'");
    if (define_name) fatal("missing 'endef', unterminated 'define'");
}

static void parse_file(const char* path, int must_exist) {
    char* text = read_file(path);
    if (!text) {
        if (must_exist) fatal("%s: %s", path, strerror(errno));
        return;
    }
    const char* saved = g_file;
    g_file = xstrdup(path);
    parse_text(text);
    g_file = saved;
    free(text);
}

/* ------------------------------------------------------------------ building */

static int g_skew;   /* a file was newer than the clock: warn at the end, like GNU make */

static time_t file_time(const char* name) {
    struct stat st;
    if (stat(name, &st) < 0) return 0;
    time_t now = time(0);
    if (st.st_mtime > now + 1) {   /* a machine without a clock (the Pi) still builds, with a warning */
        fflush(stdout);
        fprintf(stderr, "make: Warning: File '%s' has modification time %ld s in the future\n", name,
                (long)(st.st_mtime - now));
        g_skew = 1;
    }
    return st.st_mtime ? st.st_mtime : 1;
}

/* ------------------------------------------------------------------ archive members, vpath */

/* is name an archive member, ARCHIVE(MEMBER)? */
static int member_split(const char* name, size_t* alen, const char** mem, size_t* mlen) {
    const char* o = strchr(name, '(');
    size_t n = strlen(name);
    if (!o || o == name || n < 3 || name[n - 1] != ')' || o + 1 >= name + n - 1) return 0;
    *alen = (size_t)(o - name);
    *mem = o + 1;
    *mlen = (size_t)(name + n - 1 - (o + 1));
    return 1;
}

/* "lib.a(a.o b.o)" in a rule stands for "lib.a(a.o) lib.a(b.o)" */
static char* arch_expand(const char* s) {
    Buf b = {0};
    const char* p = s;
    for (;;) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        const char* w = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '(') p++;
        const char* close = *p == '(' && p > w ? strchr(p, ')') : 0;
        if (!close) {
            while (*p && *p != ' ' && *p != '\t') p++;
            bword(&b, w, (size_t)(p - w));
            continue;
        }
        size_t alen = (size_t)(p - w), n;
        char* inner = xstrndup(p + 1, (size_t)(close - p - 1));
        FOR_WORDS(m, n, inner) {
            Buf one = {0};
            bput(&one, w, alen);
            bputc(&one, '(');
            bput(&one, m, n);
            bputc(&one, ')');
            bword(&b, one.s, one.n);
            free(one.s);
        }
        free(inner);
        p = close + 1;
    }
    return b.s ? bdone(&b) : xstrdup("");
}

/* the modification time a member records in an ar archive (the archive's own when the
   member has none), 0 when the archive or the member does not exist. Names of up to 15
   characters sit in the member header; longer ones are in the GNU "//" table (the header
   says "/offset") or, BSD style, right after the header ("#1/length", counted in the size). */
static time_t member_time(const char* arch, const char* mem, size_t mlen) {
    for (const char* sl = mem; sl < mem + mlen; sl++)   /* members are stored by base name */
        if (*sl == '/') { mlen -= (size_t)(sl + 1 - mem); mem = sl + 1; sl = mem - 1; }
    FILE* f = fopen(arch, "rb");
    if (!f) return 0;
    char hdr[60];
    time_t t = 0;
    char* names = 0;     /* the GNU long-name table */
    long nnames = 0;
    if (fread(hdr, 1, 8, f) == 8 && !memcmp(hdr, "!<arch>\n", 8)) {
        while (fread(hdr, 1, 60, f) == 60 && hdr[58] == '`') {
            char num[13];
            memcpy(num, hdr + 48, 10);
            num[10] = 0;
            long size = atol(num), full = size;
            if (size < 0) break;
            const char* nm = hdr;
            size_t nl = 16;
            char* lname = 0;
            if (hdr[0] == '/' && hdr[1] == '/' && hdr[2] == ' ' && !names) { /* the long-name table */
                names = malloc((size_t)size + 1);
                if (!names || fread(names, 1, (size_t)size, f) != (size_t)size) break;
                names[size] = 0;
                nnames = size;
                if (size & 1) fgetc(f);
                continue;
            }
            if (hdr[0] == '/' && isdigit((unsigned char)hdr[1])) { /* GNU: "/offset" */
                long off = atol(hdr + 1);
                if (!names || off < 0 || off >= nnames) nl = 0;
                else {
                    nm = names + off;
                    nl = 0;
                    while (off + (long)nl < nnames && nm[nl] != '/' && nm[nl] != '\n') nl++;
                }
            } else if (!memcmp(hdr, "#1/", 3)) { /* BSD: the name follows the header */
                long ln = atol(hdr + 3);
                if (ln <= 0 || ln > size || !(lname = malloc((size_t)ln + 1))) break;
                if (fread(lname, 1, (size_t)ln, f) != (size_t)ln) { free(lname); break; }
                lname[ln] = 0;
                nm = lname;
                nl = strlen(lname);   /* the name may be padded with NULs */
                size -= ln;
            } else {
                while (nl && (hdr[nl - 1] == ' ' || hdr[nl - 1] == '/')) nl--;
                if (hdr[0] == '/') nl = 0;   /* the symbol table */
            }
            int hit = nl && nl == mlen && !memcmp(nm, mem, mlen);
            free(lname);
            if (hit) {
                memcpy(num, hdr + 16, 12);
                num[12] = 0;
                t = atol(num);
                if (!t) {
                    struct stat st;
                    t = fstat(fileno(f), &st) == 0 && st.st_mtime ? st.st_mtime : 1;
                }
                break;
            }
            if (fseek(f, size + (full & 1), SEEK_CUR)) break;
        }
    }
    free(names);
    fclose(f);
    return t;
}

/* a file's or a member's time */
static time_t name_time(const char* name) {
    size_t alen, mlen;
    const char* mem;
    if (!member_split(name, &alen, &mem, &mlen)) return file_time(name);
    char* arch = xstrndup(name, alen);
    time_t t = member_time(arch, mem, mlen);
    free(arch);
    return t;
}

typedef struct VPath { char* pat; char* dirs; struct VPath* next; } VPath;
static VPath* g_vpaths;

/* the vpath directive: vpath PATTERN DIRS, vpath PATTERN (clear it), vpath (clear all) */
static void vpath_directive(char* rest) {
    char* e = expand(rest);
    size_t n;
    const char* w = next_word(e, &n);
    if (!w) {
        g_vpaths = 0;
    } else {
        char* pat = xstrndup(w, n);
        char* dirs = trim((char*)w + n);
        if (!*dirs) {
            for (VPath** pp = &g_vpaths; *pp;) {
                if (!strcmp((*pp)->pat, pat)) *pp = (*pp)->next;
                else pp = &(*pp)->next;
            }
            free(pat);
        } else {
            VPath* v = xmalloc(sizeof *v);
            v->pat = pat;
            v->dirs = xstrdup(dirs);
            v->next = 0;
            VPath** pp = &g_vpaths;
            while (*pp) pp = &(*pp)->next;
            *pp = v;
        }
    }
    free(e);
}

/* dir/name in one of the directories (separated by blanks or colons) that exists */
static char* search_dirs(const char* dirs, const char* name) {
    const char* p = dirs;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ':') p++;
        const char* d = p;
        while (*p && *p != ' ' && *p != '\t' && *p != ':') p++;
        if (p == d) break;
        Buf b = {0};
        bput(&b, d, (size_t)(p - d));
        if (b.s[b.n - 1] != '/') bputc(&b, '/');
        bputs(&b, name);
        char* path = bdone(&b);
        struct stat st;
        if (stat(path, &st) == 0) return path;
        free(path);
    }
    return 0;
}

/* where the vpath directives, then VPATH, find a file that is not in the current directory */
static char* vpath_find(const char* name) {
    if (name[0] == '/' || strchr(name, '(')) return 0;
    for (VPath* v = g_vpaths; v; v = v->next) {
        if (!pmatch(v->pat, name, strlen(name), 0, 0)) continue;
        char* path = search_dirs(v->dirs, name);
        if (path) return path;
    }
    char* dirs = var_value("VPATH");
    char* path = search_dirs(dirs, name);
    free(dirs);
    return path;
}

/* is the directory that vpath found path in one of GPATH's? A target found there that must
   be remade is remade there, not in the current directory (GNU make). */
static int in_gpath(const char* path) {
    const char* sl = strrchr(path, '/');
    if (!sl) return 0;
    size_t dl = (size_t)(sl - path);
    while (dl > 1 && path[dl - 1] == '/') dl--;
    char* g = var_value("GPATH");
    int hit = 0;
    const char* p = g;
    while (*p && !hit) {
        while (*p == ' ' || *p == '\t' || *p == ':') p++;
        const char* d = p;
        while (*p && *p != ' ' && *p != '\t' && *p != ':') p++;
        size_t n = (size_t)(p - d);
        while (n > 1 && d[n - 1] == '/') n--;
        if (n && n == dl && !memcmp(d, path, n)) hit = 1;
    }
    free(g);
    return hit;
}

static int make(const char* name, int depth, const char* parent);

/* can name be made: an existing file, an explicit target, or (one level) a pattern rule? */
static Pattern* find_pattern(const char* name, int depth, const char** stem, size_t* stemlen);

static int can_make(const char* name, int depth) {
    if (name_time(name)) return 1;
    Target* t = target_find(name);
    if (t && (t->has_rule || t->phony)) return 1;
    char* vp = vpath_find(name);
    if (vp) {
        free(vp);
        return 1;
    }
    if (depth > 1) return 0;
    const char* stem;
    size_t sl;
    return find_pattern(name, depth + 1, &stem, &sl) != 0;
}

static Pattern* find_in(Pattern* list, const char* name, int depth, const char** stem, size_t* stemlen) {
    for (Pattern* p = list; p; p = p->next) {
        if (!p->ncmds) continue;
        if (!pmatch(p->target, name, strlen(name), stem, stemlen)) continue;
        int ok = 1;
        for (int i = 0; i < p->ndeps && ok; i++) {
            Buf b = {0};
            psubst(&b, p->deps[i], *stem, *stemlen);
            char* dep = bdone(&b);
            if (strcmp(dep, name) == 0 || !can_make(dep, depth)) ok = 0;
            free(dep);
        }
        if (ok) return p;
    }
    return 0;
}

static Pattern* find_pattern(const char* name, int depth, const char** stem, size_t* stemlen) {
    size_t alen, mlen;
    const char* mem;
    if (member_split(name, &alen, &mem, &mlen)) {
        /* ARCHIVE(MEMBER) is made by a rule for (MEMBER), such as the built-in (%): % */
        const char* m = name + alen;   /* "(MEMBER)" */
        Pattern* p = find_in(g_patterns, m, depth, stem, stemlen);
        if (!p) p = find_in(g_builtin, m, depth, stem, stemlen);
        if (p) return p;
    }
    Pattern* p = find_in(g_patterns, name, depth, stem, stemlen);
    if (!p) p = find_in(g_builtin, name, depth, stem, stemlen);
    return p;
}

static void set_auto(const char* name, const char* value) { var_set(name, value, 0, O_AUTO); }

/* ------------------------------------------------------------------ jobs */

#define PENDING (-1)   /* make(): not finished yet (a recipe is running or waits for one) */
#define MAX_JOBS 64

typedef struct {
    Target* t;
    char** lines;      /* expanded recipe lines, prefixes stripped */
    char* flags;       /* per line: 1 silent, 2 ignore errors, 4 run even with -n */
    int nlines, next;
    pid_t pid;
} Job;

static Job g_jobs[MAX_JOBS];
static int g_njobs, g_maxjobs = 1, g_stop, g_pass;
static int g_js_r = -1, g_js_w = -1;   /* the job server's pipe, or -1 */
static int g_held;                     /* tokens taken from it (the first job needs none) */

/* may another job start now? With a job server every job but the first takes a token */
static int job_slot(void) {
    if (g_njobs >= MAX_JOBS) return 0;
    if (g_js_r < 0) return g_njobs < g_maxjobs;
    if (g_njobs < g_held + 1) return 1;
    char c;
    if (read(g_js_r, &c, 1) == 1) {
        g_held++;
        return 1;
    }
    return 0;   /* EAGAIN: the other makes have them all */
}

/* give back the tokens the running jobs no longer need */
static void tokens_release(void) {
    while (g_js_w >= 0 && g_held > (g_njobs ? g_njobs - 1 : 0)) {
        char c = '+';
        if (write(g_js_w, &c, 1) != 1) break;
        g_held--;
    }
}

static void job_free(Job* j) {
    for (int i = 0; i < j->nlines; i++) free(j->lines[i]);
    free(j->lines);
    free(j->flags);
}

static void target_done(Target* t, int result) {
    t->remade = 1;
    t->mtime = t->path ? file_time(t->path) : name_time(t->name);
    if (!t->mtime) t->mtime = time(0);
    t->state = 2;
    t->result = result;
}

/* start j's next line; returns 1 when a process runs, 0 when the recipe is finished
   (*code set: 0, or the failing line's exit code) */
static int job_step(Job* j, int* code) {
    *code = 0;
    while (j->next < j->nlines) {
        int i = j->next++;
        char* c = j->lines[i];
        if (!(j->flags[i] & 1) || g_dry) {
            puts(c);
            fflush(stdout);
        }
        if (g_dry && !(j->flags[i] & 4)) continue;
        fflush(stdout);
        fflush(stderr);
        export_vars();
        char* argv[] = {(char*)"sh", (char*)"-c", c, 0};
        int stdio[3] = {0, 1, 2};
        j->pid = mos_spawn("/bin/sh", argv, environ, stdio, g_js_r >= 0 ? MOS_SPAWN_INHERIT : 0);
        if (j->pid > 0) return 1;
        fprintf(stderr, "make: /bin/sh: %s\n", strerror(errno));
        *code = 127;
        return 0;
    }
    return 0;
}

/* a line of j ended with code: report it; returns 1 when the recipe goes on */
static int line_ended(Job* j, int code) {
    if (!code) return 1;
    Target* t = j->t;
    int i = j->next - 1;
    const char* file = t->file ? t->file : "<builtin>";
    if (j->flags[i] & 2) {
        fprintf(stderr, "make: [%s:%d: %s] Error %d (ignored)\n", file, t->line, t->name, code);
        return 1;
    }
    fprintf(stderr, "make: *** [%s:%d: %s] Error %d\n", file, t->line, t->name, code);
    return 0;
}

/* run the recipe of t until a line needs a process: 0 finished (t done), 1 running */
static int job_run(Job* j) {
    for (;;) {
        int code;
        if (job_step(j, &code)) return 1;
        if (code && !line_ended(j, code)) {
            if (!g_keep_going) g_stop = 1;
            target_done(j->t, code);
            return 0;
        }
        if (j->next >= j->nlines) {
            target_done(j->t, 0);
            return 0;
        }
    }
}

/* expand t's recipe and start it; returns 1 if it is running, 0 if it finished at once */
static int job_start(Target* t) {
    g_recipes++;
    Job* j = &g_jobs[g_njobs];
    memset(j, 0, sizeof *j);
    j->t = t;
    for (int i = 0; i < t->nxcmds; i++) {
        char* cmd = expand(t->xcmds[i]);
        char* c = cmd;
        int f = (g_silent ? 1 : 0) | (g_ignore ? 2 : 0);
        for (;; c++) {
            if (*c == '@') f |= 1;
            else if (*c == '-') f |= 2;
            else if (*c == '+') f |= 4;
            else if (*c != ' ' && *c != '\t') break;
        }
        if (*c) {
            j->lines = xrealloc(j->lines, sizeof(char*) * (size_t)(j->nlines + 1));
            j->flags = xrealloc(j->flags, (size_t)(j->nlines + 1));
            j->lines[j->nlines] = xstrdup(c);
            j->flags[j->nlines++] = (char)f;
        }
        free(cmd);
    }
    t->state = 3;
    if (job_run(j)) {
        g_njobs++;
        return 1;
    }
    job_free(j);
    tokens_release();
    return 0;
}

/* wait for one job's process to end and move that job on */
static void reap_one(void) {
    int st;
    pid_t pid = waitpid(-1, &st, 0);
    if (pid < 0) {   /* no children left (should not happen): fail the running jobs */
        for (int i = 0; i < g_njobs; i++) {
            target_done(g_jobs[i].t, 2);
            job_free(&g_jobs[i]);
        }
        g_njobs = 0;
        g_stop = 1;
        tokens_release();
        return;
    }
    for (int i = 0; i < g_njobs; i++) {
        Job* j = &g_jobs[i];
        if (j->pid != pid) continue;
        int code = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
        int running;
        if (!line_ended(j, code)) {
            if (!g_keep_going) {
                if (!g_stop && g_njobs > 1) fputs("make: *** Waiting for unfinished jobs....\n", stderr);
                g_stop = 1;
            }
            target_done(j->t, code);
            running = 0;
        } else if (j->next >= j->nlines) {
            target_done(j->t, 0);
            running = 0;
        } else {
            running = job_run(j);
        }
        if (!running) {
            job_free(j);
            g_jobs[i] = g_jobs[--g_njobs];
            tokens_release();
        }
        return;
    }
}

/* ------------------------------------------------------------------ the graph */

/* is a recipe for another member of name's archive running? (two ar processes writing one
   archive at once would lose a member, so with -j members are put in one after another) */
static int archive_busy(const char* name) {
    size_t alen, mlen, blen, nlen;
    const char* mem;
    if (!member_split(name, &alen, &mem, &mlen)) return 0;
    for (int i = 0; i < g_njobs; i++)
        if (member_split(g_jobs[i].t->name, &blen, &mem, &nlen) && blen == alen &&
            !memcmp(g_jobs[i].t->name, name, alen))
            return 1;
    return 0;
}

/* find t's recipe and prerequisites (once) */
static void resolve(Target* t) {
    t->resolved = 1;
    t->xcmds = t->cmds;
    t->nxcmds = t->ncmds;
    t->xstem = xstrdup(t->stem ? t->stem : "");
    if (!t->ncmds && !t->phony) {
        const char* st;
        size_t sl;
        Pattern* p = find_pattern(t->name, 0, &st, &sl);
        if (p) {
            free(t->xstem);
            t->xstem = xstrndup(st, sl);
            for (int i = 0; i < p->ndeps; i++) {
                Buf b = {0};
                psubst(&b, p->deps[i], st, sl);
                char* d = bdone(&b);
                push(&t->xdeps, &t->nxdeps, d);
                free(d);
            }
            t->xcmds = p->cmds;
            t->nxcmds = p->ncmds;
        }
    }
    for (int i = 0; i < t->ndeps; i++) push(&t->xdeps, &t->nxdeps, t->deps[i]);
    t->mtime = t->phony ? 0 : name_time(t->name);
    if (!t->mtime && !t->phony && (t->path = vpath_find(t->name)) != 0) t->mtime = file_time(t->path);
}

/* the name a prerequisite goes by in $<, $^ and $?: where vpath found it */
static const char* dep_path(const char* name) {
    Target* d = target_find(name);
    return d && d->path ? d->path : name;
}

/* bring name up to date as far as possible now: its result, or PENDING while a recipe it
   needs is running or waits for a job slot */
static int make(const char* name, int depth, const char* parent) {
    Target* t = target_get(name);
    if (t->state == 2) return t->result;
    if (t->state == 3) return PENDING;
    if (t->state == 1) {
        if (!t->circular) fprintf(stderr, "make: Circular %s <- dependency dropped.\n", name);
        t->circular = 1;
        return 0;
    }
    if (t->pass == g_pass) return PENDING;   /* visited in this walk already, still waiting */
    t->pass = g_pass;
    t->state = 1;
    if (!t->resolved) resolve(t);

    char** deps = t->xdeps;
    int ndeps = t->nxdeps;
    int failed = 0, pending = 0, newer = 0;
    Buf newer_list = {0}, all = {0};
    for (int i = 0; i < ndeps; i++) {
        int r = make(deps[i], depth + 1, name);
        if (r == PENDING) {
            pending = 1;
            continue;
        }
        if (r) {
            failed = r;
            if (!g_keep_going) break;
            continue;
        }
        Target* d = target_find(deps[i]);
        int is_newer = !t->mtime || d->remade || d->phony || (d->mtime && d->mtime > t->mtime);
        if (is_newer) {
            newer = 1;
            bword(&newer_list, dep_path(deps[i]), strlen(dep_path(deps[i])));
        }
        /* $^ lists each prerequisite once */
        int dup = 0;
        for (int j = 0; j < i; j++)
            if (!strcmp(deps[j], deps[i])) dup = 1;
        if (!dup) bword(&all, dep_path(deps[i]), strlen(dep_path(deps[i])));
    }
    for (int i = 0; i < t->norder && !failed; i++) {
        int r = make(t->order[i], depth + 1, name);
        if (r == PENDING) pending = 1;
        else if (r) failed = r;
    }

    int result = failed;
    if (pending && (!failed || g_keep_going)) {
        result = PENDING;
        t->state = 0;
    } else if (!failed) {
        int need = t->phony || !t->mtime || newer || g_always;
        if (!t->mtime && !t->nxcmds && !t->has_rule && !t->phony && !ndeps) {
            if (parent) fprintf(stderr, "make: *** No rule to make target '%s', needed by '%s'.", name, parent);
            else fprintf(stderr, "make: *** No rule to make target '%s'.", name);
            fputs(g_keep_going ? "\n" : "  Stop.\n", stderr);
            result = 2;
        } else if (need && t->nxcmds) {
            if (g_stop) {
                result = 2;           /* a job failed: start no more */
            } else if (archive_busy(name) || !job_slot()) {
                result = PENDING;     /* wait for a free job slot (or for the archive) */
                t->state = 0;
            } else {
                /* a target found through vpath that must be remade is made here, unless it
                   was found in a GPATH directory */
                if (t->path && !in_gpath(t->path)) {
                    free(t->path);
                    t->path = 0;
                }
                size_t alen, mlen;
                const char* mem;
                if (member_split(name, &alen, &mem, &mlen)) {
                    char* arch = xstrndup(name, alen);
                    char* m = xstrndup(mem, mlen);
                    set_auto("@", arch);
                    set_auto("%", m);
                    free(arch);
                    free(m);
                } else {
                    set_auto("@", t->path ? t->path : name);
                    set_auto("%", "");
                }
                set_auto("<", ndeps ? dep_path(deps[0]) : "");
                set_auto("^", all.s ? all.s : "");
                set_auto("+", all.s ? all.s : "");
                set_auto("?", newer_list.s ? newer_list.s : "");
                set_auto("*", t->xstem);
                free(newer_list.s);
                free(all.s);
                return job_start(t) ? PENDING : t->result;
            }
        } else if (need && !t->mtime) {
            t->remade = ndeps > 0; /* a target with no recipe and no file: its prerequisites count */
        }
    }
    free(newer_list.s);
    free(all.s);
    if (result != PENDING) {
        t->state = 2;
        t->result = result;
    }
    return result;
}

/* make the goals: walk the graph, wait for a job, walk again, until each goal is finished
   (results[i]). With -j (or a job server) the goals share the job slots; without, one goal
   is made after the other. After a failure without -k, the goals not made get 2. */
static void build(const char** goals, int n, int* results) {
    int parallel = g_maxjobs > 1 || g_js_r >= 0;
    for (int i = 0; i < n; i++) results[i] = PENDING;
    for (;;) {
        g_pass++;
        int left = 0;
        for (int i = 0; i < n; i++) {
            if (results[i] != PENDING) continue;
            if (g_stop && !g_keep_going && !g_njobs) results[i] = 2;
            else results[i] = make(goals[i], 0, 0);
            if (results[i] == PENDING) {
                left++;
                if (!parallel) break;
            } else if (results[i] && !g_keep_going) {
                g_stop = 1;
                if (!parallel) break;
            }
        }
        if (g_stop && !g_keep_going && !g_njobs) {
            for (int i = 0; i < n; i++)
                if (results[i] == PENDING) results[i] = 2;
            return;
        }
        if (!left) {
            int any = 0;
            for (int i = 0; i < n; i++) any |= results[i] == PENDING;
            if (!any) return;
            continue;
        }
        if (!g_njobs) {   /* cannot happen: something waits, so something runs */
            for (int i = 0; i < n; i++)
                if (results[i] == PENDING) results[i] = 2;
            return;
        }
        reap_one();
    }
}

/* ------------------------------------------------------------------ main */

static void builtin_rules(void) {
    var_set("CC", "tcc", 1, O_DEFAULT);
    var_set("AR", "ar", 1, O_DEFAULT);
    var_set("ARFLAGS", "rcs", 1, O_DEFAULT);
    var_set("RM", "rm -f", 1, O_DEFAULT);
    var_set("SHELL", "/bin/sh", 1, O_DEFAULT);
    var_set("MAKE", "make", 1, O_DEFAULT);
    var_set("COMPILE.c", "$(CC) $(CFLAGS) $(CPPFLAGS) -c", 1, O_DEFAULT);
    var_set("LINK.c", "$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS)", 1, O_DEFAULT);
    var_set("LINK.o", "$(CC) $(LDFLAGS)", 1, O_DEFAULT);
    Pattern* p;
    p = pattern_add(&g_builtin, "%.o", "%.c");
    push(&p->cmds, &p->ncmds, "$(COMPILE.c) -o $@ $<");
    p = pattern_add(&g_builtin, "%.o", "%.s");
    push(&p->cmds, &p->ncmds, "$(CC) $(ASFLAGS) -c -o $@ $<");
    p = pattern_add(&g_builtin, "%.o", "%.S");
    push(&p->cmds, &p->ncmds, "$(CC) $(ASFLAGS) $(CPPFLAGS) -c -o $@ $<");
    p = pattern_add(&g_builtin, "(%)", "%");   /* lib.a(x.o): put x.o into lib.a */
    push(&p->cmds, &p->ncmds, "$(AR) $(ARFLAGS) $@ $<");
    p = pattern_add(&g_builtin, "%", "%.c");
    push(&p->cmds, &p->ncmds, "$(LINK.c) -o $@ $< $(LDLIBS)");
    p = pattern_add(&g_builtin, "%", "%.o");
    push(&p->cmds, &p->ncmds, "$(LINK.o) -o $@ $^ $(LDLIBS)");
}

static char g_dir[512];
static void leave_dir(void) {
    fflush(stderr);
    printf("make: Leaving directory '%s'\n", g_dir);
    fflush(stdout);
}

static void usage(void) {
    fputs("usage: make [-f FILE] [-C DIR] [-j [N]] [-n] [-s] [-k] [-i] [-B] [-e] [-p] [NAME=VALUE]... [TARGET]...\n", stderr);
    exit(2);
}

static void print_db(void) {
    printf("# variables\n");
    for (int i = 0; i < VHASH; i++)
        for (Var* v = g_vars[i]; v; v = v->next)
            if (v->origin != O_ENV && v->origin != O_AUTO)
                printf("%s %s %s\n", v->name, v->recursive ? "=" : ":=", v->value);
    printf("# rules\n");
    for (int i = 0; i < THASH; i++)
        for (Target* t = g_targets[i]; t; t = t->next) {
            if (!t->has_rule && !t->phony) continue;
            printf("%s:", t->name);
            for (int k = 0; k < t->ndeps; k++) printf(" %s", t->deps[k]);
            printf("\n");
            for (int k = 0; k < t->ncmds; k++) printf("\t%s\n", t->cmds[k]);
        }
    for (Pattern* p = g_patterns; p; p = p->next) {
        printf("%s:", p->target);
        for (int k = 0; k < p->ndeps; k++) printf(" %s", p->deps[k]);
        printf("\n");
        for (int k = 0; k < p->ncmds; k++) printf("\t%s\n", p->cmds[k]);
    }
}

int main(int argc, char** argv) {
    const char* files[16];
    int nfiles = 0;
    const char* goals[64];
    int ngoals = 0;
    int env_override = 0, print = 0, jobs_given = 0;
    char* assigns[64];
    int nassign = 0;

    builtin_rules();
    /* a parent make's flags: single letters in the first word, then --jobserver-auth=R,W */
    const char* mf = getenv("MAKEFLAGS");
    int js_r = -1, js_w = -1;
    if (mf) {
        const char* w = mf;
        while (*w == ' ') w++;
        if (*w != '-')
            for (; *w && *w != ' '; w++)
                switch (*w) {
                case 'k': g_keep_going = 1; break;
                case 's': g_silent = 1; break;
                case 'i': g_ignore = 1; break;
                case 'n': g_dry = 1; break;
                case 'B': g_always = 1; break;
                }
        const char* a = strstr(mf, "--jobserver-auth=");
        if (a && sscanf(a + 17, "%d,%d", &js_r, &js_w) != 2) js_r = js_w = -1;
    }
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        if (a[0] == '-' && a[1]) {
            if (!strcmp(a, "--version") || !strcmp(a, "-v")) {
                puts("make (MOS) 1.0");
                return 0;
            }
            if (!strcmp(a, "--help") || !strcmp(a, "-h")) usage();
            if (!strncmp(a, "--jobs", 6)) {
                g_maxjobs = a[6] == '=' ? atoi(a + 7) : MAX_JOBS;
                if (g_maxjobs < 1 || g_maxjobs > MAX_JOBS) g_maxjobs = MAX_JOBS;
                jobs_given = 1;
                continue;
            }
            for (const char* o = a + 1; *o; o++) {
                const char* arg = 0;
                if (strchr("fCjlI", *o)) {
                    if (o[1]) arg = o + 1;
                    else if (i + 1 < argc && *o != 'j' && *o != 'l') arg = argv[++i];
                    else if ((*o == 'j' || *o == 'l') && i + 1 < argc && isdigit((unsigned char)argv[i + 1][0])) arg = argv[++i];
                }
                switch (*o) {
                case 'f':
                    if (!arg) usage();
                    if (nfiles < 16) files[nfiles++] = arg;
                    break;
                case 'C':
                    if (!arg) usage();
                    if (chdir(arg) < 0) {
                        fprintf(stderr, "make: *** %s: %s.  Stop.\n", arg, strerror(errno));
                        return 2;
                    }
                    if (getcwd(g_dir, sizeof g_dir)) {
                        printf("make: Entering directory '%s'\n", g_dir);
                        atexit(leave_dir);
                    }
                    break;
                case 'j':
                    g_maxjobs = arg ? atoi(arg) : MAX_JOBS;
                    if (g_maxjobs < 1 || g_maxjobs > MAX_JOBS) g_maxjobs = MAX_JOBS;
                    jobs_given = 1;
                    break;
                case 'l': case 'I': break; /* accepted, ignored */
                case 'n': g_dry = 1; break;
                case 's': g_silent = 1; break;
                case 'k': g_keep_going = 1; break;
                case 'i': g_ignore = 1; break;
                case 'B': g_always = 1; break;
                case 'e': env_override = 1; break;
                case 'p': print = 1; break;
                case 'r': g_builtin = 0; break;
                case 'w': break;
                default:
                    fprintf(stderr, "make: invalid option -- '%c'\n", *o);
                    usage();
                }
                if (arg) break;
            }
        } else if (strchr(a, '=')) {
            if (nassign < 64) assigns[nassign++] = (char*)a;
        } else if (ngoals < 64) {
            goals[ngoals++] = a;
        }
    }

    /* the job server: a parent's, or our own for -j N */
    if (js_r >= 0) {
        if (jobs_given) {
            fprintf(stderr, "make: warning: -j%d forced in submake: resetting jobserver mode.\n", g_maxjobs);
        } else if (fcntl(js_r, F_GETFL) < 0 || fcntl(js_w, F_GETFL) < 0) {
            fputs("make: warning: jobserver unavailable: using -j1.  Add '+' to parent make rule.\n", stderr);
        } else {
            g_js_r = js_r;
            g_js_w = js_w;
            const char* j = strstr(mf, " -j");
            g_maxjobs = j && atoi(j + 3) > 0 ? atoi(j + 3) : MAX_JOBS; /* passed on; the tokens limit */
            fcntl(g_js_r, F_SETFL, fcntl(g_js_r, F_GETFL) | O_NONBLOCK);
        }
    }
    if (g_js_r < 0 && g_maxjobs > 1) {
        int p[2];
        if (pipe2(p, O_NONBLOCK) == 0) {
            g_js_r = p[0];
            g_js_w = p[1];
            for (int i = 1; i < g_maxjobs; i++) {
                char c = '+';
                if (write(g_js_w, &c, 1) != 1) break;
            }
        }
    }
    {
        char flags[160];
        int n = snprintf(flags, sizeof flags, "%s%s%s%s%s", g_keep_going ? "k" : "", g_silent ? "s" : "",
                         g_ignore ? "i" : "", g_dry ? "n" : "", g_always ? "B" : "");
        if (g_js_r >= 0)
            snprintf(flags + n, sizeof flags - (size_t)n, " -j%d --jobserver-auth=%d,%d", g_maxjobs, g_js_r, g_js_w);
        if (flags[0]) setenv("MAKEFLAGS", flags, 1);
        else unsetenv("MAKEFLAGS");
    }

    /* the environment, then the command line (which the Makefile cannot override) */
    for (char** e = environ; e && *e; e++) {
        char* eq = strchr(*e, '=');
        if (!eq) continue;
        char* nm = xstrndup(*e, (size_t)(eq - *e));
        if (strcmp(nm, "SHELL") && strcmp(nm, "MAKEFLAGS")) {
            Var* v = var_set(nm, eq + 1, 0, env_override ? O_CMDLINE : O_ENV);
            v->exported = 1;
        }
        free(nm);
    }
    for (int i = 0; i < nassign; i++) {
        char* copy = xstrdup(assigns[i]);
        try_assign(copy, O_CMDLINE, 1);
        free(copy);
    }
    char cwd[512];
    if (getcwd(cwd, sizeof cwd)) var_set("CURDIR", cwd, 0, O_FILE);

    if (!nfiles) {
        const char* names[] = {"GNUmakefile", "makefile", "Makefile"};
        for (int i = 0; i < 3; i++)
            if (file_time(names[i])) { files[nfiles++] = names[i]; break; }
    }
    for (int i = 0; i < nfiles; i++) {
        if (!strcmp(files[i], "-")) fatal("reading the Makefile from standard input is not supported");
        parse_file(files[i], 1);
    }
    g_line = 0;
    if (print) print_db();

    if (!ngoals) {
        Var* dg = var_find(".DEFAULT_GOAL");
        if (dg && dg->value[0]) g_default_goal = var_value(".DEFAULT_GOAL");
        if (!g_default_goal) {
            if (print) return 0;
            if (!nfiles) fputs("make: *** No targets specified and no makefile found.  Stop.\n", stderr);
            else fputs("make: *** No targets.  Stop.\n", stderr);
            return 2;
        }
        goals[ngoals++] = trim(g_default_goal);
    }
    int status = 0;
    int results[64];
    for (int i = 0; i < ngoals; i++) target_get(goals[i]);
    build(goals, ngoals, results);
    for (int i = 0; i < ngoals; i++) {
        Target* t = target_get(goals[i]);
        int r = results[i];
        if (r) {
            status = 2;
            if (!g_keep_going) break;
            continue;
        }
        /* like GNU make: a goal with no recipe whose prerequisites ran nothing has nothing done */
        if ((!t->remade || (!t->ncmds && !g_recipes)) && !g_dry) {
            if (t->ncmds || t->phony || !t->has_rule) {
                if (t->phony || (!t->ncmds && t->has_rule))
                    printf("make: Nothing to be done for '%s'.\n", goals[i]);
                else
                    printf("make: '%s' is up to date.\n", goals[i]);
            } else {
                printf("make: Nothing to be done for '%s'.\n", goals[i]);
            }
        }
    }
    while (g_njobs) reap_one();   /* jobs still running after a failure */
    if (g_skew) {
        fflush(stdout);
        fputs("make: warning:  Clock skew detected.  Your build may be incomplete.\n", stderr);
    }
    return status;
}
