/* MOS shell: quoting, $VAR and $(command) expansion, wildcards (* ? [...]), pipes (|),
 * redirection (< > >>), command lists (; && ||), aliases, builtins and scripts. Interactive shells
 * edit lines on the screen with Tab completion and a history kept in ~/.sh_history (!! !N ^R),
 * read ~/.shrc, and run every pipeline as a job in its own process group: & ^Z jobs fg bg wait kill %N.
 *   sh              interactive
 *   sh -c "cmd" [NAME ARGS...]   run one command line ($0 NAME, $1... ARGS)
 *   sh FILE [ARGS...]            run a script ($0 FILE, $1... ARGS; also through a #!/bin/sh line) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <ctype.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <pwd.h>
#include <signal.h>
#include <glob.h>
#include <dirent.h>
#include <sys/ioctl.h>
#include <mos/mos.h>

#define MAX_LINE 1024
#define MAX_ARGS 256
#define MAX_CMDS 8
#define HIST 500 /* lines of history kept */

static int g_status;
static char** g_args; /* positional parameters: g_args[0] is $0, then $1 ... */
static int g_nargs = 1;
static char* g_arg0[] = {(char*)"sh", 0};
static int g_interactive;
static int g_eof_typed; /* ^D, as opposed to a terminal that went away */
static int g_subshell;  /* a forked copy running a builtin in a pipeline */

/* ------------------------------------------------------------ history */
static char* g_hist[HIST];
static int g_hist_n;
static int g_hist_base = 1;     /* the number of g_hist[0] (history numbers go on rising) */
static char g_histfile[256];    /* "" for none */

static void hist_push(const char* s) {
    if (g_hist_n == HIST) {
        free(g_hist[0]);
        memmove(g_hist, g_hist + 1, sizeof(char*) * (HIST - 1));
        g_hist_n--;
        g_hist_base++;
    }
    g_hist[g_hist_n++] = strdup(s);
}

static void hist_save_all(void) { /* rewrite the file with what is in memory */
    if (!g_histfile[0]) return;
    FILE* f = fopen(g_histfile, "w");
    if (!f) return;
    for (int i = 0; i < g_hist_n; i++) fprintf(f, "%s\n", g_hist[i]);
    fclose(f);
}

/* $HISTFILE, else ~/.sh_history; an empty HISTFILE keeps history in memory only. */
static void hist_load(void) {
    const char* hf = getenv("HISTFILE");
    const char* home = getenv("HOME");
    if (hf) snprintf(g_histfile, sizeof g_histfile, "%s", hf);
    else if (home && *home) snprintf(g_histfile, sizeof g_histfile, "%s/.sh_history", strcmp(home, "/") ? home : "");
    if (!g_histfile[0]) return;
    FILE* f = fopen(g_histfile, "r");
    if (!f) return;
    char line[MAX_LINE];
    int lines = 0;
    while (fgets(line, sizeof line, f)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (n) hist_push(line), lines++;
    }
    fclose(f);
    g_hist_base = 1;
    if (lines > 2 * HIST) hist_save_all(); /* keep the file from growing without end */
}

/* Lines starting with a space, and repeats of the last line, are not kept. */
static void hist_add(const char* s) {
    if (!*s || *s == ' ' || *s == '\t') return;
    if (g_hist_n && !strcmp(g_hist[g_hist_n - 1], s)) return;
    hist_push(s);
    if (!g_histfile[0]) return;
    int fd = open(g_histfile, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) return;
    write(fd, s, strlen(s));
    write(fd, "\n", 1);
    close(fd);
}

/* The words of a history line, split at unquoted blanks: [first, last) word indices into w. */
static int hist_words(const char* s, const char* w[], int lens[], int max) {
    int n = 0;
    while (*s && n < max) {
        while (*s == ' ' || *s == '\t') s++;
        if (!*s) break;
        const char* b = s;
        char q = 0;
        while (*s && (q || (*s != ' ' && *s != '\t'))) {
            if (q) { if (*s == q) q = 0; }
            else if (*s == '\'' || *s == '"') q = *s;
            else if (*s == '\\' && s[1]) s++;
            s++;
        }
        w[n] = b;
        lens[n++] = (int)(s - b);
    }
    return n;
}

/* !! !N !-N !prefix !$ !* : returns 1 if the line changed (the result is in out),
 * 0 if not, -1 if an event was not found (reported). Not inside '...', not after \ . */
static int hist_expand(const char* in, char* out, int cap) {
    int o = 0, changed = 0;
    char q = 0;
    for (const char* p = in; *p;) {
        char c = *p;
        if (q == '\'') {
            if (c == '\'') q = 0;
        } else if (c == '\\' && p[1]) {
            if (o + 2 >= cap) return -1;
            out[o++] = *p++;
            out[o++] = *p++;
            continue;
        } else if (c == '\'' && !q) q = c;
        else if (c == '"') q = q ? 0 : c;
        else if (c == '!' && p[1] && !strchr(" \t\n=(", p[1]) && !(p > in && p[-1] == '$') && !(q && p[1] == '"')) {
            const char* ev = 0;
            const char* e = p + 1;
            int which = 0; /* 0 the whole line, 1 the last word, 2 all words after the first */
            if (*e == '!') ev = g_hist_n ? g_hist[g_hist_n - 1] : 0, e++;
            else if (*e == '$' || *e == '*') which = *e == '$' ? 1 : 2, ev = g_hist_n ? g_hist[g_hist_n - 1] : 0, e++;
            else if (isdigit((unsigned char)*e) || (*e == '-' && isdigit((unsigned char)e[1]))) {
                int neg = *e == '-';
                long v = strtol(e + neg, (char**)&e, 10);
                int i = neg ? g_hist_n - (int)v : (int)v - g_hist_base;
                if (i >= 0 && i < g_hist_n && v > 0) ev = g_hist[i];
            } else {
                while (*e && !strchr(" \t;&|()<>\"'", *e)) e++;
                size_t n = (size_t)(e - p - 1);
                for (int i = g_hist_n - 1; i >= 0 && !ev; i--)
                    if (!strncmp(g_hist[i], p + 1, n)) ev = g_hist[i];
            }
            if (!ev) {
                fprintf(stderr, "sh: %.*s: event not found\n", (int)(e - p), p);
                return -1;
            }
            const char* from = ev;
            int len = (int)strlen(ev);
            if (which) {
                const char* w[MAX_ARGS];
                int wl[MAX_ARGS];
                int nw = hist_words(ev, w, wl, MAX_ARGS);
                if (which == 1) from = nw ? w[nw - 1] : "", len = nw ? wl[nw - 1] : 0;
                else if (nw > 1) from = w[1], len = (int)(w[nw - 1] + wl[nw - 1] - w[1]);
                else len = 0;
            }
            if (o + len >= cap) return -1;
            memcpy(out + o, from, len);
            o += len;
            p = e;
            changed = 1;
            continue;
        }
        if (o + 1 >= cap) return -1;
        out[o++] = *p++;
    }
    out[o] = 0;
    return changed;
}

/* ------------------------------------------------------------ aliases */
#define MAX_ALIAS 64
static struct { char* name; char* value; int busy; } g_alias[MAX_ALIAS];
static int g_nalias;

static int alias_find(const char* name, size_t n) {
    for (int i = 0; i < g_nalias; i++)
        if (strlen(g_alias[i].name) == n && !strncmp(g_alias[i].name, name, n)) return i;
    return -1;
}

static void alias_set(const char* name, size_t n, const char* value) {
    int i = alias_find(name, n);
    if (i < 0) {
        if (g_nalias == MAX_ALIAS) { fputs("alias: too many aliases\n", stderr); return; }
        i = g_nalias++;
        g_alias[i].name = strndup(name, n);
    } else free(g_alias[i].value);
    g_alias[i].value = strdup(value);
}

static void alias_print(int i) {
    printf("alias %s='", g_alias[i].name);
    for (const char* s = g_alias[i].value; *s; s++) /* quoted so that it can be read back */
        if (*s == '\'') fputs("'\\''", stdout);
        else putchar(*s);
    puts("'");
}

static int g_alias_len;
static int alias_put(char* o, int cap, const char* s, int n) {
    if (g_alias_len + n >= cap) return -1;
    memcpy(o + g_alias_len, s, n);
    g_alias_len += n;
    return 0;
}

/* Replace an alias name in command position (the first word of a command, or the word after an
 * alias whose value ends in a blank) by its value; a name is not expanded inside its own value. */
static int alias_expand(const char* s, char* o, int cap, int depth) {
    int cmdpos = 1;
    while (*s) {
        char c = *s;
        if (c == ' ' || c == '\t') { if (alias_put(o, cap, s++, 1)) return -1; continue; }
        if (c == '#') return alias_put(o, cap, s, (int)strlen(s)); /* a comment */
        if (strchr(";&|()<>", c)) {
            if (alias_put(o, cap, s++, 1)) return -1;
            cmdpos = !strchr("<>", c);
            continue;
        }
        const char* w = s;
        int plain = 1;
        while (*s && !strchr(" \t;&|()<>", *s)) {
            if (*s == '\'' || *s == '"') {
                char q = *s++;
                plain = 0;
                while (*s && *s != q) s += q == '"' && *s == '\\' && s[1] ? 2 : 1;
                if (*s) s++;
            } else if (*s == '\\' && s[1]) plain = 0, s += 2;
            else if (*s == '$' && s[1] == '(') { /* $(...) as one piece */
                int d = 0;
                plain = 0;
                do { if (*s == '(') d++; else if (*s == ')') d--; s++; } while (*s && d);
            } else s++;
        }
        int ai = cmdpos && plain && depth < 16 ? alias_find(w, (size_t)(s - w)) : -1;
        if (ai >= 0 && !g_alias[ai].busy) {
            const char* v = g_alias[ai].value;
            size_t vl = strlen(v);
            g_alias[ai].busy = 1;
            int r = alias_expand(v, o, cap, depth + 1);
            g_alias[ai].busy = 0;
            if (r < 0) return -1;
            cmdpos = vl && (v[vl - 1] == ' ' || v[vl - 1] == '\t');
            continue;
        }
        if (alias_put(o, cap, w, (int)(s - w))) return -1;
        cmdpos = 0;
    }
    return 0;
}

/* ------------------------------------------------------------ line editor */
static void out(const char* s) { write(1, s, strlen(s)); }

static char g_prompt[400]; /* kept to be drawn again after a listing or a search */
static int g_pw;           /* its width on the screen */

static char g_ob[2048];    /* screen output, written in one go per key */
static int g_obn;
static void ob_flush(void) { if (g_obn) write(1, g_ob, g_obn); g_obn = 0; }
static void ob_put(char c) { if (g_obn == (int)sizeof g_ob) ob_flush(); g_ob[g_obn++] = c; }
static void ob_mem(const char* s, int n) { while (n-- > 0) ob_put(*s++); }
static void ob_str(const char* s) { ob_mem(s, (int)strlen(s)); }

static void prompt(void) {
    static char user[32];
    static int root;
    if (!user[0]) { /* looked up once: user@mos:cwd$ (# for root) */
        uid_t uid = geteuid();
        struct passwd* pw = getpwuid(uid);
        if (pw) snprintf(user, sizeof user, "%s", pw->pw_name);
        else snprintf(user, sizeof user, "%u", (unsigned)uid);
        root = uid == 0;
    }
    char cwd[256];
    if (!getcwd(cwd, sizeof cwd)) strcpy(cwd, "?");
    snprintf(g_prompt, sizeof g_prompt, "\033[92m%s@mos\033[0m:\033[94m%s\033[0m%c ", user, cwd, root ? '#' : '$');
    g_pw = 0;
    for (const char* s = g_prompt; *s; s++) { /* the width leaves out ESC [ ... m */
        if (*s == 27) { while (*s && *s != 'm') s++; if (!*s) break; continue; }
        g_pw++;
    }
    fputs(g_prompt, stdout);
    fflush(stdout);
}

/* The line being edited. Screen positions count from the prompt's first column: position i is
 * row i / cols, column i % cols, so a line longer than the screen wraps onto more rows. */
typedef struct {
    char* buf;
    int cap, len, pos; /* bytes in buf; the cursor is before buf[pos] */
    int cols;
    int cur;           /* the cursor's screen position */
    int shown;         /* screen positions drawn so far (cleared when the line shrinks) */
    int wrap;          /* the last write ended at the end of a row */
} ed_t;

static char g_kill[MAX_LINE]; /* ^K ^U ^W put text here, ^Y brings it back */

/* A write that ends at the end of a row leaves some terminals at the start of the next row and
 * others (which wrap only at the next character) still on it. Before the cursor moves, put it at
 * the start of the next row on both; writing more text settles it too. */
static void ed_settle(ed_t* e) {
    if (e->wrap) ob_str(" \r");
    e->wrap = 0;
}

static void ed_write(ed_t* e, const char* s, int n) {
    if (n <= 0) return;
    ob_mem(s, n);
    e->cur += n;
    e->wrap = e->cur % e->cols == 0;
}

static void ed_moveto(ed_t* e, int to) {
    char s[16];
    if (to == e->cur) return;
    ed_settle(e);
    int r0 = e->cur / e->cols, c0 = e->cur % e->cols, r1 = to / e->cols, c1 = to % e->cols;
    if (r1 != r0) {
        snprintf(s, sizeof s, "\033[%d%c", r1 < r0 ? r0 - r1 : r1 - r0, r1 < r0 ? 'A' : 'B');
        ob_str(s);
    }
    if (c1 < c0 && c0 - c1 <= 4) while (c0-- > c1) ob_put('\b');
    else if (c1 < c0) { snprintf(s, sizeof s, "\033[%dD", c0 - c1); ob_str(s); }
    else if (c1 > c0) { snprintf(s, sizeof s, "\033[%dC", c1 - c0); ob_str(s); }
    e->cur = to;
}

/* Draw buf from index k to the end, clear what was drawn past it, put the cursor back. */
static void ed_refresh(ed_t* e, int k) {
    ed_moveto(e, g_pw + k);
    ed_write(e, e->buf + k, e->len - k);
    int pad = e->shown - e->cur;
    if (pad > 0) {
        static const char sp[] = "                                ";
        while (pad > 0) { int n = pad < 32 ? pad : 32; ed_write(e, sp, n); pad -= n; }
    }
    e->shown = g_pw + e->len;
    ed_moveto(e, g_pw + e->pos);
}

/* The prompt and line drawn again from a fresh row (after a listing or ^L). */
static void ed_redraw(ed_t* e) {
    ob_str(g_prompt);
    e->cur = g_pw;
    e->wrap = g_pw && g_pw % e->cols == 0;
    e->shown = 0;
    ed_refresh(e, 0);
}

static void ed_set(ed_t* e, const char* s) {
    int n = (int)strlen(s);
    if (n > e->cap - 1) n = e->cap - 1;
    memcpy(e->buf, s, n);
    e->buf[n] = 0;
    e->len = e->pos = n;
    ed_refresh(e, 0);
}

static void ed_insert(ed_t* e, const char* s, int n) {
    if (e->len + n > e->cap - 1) n = e->cap - 1 - e->len;
    if (n <= 0) return;
    memmove(e->buf + e->pos + n, e->buf + e->pos, e->len - e->pos);
    memcpy(e->buf + e->pos, s, n);
    e->len += n;
    e->pos += n;
    e->buf[e->len] = 0;
    if (e->pos == e->len) { ed_write(e, s, n); if (e->cur > e->shown) e->shown = e->cur; }
    else ed_refresh(e, e->pos - n);
}

/* Delete [from, to); keep it for ^Y if asked. */
static void ed_delete(ed_t* e, int from, int to, int keep) {
    if (from < 0) from = 0;
    if (to > e->len) to = e->len;
    if (from >= to) return;
    if (keep) { memcpy(g_kill, e->buf + from, to - from); g_kill[to - from] = 0; }
    memmove(e->buf + from, e->buf + to, e->len - to);
    e->len -= to - from;
    e->buf[e->len] = 0;
    e->pos = from;
    ed_refresh(e, from);
}

static int is_blank(char c) { return c == ' ' || c == '\t'; }
static int word_left(ed_t* e) { int i = e->pos; while (i && is_blank(e->buf[i - 1])) i--; while (i && !is_blank(e->buf[i - 1])) i--; return i; }
static int alnum_left(ed_t* e) { int i = e->pos; while (i && !isalnum((unsigned char)e->buf[i - 1])) i--; while (i && isalnum((unsigned char)e->buf[i - 1])) i--; return i; }
static int alnum_right(ed_t* e) { int i = e->pos; while (i < e->len && !isalnum((unsigned char)e->buf[i])) i++; while (i < e->len && isalnum((unsigned char)e->buf[i])) i++; return i; }

static int read_key(unsigned char* c) { return read(0, c, 1) == 1; }

/* ^R: search the history backwards for lines containing what is typed. Returns the key that
 * ended the search, to be handled as usual (Enter runs the line found), or -1 (^G ^C: the
 * line is as before). */
static int ed_search(ed_t* e) {
    char q[65], saved[MAX_LINE];
    int qn = 0, at = g_hist_n, failed = 0;
    snprintf(saved, sizeof saved, "%s", e->buf);
    for (;;) {
        const char* m = at < g_hist_n ? g_hist[at] : "";
        char line[MAX_LINE + 100];
        int n = snprintf(line, sizeof line, "(%sreverse-i-search)`%.*s': %s", failed ? "failed " : "", qn, q, m);
        if (n >= (int)sizeof line) n = sizeof line - 1;
        ed_moveto(e, 0);
        ed_write(e, line, n);
        int pad = e->shown - e->cur;
        while (pad-- > 0) ed_write(e, " ", 1);
        e->shown = e->cur > n ? e->cur : n;
        ed_moveto(e, n);
        ob_flush();
        unsigned char c;
        if (!read_key(&c)) c = 7;
        int from = -1; /* where to search from (inclusive), going back */
        if (c == 18) from = at - 1;                             /* ^R: the next older match */
        else if ((c == 127 || c == 8) && qn) qn--, from = g_hist_n - 1;
        else if (c >= 32 && c < 127 && qn < (int)sizeof q - 1) q[qn++] = (char)c, from = at < g_hist_n ? at : g_hist_n - 1;
        else if (c == 127 || c == 8) continue;
        else { /* done: the match (or, cancelled, the line as it was) is the line again */
            int cancel = c == 7 || c == 3;
            const char* text = cancel || at >= g_hist_n || !qn ? saved : g_hist[at];
            int len = (int)strlen(text);
            memcpy(e->buf, text, len + 1);
            e->len = e->pos = len;
            ed_moveto(e, 0);
            ob_str(g_prompt);
            e->cur = g_pw;
            e->wrap = g_pw && g_pw % e->cols == 0;
            ed_refresh(e, 0);
            return cancel ? -1 : c;
        }
        q[qn] = 0;
        if (!qn) { at = g_hist_n; failed = 0; continue; }
        int i;
        for (i = from; i >= 0; i--)
            if (strstr(g_hist[i], q)) break;
        failed = i < 0;
        if (!failed) at = i;
    }
}

/* ---- Tab completion */
typedef struct { char** v; int n, cap; } names_t;

static void names_add(names_t* l, const char* s, const char* suffix) {
    for (int i = 0; i < l->n; i++) {
        size_t sl = strlen(s);
        if (!strncmp(l->v[i], s, sl) && !strcmp(l->v[i] + sl, suffix)) return;
    }
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 32;
        char** v = realloc(l->v, sizeof(char*) * cap);
        if (!v) return;
        l->v = v;
        l->cap = cap;
    }
    size_t a = strlen(s), b = strlen(suffix);
    char* m = malloc(a + b + 1);
    if (!m) return;
    memcpy(m, s, a);
    memcpy(m + a, suffix, b + 1);
    l->v[l->n++] = m;
}

static void names_free(names_t* l) {
    for (int i = 0; i < l->n; i++) free(l->v[i]);
    free(l->v);
}

static int names_cmp(const void* a, const void* b) { return strcmp(*(char* const*)a, *(char* const*)b); }

static const char* const k_builtins[] = {
    "alias", "bg", "cd", "clear", "exit", "export", "false", "fg", "help", "history", "jobs",
    "pwd", "run", "set", "shift", "source", "true", "unalias", "unset", "wait", 0};

/* Entries of dir that start with base; directories get a '/'. Hidden ones only if asked. */
static void comp_dir(names_t* l, const char* dir, const char* base, int programs) {
    DIR* d = opendir(*dir ? dir : ".");
    if (!d) return;
    size_t bl = strlen(base);
    struct dirent* de;
    while ((de = readdir(d))) {
        const char* n = de->d_name;
        if (strncmp(n, base, bl)) continue;
        if (n[0] == '.' && (base[0] != '.' || !strcmp(n, ".") || !strcmp(n, ".."))) continue;
        int isdir = de->d_type == DT_DIR;
        if (de->d_type == 0) { /* not known: ask */
            char p[512];
            struct stat st;
            snprintf(p, sizeof p, "%s%s", *dir ? dir : "./", n);
            isdir = stat(p, &st) == 0 && S_ISDIR(st.st_mode);
        }
        if (programs && isdir) continue;
        names_add(l, n, isdir ? "/" : "");
    }
    closedir(d);
}

/* Quote what is inserted so that it reads back as the same word. */
static int comp_quote(const char* s, char* o, int cap, char q) {
    int n = 0;
    for (; *s && n < cap - 2; s++) {
        if ((!q && strchr(" \t\\'\"$&|;()<>*?[]#!`", *s)) || (q == '"' && strchr("\"\\$`", *s))) o[n++] = '\\';
        o[n++] = *s;
    }
    o[n] = 0;
    return n;
}

static void comp_list(ed_t* e, names_t* l) {
    ed_moveto(e, g_pw + e->len);
    ed_settle(e);
    ob_str("\n");
    if (l->n > 100) {
        char s[64];
        snprintf(s, sizeof s, "Display all %d possibilities? (y or n)", l->n);
        ob_str(s);
        ob_flush();
        unsigned char c = 'n';
        read_key(&c);
        ob_str("\n");
        if (c != 'y' && c != 'Y') { ed_redraw(e); return; }
    }
    int w = 0;
    for (int i = 0; i < l->n; i++) if ((int)strlen(l->v[i]) > w) w = (int)strlen(l->v[i]);
    w += 2;
    int per = e->cols / w;
    if (per < 1) per = 1;
    int rows = (l->n + per - 1) / per;
    for (int r = 0; r < rows; r++) {
        for (int c = 0; c < per; c++) {
            int i = c * rows + r;
            if (i >= l->n) break;
            ob_str(l->v[i]);
            if (c < per - 1 && i + rows < l->n)
                for (int k = (int)strlen(l->v[i]); k < w; k++) ob_put(' ');
        }
        ob_str("\n");
    }
    ed_redraw(e);
}

/* Complete the word before the cursor: a command name in command position, $NAME, or a file
 * name. A second Tab in a row lists the choices. */
static void ed_complete(ed_t* e, int again) {
    int start = e->pos, cmdpos = 1, inword = 0;
    char q = 0;
    for (int i = 0; i < e->pos; i++) { /* find the word and its quoting */
        char c = e->buf[i];
        if (q) {
            if (c == q) q = 0;
            else if (c == '\\' && q == '"') i++;
            continue;
        }
        if (is_blank(c) || strchr(";&|()<>", c)) {
            if (inword) cmdpos = 0;
            if (strchr(";&|(", c)) cmdpos = 1;
            inword = 0;
            continue;
        }
        if (!inword) inword = 1, start = i;
        if (c == '\'' || c == '"') q = c;
        else if (c == '\\') i++;
    }
    char word[MAX_LINE]; /* the word as it reads, quotes taken out */
    int wn = 0, dollar = 0;
    {
        char wq = 0;
        for (int i = start; i < e->pos && wn < (int)sizeof word - 1; i++) {
            char c = e->buf[i];
            if (wq) { if (c == wq) wq = 0; else if (c == '\\' && wq == '"' && i + 1 < e->pos) word[wn++] = e->buf[++i]; else word[wn++] = c; continue; }
            if (c == '\'' || c == '"') { wq = c; continue; }
            if (c == '\\' && i + 1 < e->pos) { word[wn++] = e->buf[++i]; continue; }
            word[wn++] = c;
        }
        word[wn] = 0;
    }
    names_t l = {0, 0, 0};
    const char* base = word; /* the part the choices start with */
    char* slash = strrchr(word, '/');
    if (q != '\'' && word[0] == '$' && !strpbrk(word + 1, "/{(")) {
        base = word + 1;
        dollar = 1;
        size_t bl = strlen(base);
        for (char** v = environ; v && *v; v++) {
            const char* eq = strchr(*v, '=');
            if (!eq || (size_t)(eq - *v) < bl || strncmp(*v, base, bl)) continue;
            char n[128];
            snprintf(n, sizeof n, "%.*s", (int)(eq - *v), *v);
            names_add(&l, n, "");
        }
    } else if (cmdpos && !slash) {
        size_t bl = strlen(word);
        for (int i = 0; k_builtins[i]; i++)
            if (!strncmp(k_builtins[i], word, bl)) names_add(&l, k_builtins[i], "");
        for (int i = 0; i < g_nalias; i++)
            if (!strncmp(g_alias[i].name, word, bl)) names_add(&l, g_alias[i].name, "");
        const char* path = getenv("PATH");
        char pb[512];
        snprintf(pb, sizeof pb, "%s", path ? path : "/bin");
        char* save;
        for (char* d = strtok_r(pb, ":", &save); d; d = strtok_r(0, ":", &save)) {
            char dir[300];
            snprintf(dir, sizeof dir, "%s/", d);
            comp_dir(&l, dir, word, 1);
        }
        if (bl && word[0] == '.') comp_dir(&l, "", word, 0); /* ./ and ../ */
    } else {
        char dir[MAX_LINE] = "";
        if (slash) {
            base = slash + 1;
            const char* home = getenv("HOME");
            if (word[0] == '~' && word[1] == '/' && home) snprintf(dir, sizeof dir, "%s%.*s", home, (int)(slash - word), word + 1);
            else snprintf(dir, sizeof dir, "%.*s", (int)(slash - word + 1), word);
            if (dir[strlen(dir) - 1] != '/') strcat(dir, "/");
        }
        comp_dir(&l, dir, base, 0);
    }
    if (!l.n) { ob_put('\a'); names_free(&l); return; }
    qsort(l.v, l.n, sizeof(char*), names_cmp);
    size_t common = strlen(l.v[0]); /* the longest prefix they all share */
    for (int i = 1; i < l.n; i++) {
        size_t k = 0;
        while (k < common && l.v[i][k] == l.v[0][k]) k++;
        common = k;
    }
    size_t bl = strlen(base);
    if (common > bl || l.n == 1) {
        char add[MAX_LINE], quoted[2 * MAX_LINE + 4];
        snprintf(add, sizeof add, "%.*s", (int)(common - bl), l.v[0] + bl);
        int n = dollar ? (int)strlen(strcpy(quoted, add)) : comp_quote(add, quoted, sizeof quoted - 2, q);
        if (l.n == 1 && (common == 0 || l.v[0][common - 1] != '/')) { /* finished: end the word */
            if (q) quoted[n++] = q;
            if (e->pos == e->len || !is_blank(e->buf[e->pos])) quoted[n++] = ' ';
            quoted[n] = 0;
        }
        ed_insert(e, quoted, n);
    } else if (again) comp_list(e, &l);
    else ob_put('\a');
    names_free(&l);
}

/* Returns the length, or -1 at the end of input. Interactive input is edited on the screen:
 * see "Line editing" in sh(1) for the keys. */
static int read_line(char* buf, int cap) {
    if (!g_interactive) {
        if (!fgets(buf, cap, stdin)) return -1;
        int n = (int)strlen(buf);
        while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
        return n;
    }
    struct winsize ws;
    ed_t e = {buf, cap, 0, 0, 80, g_pw, g_pw, 0};
    if (ioctl(0, TIOCGWINSZ, &ws) == 0 && ws.ws_col >= 10) e.cols = ws.ws_col;
    e.wrap = g_pw && g_pw % e.cols == 0;
    buf[0] = 0;
    mos_ioctl(0, MOS_TTY_SET_RAW, 1);
    int hpos = g_hist_n, last_tab = 0, pending = -1, result = 0;
    char* draft = 0; /* the line being typed, while browsing history */
    for (;;) {
        ob_flush();
        unsigned char c;
        if (pending >= 0) c = (unsigned char)pending, pending = -1;
        else if (!read_key(&c)) { result = -1; break; }
        int tab = c == '\t';
        int key = c; /* control keys, or the keys below from escape sequences */
        enum { K_UP = 0x100, K_DOWN, K_RIGHT, K_LEFT, K_HOME, K_END, K_DEL, K_WLEFT, K_WRIGHT, K_WDEL };
        if (c == 27) {
            unsigned char s;
            if (!read_key(&s)) continue;
            if (s == 'b' || s == 'B') key = K_WLEFT;
            else if (s == 'f' || s == 'F') key = K_WRIGHT;
            else if (s == 'd' || s == 'D') key = K_WDEL;
            else if (s == 127 || s == 8) key = 23;
            else if (s == '[' || s == 'O') {
                int num = 0, mod = 0;
                unsigned char t = 0;
                while (read_key(&t) && ((t >= '0' && t <= '9') || t == ';')) {
                    if (t == ';') mod = 1;
                    else if (!mod) num = num * 10 + (t - '0');
                }
                switch (t) {
                case 'A': key = K_UP; break;
                case 'B': key = K_DOWN; break;
                case 'C': key = mod ? K_WRIGHT : K_RIGHT; break;
                case 'D': key = mod ? K_WLEFT : K_LEFT; break;
                case 'H': key = K_HOME; break;
                case 'F': key = K_END; break;
                case '~': key = num == 1 || num == 7 ? K_HOME : num == 4 || num == 8 ? K_END : num == 3 ? K_DEL : 0; break;
                default: key = 0;
                }
            } else key = 0;
        }
        switch (key) {
        case '\r': case '\n':
            ed_moveto(&e, g_pw + e.len);
            ed_settle(&e);
            ob_str("\n");
            goto done;
        case 3: /* ^C: a fresh line */
            ed_moveto(&e, g_pw + e.len);
            ed_settle(&e);
            ob_str("^C\n");
            e.len = 0;
            goto done;
        case 4: /* ^D: delete, or the end of input on an empty line */
            if (e.len) { ed_delete(&e, e.pos, e.pos + 1, 0); break; }
            g_eof_typed = 1;
            ob_str("\n");
            result = -1;
            goto done;
        case K_DEL: ed_delete(&e, e.pos, e.pos + 1, 0); break;
        case 127: case 8: /* backspace */
            if (!e.pos) break;
            if (e.pos == e.len && e.cur % e.cols) { /* the usual case: no redraw */
                e.len = --e.pos;
                buf[e.len] = 0;
                ob_str("\b \b");
                e.cur--;
                e.shown = e.cur;
                break;
            }
            ed_delete(&e, e.pos - 1, e.pos, 0);
            break;
        case 1: case K_HOME: e.pos = 0; ed_moveto(&e, g_pw); break;
        case 5: case K_END: e.pos = e.len; ed_moveto(&e, g_pw + e.len); break;
        case 2: case K_LEFT: if (e.pos) e.pos--, ed_moveto(&e, g_pw + e.pos); break;
        case 6: case K_RIGHT: if (e.pos < e.len) e.pos++, ed_moveto(&e, g_pw + e.pos); break;
        case K_WLEFT: e.pos = alnum_left(&e); ed_moveto(&e, g_pw + e.pos); break;
        case K_WRIGHT: e.pos = alnum_right(&e); ed_moveto(&e, g_pw + e.pos); break;
        case K_WDEL: ed_delete(&e, e.pos, alnum_right(&e), 1); break;
        case 11: ed_delete(&e, e.pos, e.len, 1); break; /* ^K */
        case 21: ed_delete(&e, 0, e.pos, 1); break;     /* ^U */
        case 23: ed_delete(&e, word_left(&e), e.pos, 1); break; /* ^W */
        case 25: ed_insert(&e, g_kill, (int)strlen(g_kill)); break; /* ^Y */
        case 20: /* ^T: swap the two characters before the cursor */
            if (e.pos && e.len > 1) {
                int i = e.pos == e.len ? e.pos - 1 : e.pos;
                char t = buf[i]; buf[i] = buf[i - 1]; buf[i - 1] = t;
                e.pos = i + 1;
                ed_refresh(&e, i - 1);
            }
            break;
        case 12: /* ^L */
            ob_str("\033[2J\033[H");
            ed_redraw(&e);
            break;
        case 16: case K_UP: case 14: case K_DOWN: { /* history */
            int up = key == 16 || key == K_UP;
            if (up ? hpos == 0 : hpos >= g_hist_n) break;
            if (hpos == g_hist_n) { free(draft); draft = strdup(buf); }
            hpos += up ? -1 : 1;
            ed_set(&e, hpos < g_hist_n ? g_hist[hpos] : draft ? draft : "");
            break;
        }
        case 18: /* ^R */
            pending = ed_search(&e);
            hpos = g_hist_n;
            break;
        case '\t':
            ed_complete(&e, last_tab);
            break;
        default:
            if (key >= 32 && key < 256 && key != 127) {
                char ch = (char)key;
                ed_insert(&e, &ch, 1);
            }
        }
        last_tab = tab;
    }
done:
    ob_flush();
    free(draft);
    mos_ioctl(0, MOS_TTY_SET_RAW, 0);
    if (result < 0) return -1;
    buf[e.len] = 0;
    return e.len;
}

/* ------------------------------------------------------------ parsing */
typedef struct {
    char* argv[MAX_ARGS];
    int argc;
    char* in;
    char* out;
    int append;
} cmd_t;

typedef struct {
    cmd_t cmds[MAX_CMDS];
    int n;
    int background;
    int next_op;      /* how the pipeline after this one runs: OP_SEQ, OP_AND (&&) or OP_OR (||) */
    const char* text; /* source, for the job list */
    int text_len;
} pipeline_t;

enum { OP_SEQ, OP_AND, OP_OR };

static char g_store[MAX_LINE * 32];
static size_t g_store_pos;
static char g_pat[MAX_LINE * 2]; /* the current word as a glob pattern, quoted characters escaped */
static size_t g_pat_pos;
static int g_glob;      /* the current word has an unquoted * ? or [ */
static int g_noexec;    /* parsing a pipeline that will not run: no command substitution */
static int g_parse_err; /* e.g. an unclosed $( */

static char* store_begin(void) { return g_store + g_store_pos; }
static void pat_char(char c) {
    if (g_pat_pos < sizeof g_pat - 1) g_pat[g_pat_pos++] = c;
}
/* A character that came from quotes, an escape or an expansion: never a wildcard. */
static void store_char(char c) {
    if (g_store_pos < sizeof g_store - 1) g_store[g_store_pos++] = c;
    if (c == '*' || c == '?' || c == '[' || c == '\\') pat_char('\\');
    pat_char(c);
}
/* An unquoted character typed on the line: * ? [ are wildcards. */
static void store_glob(char c) {
    if (g_store_pos < sizeof g_store - 1) g_store[g_store_pos++] = c;
    if (c == '*' || c == '?' || c == '[') g_glob = 1;
    pat_char(c);
}

static void store_str(const char* v) {
    while (v && *v) store_char(*v++);
}

static void expand_var(const char** p) {
    const char* s = *p + 1;
    char name[64];
    int n = 0;
    if (*s == '?' || *s == '#') {
        char tmp[16];
        snprintf(tmp, sizeof tmp, "%d", *s == '?' ? g_status : g_nargs - 1);
        store_str(tmp);
        *p = s + 1;
        return;
    }
    if (*s == '*' || *s == '@') { /* the arguments joined by spaces (unquoted $@ and "$@": parse()) */
        for (int i = 1; i < g_nargs; i++) {
            if (i > 1) store_char(' ');
            store_str(g_args[i]);
        }
        *p = s + 1;
        return;
    }
    int brace = *s == '{';
    if (brace) s++;
    if (isdigit((unsigned char)*s)) { /* $0 ... $9, ${10} ... */
        int k = 0;
        if (brace) while (isdigit((unsigned char)*s)) k = k * 10 + (*s++ - '0');
        else k = *s++ - '0';
        if (brace && *s == '}') s++;
        if (k < g_nargs) store_str(g_args[k]);
        *p = s;
        return;
    }
    while ((isalnum((unsigned char)*s) || *s == '_') && n < 63) name[n++] = *s++;
    name[n] = 0;
    if (brace && *s == '}') s++;
    if (n == 0) { store_char('$'); *p = *p + 1; return; }
    const char* v = getenv(name);
    if (v) while (*v) store_char(*v++);
    *p = s;
}

/* p points just after "$(": returns the matching ')', skipping quotes and nested
 * parentheses, or 0 if there is none. */
static const char* subst_end(const char* p) {
    int depth = 1;
    for (; *p; p++) {
        if (*p == '\\' && p[1]) p++;
        else if (*p == '\'') { while (p[1] && p[1] != '\'') p++; if (p[1]) p++; }
        else if (*p == '"') {
            while (p[1] && p[1] != '"') { if (p[1] == '\\' && p[2]) p++; p++; }
            if (p[1]) p++;
        }
        else if (*p == '(') depth++;
        else if (*p == ')' && --depth == 0) return p;
    }
    return 0;
}

/* Runs a command line in a child shell and returns its standard output, without trailing
 * newlines (malloc'd; "" on failure). $? becomes its exit status. */
static char* subst_run(const char* cmd, size_t n) {
    char* text = strndup(cmd, n);
    char* out = malloc(1);
    size_t len = 0;
    if (!text || !out) { free(text); free(out); return strdup(""); }
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC)) { free(text); out[0] = 0; return out; }
    char* argv[] = {"sh", "-c", text, 0};
    int fds[3] = {0, pfd[1], 2};
    fflush(stdout);
    pid_t pid = mos_spawn_group("/bin/sh", argv, environ, fds, MOS_SPAWN_INHERIT, 0);
    close(pfd[1]);
    if (pid > 0) {
        char buf[512];
        ssize_t r;
        while ((r = read(pfd[0], buf, sizeof buf)) > 0) {
            if (len + r > MAX_LINE * 16) continue; /* keep reading so the child can finish */
            char* o = realloc(out, len + r + 1);
            if (!o) break;
            out = o;
            memcpy(out + len, buf, r);
            len += r;
        }
        int st = 0;
        if (waitpid(pid, &st, 0) > 0) g_status = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
    } else {
        fprintf(stderr, "sh: /bin/sh: %s\n", strerror(errno));
        g_status = 127;
    }
    close(pfd[0]);
    free(text);
    while (len && out[len - 1] == '\n') len--;
    out[len] = 0;
    return out;
}

static void end_word(cmd_t* c, char*** redirect, char* word);

/* Parses one pipeline from *line (stops at ';', '&', '&&', '||' or end; pl->next_op says which).
 * Unquoted words with * ? [ become the matching file names (sorted; the word itself if none
 * match). $(cmd) is replaced by the output of cmd, split into words unless in double quotes.
 * Returns 0 ok, 1 empty, -1 error. */
static int parse(const char** line, pipeline_t* pl) {
    memset(pl, 0, sizeof *pl);
    const char* p = *line;
    pl->text = p;
    cmd_t* c = &pl->cmds[0];
    pl->n = 1;
    char** redirect = 0;
    g_parse_err = 0;
    char* word = 0;
    int have = 0; /* the word exists, even if empty ("") */

    /* Starts a word, and ends one: a redirection target or one or more arguments. */
#define BEGIN_WORD() (word = store_begin(), g_pat_pos = 0, g_glob = 0, have = 0)
#define END_WORD() end_word(c, &redirect, word)

    for (;;) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == ';' || *p == '#') break;
        if ((p[0] == '&' && p[1] == '&') || (p[0] == '|' && p[1] == '|')) {
            pl->next_op = *p == '&' ? OP_AND : OP_OR;
            pl->text_len = (int)(p - *line);
            p += 2;
            break;
        }
        if (*p == '|') {
            if (c->argc == 0 || pl->n == MAX_CMDS) return -1;
            c = &pl->cmds[pl->n++];
            p++;
            continue;
        }
        if (*p == '&') { /* ends the pipeline, like ';' */
            pl->background = 1;
            p++;
            while (*p == ' ' || *p == '\t') p++;
            break;
        }
        if (*p == '<') { redirect = &c->in; p++; continue; }
        if (*p == '>') {
            p++;
            c->append = 0;
            if (*p == '>') { c->append = 1; p++; }
            redirect = &c->out;
            continue;
        }
        BEGIN_WORD();
        while (*p && !strchr(" \t|&;<>", *p)) {
            if (*p == '\'') {
                have = 1;
                p++;
                while (*p && *p != '\'') store_char(*p++);
                if (*p) p++;
            } else if (*p == '"') {
                have = 1;
                p++;
                while (*p && *p != '"') {
                    if (*p == '\\' && p[1]) { p++; store_char(*p++); }
                    else if (*p == '$' && p[1] == '(') {
                        const char* e = subst_end(p + 2);
                        if (!e) { g_parse_err = 1; p += strlen(p); break; }
                        if (!g_noexec) {
                            char* out = subst_run(p + 2, (size_t)(e - p - 2));
                            for (char* o = out; *o; o++) store_char(*o);
                            free(out);
                        }
                        p = e + 1;
                    }
                    else if (*p == '$' && p[1] == '@') { /* "$@": each argument a word of its own */
                        for (int i = 1; i < g_nargs; i++) {
                            if (i > 1) { END_WORD(); BEGIN_WORD(); have = 1; }
                            store_str(g_args[i]);
                        }
                        if (g_nargs == 1 && p[-1] == '"' && p[2] == '"' && word == store_begin()
                            && (!p[3] || p[3] == ' ' || p[3] == '\t' || p[3] == ';' || p[3] == '|' || p[3] == '&'))
                            have = 0; /* "$@" alone without arguments: no word */
                        p += 2;
                    }
                    else if (*p == '$') expand_var(&p);
                    else store_char(*p++);
                }
                if (*p) p++;
            } else if (*p == '\\' && p[1]) {
                have = 1;
                p++;
                store_char(*p++);
            } else if (*p == '$' && p[1] == '(') {
                const char* e = subst_end(p + 2);
                if (!e) { g_parse_err = 1; p += strlen(p); break; }
                if (!g_noexec) { /* unquoted: the output is split at blanks and newlines */
                    char* out = subst_run(p + 2, (size_t)(e - p - 2));
                    for (char* o = out; *o; o++) {
                        if (*o == ' ' || *o == '\t' || *o == '\n') {
                            if (have) { END_WORD(); BEGIN_WORD(); }
                        } else {
                            store_char(*o);
                            have = 1;
                        }
                    }
                    free(out);
                }
                p = e + 1;
            } else if (*p == '$' && (p[1] == '@' || p[1] == '*')) { /* a word per argument */
                for (int i = 1; i < g_nargs; i++) {
                    if (i > 1) { END_WORD(); BEGIN_WORD(); }
                    store_str(g_args[i]);
                    have = 1;
                }
                p += 2;
            } else if (*p == '$') {
                size_t pos = g_store_pos;
                expand_var(&p); /* unquoted and empty: no word */
                if (g_store_pos != pos) have = 1;
            } else if (*p == '~' && word == store_begin() && (p[1] == '/' || !p[1] || p[1] == ' ')) {
                const char* h = getenv("HOME");
                for (h = h ? h : "/"; *h; h++) store_char(*h);
                p++;
                have = 1;
            } else {
                store_glob(*p++);
                have = 1;
            }
        }
        if (have) END_WORD();
    }
#undef BEGIN_WORD
#undef END_WORD
    if (pl->next_op == OP_SEQ) pl->text_len = (int)(p - *line);
    if (*p == ';') p++;
    if (*p == '#') while (*p) p++;
    *line = p;
    if (g_parse_err) return -1;
    if (redirect) return -1;
    if (pl->n == 1 && pl->cmds[0].argc == 0) return 1;
    for (int i = 0; i < pl->n; i++)
        if (pl->cmds[i].argc == 0) return -1;
    return 0;
}

static void add_arg(cmd_t* c, char* a) {
    if (c->argc < MAX_ARGS - 1) c->argv[c->argc++] = a;
    else if (g_parse_err != 2) { fputs("sh: too many arguments\n", stderr); g_parse_err = 2; }
}

/* Ends the word that starts at word: the target of a pending redirection, or arguments
 * (several when it is a pattern that matches several files). */
static void end_word(cmd_t* c, char*** redirect, char* word) {
    store_char(0);
    g_pat[g_pat_pos] = 0;
    if (*redirect) {
        **redirect = word;
        *redirect = 0;
        return;
    }
    if (g_glob && !g_noexec) {
        glob_t g;
        if (glob(g_pat, 0, 0, &g) == 0) {
            for (size_t i = 0; i < g.gl_pathc; i++) {
                char* a = store_begin();
                for (const char* s = g.gl_pathv[i]; *s; s++)
                    if (g_store_pos < sizeof g_store - 1) g_store[g_store_pos++] = *s;
                if (g_store_pos < sizeof g_store - 1) g_store[g_store_pos++] = 0;
                else {
                    if (g_parse_err != 2) fputs("sh: arguments too long\n", stderr);
                    g_parse_err = 2;
                    break;
                }
                add_arg(c, a);
            }
            globfree(&g);
            return;
        }
    }
    add_arg(c, word);
}

/* ------------------------------------------------------------ execution */
static int find_program(const char* name, char* out, size_t n) {
    struct stat st;
    if (strchr(name, '/')) {
        strncpy(out, name, n - 1);
        out[n - 1] = 0;
        return stat(out, &st) == 0 && !S_ISDIR(st.st_mode) ? 0 : -1;
    }
    const char* path = getenv("PATH");
    if (!path) path = "/bin";
    char buf[256];
    strncpy(buf, path, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    char* save;
    for (char* d = strtok_r(buf, ":", &save); d; d = strtok_r(0, ":", &save)) {
        snprintf(out, n, "%s/%s", d, name);
        if (stat(out, &st) == 0 && !S_ISDIR(st.st_mode)) return 0;
    }
    return -1;
}

static int run_script(const char* path);

/* ------------------------------------------------------------ jobs */
#define MAX_JOBS 16
enum { RUNNING, STOPPED, DONE };
typedef struct {
    int used;
    pid_t pgid;                 /* also the pid of its first process */
    pid_t pids[MAX_CMDS];
    int state[MAX_CMDS];
    int n;
    int status;                 /* wait status of the last process, or the stop status */
    int seq;                    /* most recently used job = current job */
    int raw;                    /* terminal mode when it stopped */
    char text[64];
} job_t;
static job_t g_jobs[MAX_JOBS];  /* job N is g_jobs[N-1] */
static int g_job_control, g_seq, g_exit_warned;
static pid_t g_pgid, g_orig_pgid;

/* Take the terminal: own process group in the foreground; stop signals ignored. */
static void job_control_init(void) {
    mos_ioctl(0, MOS_TTY_SET_CTTY, 0); /* only succeeds for a session leader without one */
    if ((g_orig_pgid = tcgetpgrp(0)) < 0) return; /* not our terminal: no job control */
    for (int tries = 0; tcgetpgrp(0) != getpgrp(); tries++) {
        if (tries == 20) return; /* nobody can bring us to the foreground (orphaned group) */
        kill(0, SIGTTIN);        /* started in the background: stop until fg */
    }
    g_orig_pgid = getpgrp();
    signal(SIGINT, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
    signal(SIGTSTP, SIG_IGN);
    signal(SIGTTIN, SIG_IGN);
    signal(SIGTTOU, SIG_IGN);
    setpgid(0, 0);              /* fails for a session leader, which already leads its group */
    g_pgid = getpgrp();
    g_job_control = tcsetpgrp(0, g_pgid) == 0;
}

static int job_state(const job_t* j) { /* running if any process runs, else stopped if any is */
    int st = DONE;
    for (int i = 0; i < j->n; i++) {
        if (j->state[i] == RUNNING) return RUNNING;
        if (j->state[i] == STOPPED) st = STOPPED;
    }
    return st;
}

static job_t* job_new(const pipeline_t* pl) {
    for (int i = 0; i < MAX_JOBS; i++) {
        job_t* j = &g_jobs[i];
        if (j->used) continue;
        memset(j, 0, sizeof *j);
        int n = pl->text_len;
        const char* s = pl->text;
        while (n && (*s == ' ' || *s == '\t')) { s++; n--; }
        while (n && strchr(" \t&", s[n - 1])) n--;
        snprintf(j->text, sizeof j->text, "%.*s", n, s);
        j->used = 1;
        j->seq = ++g_seq;
        return j;
    }
    return 0;
}

static job_t* job_current(void) {
    job_t* best = 0;
    for (int i = 0; i < MAX_JOBS; i++)
        if (g_jobs[i].used && (!best || g_jobs[i].seq > best->seq)) best = &g_jobs[i];
    return best;
}

/* "%N", "%%", "%+" or a missing argument (the current job). */
static job_t* job_arg(const char* who, const char* a) {
    job_t* j = 0;
    if (!a || !strcmp(a, "%") || !strcmp(a, "%%") || !strcmp(a, "%+")) j = job_current();
    else {
        int n = atoi(*a == '%' ? a + 1 : a);
        if (n >= 1 && n <= MAX_JOBS && g_jobs[n - 1].used) j = &g_jobs[n - 1];
    }
    if (!j) fprintf(stderr, "%s: %s: no such job\n", who, a ? a : "current");
    return j;
}

static void job_print(const job_t* j) {
    int st = job_state(j);
    char what[32] = "Running";
    if (st == STOPPED) strcpy(what, "Stopped");
    else if (st == DONE && WIFSIGNALED(j->status)) snprintf(what, sizeof what, "%s", strsignal_name(WTERMSIG(j->status)));
    else if (st == DONE && WEXITSTATUS(j->status)) snprintf(what, sizeof what, "Exit %d", WEXITSTATUS(j->status));
    else if (st == DONE) strcpy(what, "Done");
    printf("[%d]%c %-10s %s\n", (int)(j - g_jobs) + 1, j == job_current() ? '+' : ' ', what, j->text);
}

/* Record a wait status reported for pid. */
static void job_update(pid_t pid, int status) {
    for (int k = 0; k < MAX_JOBS; k++) {
        job_t* j = &g_jobs[k];
        for (int i = 0; j->used && i < j->n; i++) {
            if (j->pids[i] != pid || j->state[i] == DONE) continue;
            j->state[i] = WIFSTOPPED(status) ? STOPPED : WIFCONTINUED(status) ? RUNNING : DONE;
            if (WIFSTOPPED(status) || (i == j->n - 1 && !WIFCONTINUED(status))) j->status = status;
            return;
        }
    }
}

/* Before a prompt: collect state changes; report jobs that finished or stopped. */
static void jobs_notify(void) {
    int before[MAX_JOBS], st;
    pid_t pid;
    for (int i = 0; i < MAX_JOBS; i++) before[i] = job_state(&g_jobs[i]);
    while ((pid = waitpid(-1, &st, WNOHANG | WUNTRACED | WCONTINUED)) > 0) job_update(pid, st);
    for (int i = 0; i < MAX_JOBS; i++) {
        job_t* j = &g_jobs[i];
        if (!j->used) continue;
        int now = job_state(j);
        if (now != before[i] && now != RUNNING) job_print(j);
        if (now == DONE) j->used = 0;
    }
}

/* Wait until a foreground job finishes or stops, then take the terminal back. */
static void job_foreground(job_t* j) {
    int st;
    while (job_state(j) == RUNNING) {
        pid_t pid = waitpid(-j->pgid, &st, WUNTRACED);
        if (pid > 0) job_update(pid, st);
        else if (errno != EINTR) { /* nothing left to wait for */
            for (int i = 0; i < j->n; i++) j->state[i] = DONE;
        }
    }
    tcsetpgrp(0, g_pgid);
    j->raw = mos_ioctl(0, MOS_TTY_GET_RAW, 0) == 1;
    mos_ioctl(0, MOS_TTY_SET_RAW, 0); /* the program may have been killed in raw mode */
    st = j->status;
    if (job_state(j) == STOPPED) {
        g_status = 128 + WSTOPSIG(st);
        j->seq = ++g_seq;
        job_print(j);
        return;
    }
    g_status = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
    if (WIFSIGNALED(st) && WTERMSIG(st) != SIGINT && WTERMSIG(st) != SIGPIPE)
        fprintf(stderr, "%s\n", strsignal_name(WTERMSIG(st)));
    j->used = 0;
}

static void job_continue(job_t* j, int foreground) {
    for (int i = 0; i < j->n; i++)
        if (j->state[i] == STOPPED) j->state[i] = RUNNING;
    j->seq = ++g_seq;
    if (foreground) {
        puts(j->text);
        fflush(stdout);
        if (j->raw) mos_ioctl(0, MOS_TTY_SET_RAW, 1);
        tcsetpgrp(0, j->pgid);
    } else {
        printf("[%d] %s &\n", (int)(j - g_jobs) + 1, j->text);
    }
    kill(-j->pgid, SIGCONT);
    if (foreground) job_foreground(j);
}

static volatile sig_atomic_t g_interrupted;
static void on_interrupt(int sig) { (void)sig; g_interrupted = 1; }

/* jobs fg bg wait, and kill with a %N argument. Returns 1 if handled. */
static int job_builtin(cmd_t* c) {
    const char* n = c->argv[0];
    const char* arg = c->argc > 1 ? c->argv[1] : 0;
    int is_kill = 0;
    if (!strcmp(n, "kill"))
        for (int i = 1; i < c->argc; i++) is_kill |= c->argv[i][0] == '%';
    if (strcmp(n, "jobs") && strcmp(n, "fg") && strcmp(n, "bg") && strcmp(n, "wait") && !is_kill) return 0;
    g_status = 0;
    if (!g_job_control) {
        if (!strcmp(n, "wait") || !strcmp(n, "jobs")) return 1; /* background programs are detached */
        fprintf(stderr, "%s: no job control in this shell\n", n);
        g_status = 1;
        return 1;
    }
    if (!strcmp(n, "jobs")) {
        int st;
        pid_t pid;
        while ((pid = waitpid(-1, &st, WNOHANG | WUNTRACED | WCONTINUED)) > 0) job_update(pid, st);
        for (int i = 0; i < MAX_JOBS; i++) {
            if (!g_jobs[i].used) continue;
            job_print(&g_jobs[i]);
            if (job_state(&g_jobs[i]) == DONE) g_jobs[i].used = 0;
        }
        return 1;
    }
    if (is_kill) {
        int sig = SIGTERM;
        for (int i = 1; i < c->argc; i++) {
            const char* a = c->argv[i];
            if (i == 1 && *a == '-') {
                a++;
                if (!strncmp(a, "SIG", 3)) a += 3;
                sig = isdigit((unsigned char)*a) ? atoi(a) : 0;
                for (int k = 1; k < NSIG && !sig; k++)
                    if (!strcmp(strsignal_name(k) + 3, a)) sig = k;
                if (!sig) { fprintf(stderr, "kill: %s: unknown signal\n", c->argv[i]); g_status = 1; return 1; }
                continue;
            }
            pid_t target = atoi(a);
            job_t* j = 0;
            if (*a == '%') {
                if (!(j = job_arg("kill", a))) { g_status = 1; continue; }
                target = -j->pgid;
            }
            if (kill(target, sig)) { perror("kill"); g_status = 1; }
            else if (j && job_state(j) == STOPPED && (sig == SIGTERM || sig == SIGHUP)) kill(target, SIGCONT);
        }
        return 1;
    }
    if (!strcmp(n, "wait")) { /* for one job, or for all running ones; ^C ends the wait */
        job_t* only = arg ? job_arg("wait", arg) : 0;
        if (arg && !only) { g_status = 127; return 1; }
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_interrupt; /* no SA_RESTART: waitpid returns */
        sigaction(SIGINT, &sa, 0);
        g_interrupted = 0;
        for (int i = 0; i < MAX_JOBS; i++) {
            job_t* j = &g_jobs[i];
            int st;
            if (!j->used || (only && j != only)) continue;
            while (job_state(j) == RUNNING) {
                pid_t pid = waitpid(-j->pgid, &st, WUNTRACED);
                if (pid <= 0) break;
                job_update(pid, st);
            }
            if (g_interrupted) break;
            if (job_state(j) != DONE) continue;
            if (only) g_status = WIFEXITED(j->status) ? WEXITSTATUS(j->status) : 128 + WTERMSIG(j->status);
            j->used = 0;
        }
        signal(SIGINT, SIG_IGN);
        if (g_interrupted) g_status = 128 + SIGINT;
        return 1;
    }
    job_t* j = job_arg(n, arg);
    if (!j) g_status = 1;
    else job_continue(j, n[0] == 'f');
    return 1;
}

static void help(void) {
    puts("MOS shell builtins:\n"
         "  cd [dir]  pwd  true  false  exit [code]  export NAME=VALUE  unset NAME  set  help  clear\n"
         "  run PROG [ARGS]   start a program detached in the background\n"
         "  source FILE       run a script in this shell\n"
         "  history [N|-c]    list (the last N) or clear the history; !! !N !-N !text !$ !* reuse it\n"
         "  alias [NAME[=VALUE]]  unalias NAME|-a\n"
         "Editing: arrows Home End Del, ^A ^E ^B ^F ^K ^U ^W ^Y ^T ^L, ^P ^N history, ^R search, Tab completes\n"
         "  jobs  fg [%N]  bg [%N]  wait [%N]  kill [-SIG] %N   (^Z stops the running program)\n"
         "Syntax: cmd args | cmd > file >> file < file & ; && || 'quotes' \"$VAR\" $(cmd) $? ~ * ? [a-z]\n"
         "Programs in /bin: ls cat cp mv rm mkdir rmdir touch echo ps kill free meminfo cpuinfo uname\n"
         "                  sleep wc grep head env hexdump poweroff (and more: ls /bin)\n"
         "Manual: man PAGE (man sh, man ls, man printf), man -k WORD to search, man -a lists all");
}

/* The first exit with stopped jobs only warns (they are hung up when the shell ends). */
static int exit_blocked(void) {
    int stopped = 0;
    for (int i = 0; i < MAX_JOBS; i++) stopped |= g_jobs[i].used && job_state(&g_jobs[i]) == STOPPED;
    if (!stopped || g_exit_warned || g_subshell) return 0;
    g_exit_warned = 2;
    fputs("There are stopped jobs.\n", stderr);
    return 1;
}

/* Returns 1 if handled as a builtin. */
static int builtin(cmd_t* c) {
    const char* n = c->argv[0];
    if (!strcmp(n, "true") || !strcmp(n, ":")) { g_status = 0; return 1; }
    if (!strcmp(n, "false")) { g_status = 1; return 1; }
    if (!strcmp(n, "cd")) {
        const char* d = c->argc > 1 ? c->argv[1] : getenv("HOME");
        if (!d) d = "/";
        g_status = chdir(d) ? (perror("cd"), 1) : 0;
        if (!g_status) {
            char cwd[256];
            if (getcwd(cwd, sizeof cwd)) setenv("PWD", cwd, 1);
        }
        return 1;
    }
    if (!strcmp(n, "pwd")) {
        char cwd[256];
        puts(getcwd(cwd, sizeof cwd) ? cwd : "?");
        g_status = 0;
        return 1;
    }
    if (!strcmp(n, "exit")) {
        if (exit_blocked()) { g_status = 1; return 1; }
        fflush(stdout);
        if (g_job_control && !g_subshell) tcsetpgrp(0, g_orig_pgid);
        if (!g_subshell) exit(c->argc > 1 ? atoi(c->argv[1]) : g_status);
        g_status = c->argc > 1 ? atoi(c->argv[1]) : g_status;
        return 1;
    }
    if (!strcmp(n, "export")) {
        for (int i = 1; i < c->argc; i++) {
            char* eq = strchr(c->argv[i], '=');
            if (eq) {
                *eq = 0;
                setenv(c->argv[i], eq + 1, 1);
            }
        }
        g_status = 0;
        return 1;
    }
    if (!strcmp(n, "unset")) {
        for (int i = 1; i < c->argc; i++) unsetenv(c->argv[i]);
        return 1;
    }
    if (!strcmp(n, "set") || !strcmp(n, "env")) {
        if (!strcmp(n, "env") && c->argc > 1) return 0;
        for (char** e = environ; e && *e; e++) puts(*e);
        return 1;
    }
    if (!strcmp(n, "help")) { help(); return 1; }
    if (!strcmp(n, "clear")) { out("\033[2J\033[H"); return 1; }
    if (!strcmp(n, "shift")) { /* shift [N]: drop $1 ... $N */
        int k = c->argc > 1 ? atoi(c->argv[1]) : 1;
        if (k < 0 || k > g_nargs - 1) { fputs("sh: shift: count out of range\n", stderr); g_status = 1; return 1; }
        g_args[k] = g_args[0];
        g_args += k;
        g_nargs -= k;
        g_status = 0;
        return 1;
    }
    if (!strcmp(n, "source") || !strcmp(n, ".")) {
        g_status = c->argc > 1 ? run_script(c->argv[1]) : 1;
        return 1;
    }
    if (!strcmp(n, "history")) {
        g_status = 0;
        if (c->argc > 1 && !strcmp(c->argv[1], "-c")) {
            for (int i = 0; i < g_hist_n; i++) free(g_hist[i]);
            g_hist_n = 0;
            g_hist_base = 1;
            hist_save_all();
            return 1;
        }
        int k = c->argc > 1 ? atoi(c->argv[1]) : g_hist_n;
        if (k < 0 || k > g_hist_n) k = g_hist_n;
        for (int i = g_hist_n - k; i < g_hist_n; i++) printf("%5d  %s\n", g_hist_base + i, g_hist[i]);
        return 1;
    }
    if (!strcmp(n, "alias")) { /* alias, alias NAME, alias NAME=VALUE */
        g_status = 0;
        if (c->argc == 1)
            for (int i = 0; i < g_nalias; i++) alias_print(i);
        for (int i = 1; i < c->argc; i++) {
            char* eq = strchr(c->argv[i], '=');
            int k = eq ? -1 : alias_find(c->argv[i], strlen(c->argv[i]));
            if (eq && eq > c->argv[i]) alias_set(c->argv[i], (size_t)(eq - c->argv[i]), eq + 1);
            else if (k >= 0) alias_print(k);
            else { fprintf(stderr, "alias: %s: not found\n", c->argv[i]); g_status = 1; }
        }
        return 1;
    }
    if (!strcmp(n, "unalias")) {
        g_status = 0;
        if (c->argc < 2) { fputs("usage: unalias NAME... | -a\n", stderr); g_status = 2; return 1; }
        for (int i = 1; i < c->argc; i++) {
            int all = !strcmp(c->argv[i], "-a");
            int k = all ? 0 : alias_find(c->argv[i], strlen(c->argv[i]));
            if (k < 0) { fprintf(stderr, "unalias: %s: not found\n", c->argv[i]); g_status = 1; continue; }
            for (int j = k; j < (all ? g_nalias : k + 1); j++) free(g_alias[j].name), free(g_alias[j].value);
            if (all) { g_nalias = 0; continue; }
            memmove(g_alias + k, g_alias + k + 1, sizeof g_alias[0] * (g_nalias - k - 1));
            g_nalias--;
        }
        return 1;
    }
    if (job_builtin(c)) return 1;
    if (!strcmp(n, "run")) {
        if (c->argc < 2) { fputs("usage: run PROG [ARGS]\n", stderr); g_status = 1; return 1; }
        char path[256];
        if (find_program(c->argv[1], path, sizeof path)) {
            fprintf(stderr, "run: %s: not found\n", c->argv[1]);
            g_status = 127;
            return 1;
        }
        pid_t pid = mos_spawn_group(path, c->argv + 1, environ, 0, MOS_SPAWN_DETACH | (g_job_control ? MOS_SPAWN_PGROUP : 0), 0);
        if (pid < 0) perror("run");
        else printf("[started %s, pid %d]\n", c->argv[1], pid);
        g_status = pid < 0;
        return 1;
    }
    return 0;
}

/* Whether builtin() would run c. */
static int is_builtin(const cmd_t* c) {
    static const char* const names[] = {"true", ":", "false", "cd", "pwd", "exit", "export", "unset", "set",
        "help", "clear", "shift", "source", ".", "history", "alias", "unalias", "jobs", "fg", "bg", "wait", "run", 0};
    const char* n = c->argv[0];
    for (int i = 0; names[i]; i++)
        if (!strcmp(n, names[i])) return 1;
    if (!strcmp(n, "env")) return c->argc == 1;
    if (!strcmp(n, "kill"))
        for (int i = 1; i < c->argc; i++)
            if (c->argv[i][0] == '%') return 1;
    return 0;
}

static int open_redir(const cmd_t* c, int fds[2]) {
    fds[0] = fds[1] = -1;
    if (c->in && (fds[0] = open(c->in, O_RDONLY | O_CLOEXEC)) < 0) {
        fprintf(stderr, "sh: %s: %s\n", c->in, strerror(errno));
        return -1;
    }
    if (c->out && (fds[1] = open(c->out, O_WRONLY | O_CREAT | O_CLOEXEC | (c->append ? O_APPEND : O_TRUNC), 0644)) < 0) {
        fprintf(stderr, "sh: %s: %s\n", c->out, strerror(errno));
        if (fds[0] >= 0) close(fds[0]);
        return -1;
    }
    return 0;
}

/* A builtin in this shell, its < and > in place for the time it runs. */
static int run_builtin(cmd_t* c) {
    int fds[2], saved[2] = {-1, -1};
    if (open_redir(c, fds)) return g_status = 1;
    fflush(stdout);
    for (int k = 0; k < 2; k++) {
        if (fds[k] < 0) continue;
        saved[k] = fcntl(k, F_DUPFD_CLOEXEC, 10);
        dup2(fds[k], k);
        close(fds[k]);
    }
    builtin(c);
    fflush(stdout);
    for (int k = 0; k < 2; k++) {
        if (saved[k] < 0) continue;
        dup2(saved[k], k);
        close(saved[k]);
    }
    return g_status;
}

/* A builtin in a pipeline runs in a forked copy of the shell. */
static pid_t fork_builtin(cmd_t* c, const int fds[3], const int* to_close, int ntc, int other, pid_t pgid, int fg) {
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid) return pid;
    g_subshell = 1;
    if (g_job_control) {
        setpgid(0, pgid);
        if (fg) tcsetpgrp(0, pgid ? pgid : getpid());
        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGTSTP, SIG_DFL);
        signal(SIGTTIN, SIG_DFL);
        signal(SIGTTOU, SIG_DFL);
    }
    for (int k = 0; k < 3; k++)
        if (fds[k] != k) dup2(fds[k], k);
    for (int k = 0; k < ntc; k++) close(to_close[k]);
    if (other >= 0) close(other);
    builtin(c);
    fflush(stdout);
    _exit(g_status);
}

static int execute(pipeline_t* pl) {
    if (pl->n == 1 && is_builtin(&pl->cmds[0])) return run_builtin(&pl->cmds[0]);
    pid_t pids[MAX_CMDS];
    int npids = 0;
    int prev_read = -1;
    int failed = 0;
    job_t* job = g_job_control ? job_new(pl) : 0;
    if (g_job_control && !job) { fputs("sh: too many jobs\n", stderr); return g_status = 1; }
    int flags = job ? MOS_SPAWN_PGROUP | (pl->background ? 0 : MOS_SPAWN_FOREGROUND) : pl->background ? MOS_SPAWN_DETACH : 0;
    for (int i = 0; i < pl->n; i++) {
        cmd_t* c = &pl->cmds[i];
        int fds[3] = {0, 1, 2};
        int to_close[4], ntc = 0;
        int pipefd[2] = {-1, -1};
        if (prev_read >= 0) { fds[0] = prev_read; to_close[ntc++] = prev_read; }
        if (i < pl->n - 1) {
            if (pipe2(pipefd, O_CLOEXEC)) { perror("pipe"); failed = 1; break; }
            fds[1] = pipefd[1];
            to_close[ntc++] = pipefd[1];
        }
        if (c->in) {
            int fd = open(c->in, O_RDONLY | O_CLOEXEC);
            if (fd < 0) { fprintf(stderr, "sh: %s: %s\n", c->in, strerror(errno)); failed = 1; }
            else { fds[0] = fd; to_close[ntc++] = fd; }
        }
        if (c->out) {
            int fd = open(c->out, O_WRONLY | O_CREAT | O_CLOEXEC | (c->append ? O_APPEND : O_TRUNC), 0644);
            if (fd < 0) { fprintf(stderr, "sh: %s: %s\n", c->out, strerror(errno)); failed = 1; }
            else { fds[1] = fd; to_close[ntc++] = fd; }
        }
        char path[256];
        int bi = !failed && is_builtin(c);
        if (bi) {
            c->argv[c->argc] = 0;
            pid_t pid = fork_builtin(c, fds, to_close, ntc, pipefd[0], job ? job->pgid : 0, job && !pl->background);
            if (pid < 0) { perror("sh: fork"); failed = 1; }
            else {
                pids[npids++] = pid;
                if (job) {
                    if (!job->pgid) job->pgid = pid;
                    setpgid(pid, job->pgid);
                    if (!pl->background) tcsetpgrp(0, job->pgid);
                    job->pids[job->n++] = pid;
                }
            }
        }
        if (!bi && !failed && find_program(c->argv[0], path, sizeof path)) {
            fprintf(stderr, "sh: %s: command not found\n", c->argv[0]);
            g_status = 127;
            failed = 1;
        }
        if (!bi && !failed) {
            c->argv[c->argc] = 0;
            fflush(stdout);
            pid_t pid = mos_spawn_group(path, c->argv, environ, fds, flags | MOS_SPAWN_INHERIT, job ? job->pgid : 0);
            if (pid < 0) {
                fprintf(stderr, "sh: %s: %s\n", c->argv[0], strerror(errno));
                failed = 1;
            } else {
                pids[npids++] = pid;
                if (job) {
                    if (!job->pgid) job->pgid = pid;
                    job->pids[job->n++] = pid;
                }
            }
        }
        for (int k = 0; k < ntc; k++) close(to_close[k]);
        prev_read = pipefd[0];
        if (failed) break;
    }
    if (prev_read >= 0) close(prev_read);
    if (job && !npids) job->used = 0;
    if (pl->background) {
        if (job && npids) printf("[%d] %d\n", (int)(job - g_jobs) + 1, pids[npids - 1]);
        else for (int i = 0; i < npids; i++) printf("[%d]\n", pids[i]);
        return failed ? g_status : (g_status = 0);
    }
    if (job) {
        int before = g_status;
        if (npids) job_foreground(job);
        if (failed) g_status = before; /* e.g. 127: a later command was not found */
    } else {
        for (int i = 0; i < npids; i++) {
            int st = 0;
            if (waitpid(pids[i], &st, 0) > 0 && i == npids - 1) {
                g_status = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
                if (WIFSIGNALED(st) && WTERMSIG(st) != SIGINT && WTERMSIG(st) != SIGPIPE)
                    fprintf(stderr, "%s\n", strsignal_name(WTERMSIG(st)));
            }
        }
    }
    if (failed && g_status == 0) g_status = 1;
    return g_status;
}

/* A line is a sequence of and-or lists separated by ; or &. In an and-or list
 * (a && b || c), each pipeline runs only if the one before it succeeded (&&) or failed (||);
 * a skipped pipeline leaves $? as it was, so the next operator tests the last one that ran. */
static int run_line(const char* line) {
    char expanded[2 * MAX_LINE];
    if (g_nalias) {
        g_alias_len = 0;
        if (alias_expand(line, expanded, sizeof expanded, 0)) {
            fputs("sh: line too long after aliases\n", stderr);
            return g_status = 2;
        }
        expanded[g_alias_len] = 0;
        line = expanded;
    }
    const char* p = line;
    int op = OP_SEQ; /* the operator before the next pipeline */
    while (*p || op != OP_SEQ) {
        pipeline_t pl;
        g_store_pos = 0;
        int run = op == OP_SEQ || (op == OP_AND ? g_status == 0 : g_status != 0);
        g_noexec = !run; /* a skipped pipeline runs no $(...) either */
        int r = parse(&p, &pl);
        g_noexec = 0;
        if (r < 0 || (r == 1 && (op != OP_SEQ || pl.next_op != OP_SEQ))) {
            if (!(r < 0 && g_parse_err == 2)) fputs("sh: syntax error\n", stderr);
            g_status = 2;
            return 2;
        }
        if (r == 0 && run) execute(&pl);
        op = pl.next_op;
    }
    return g_status;
}

static int run_script(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) { fprintf(stderr, "sh: %s: %s\n", path, strerror(errno)); return 127; }
    fcntl(fileno(f), F_SETFD, FD_CLOEXEC);
    char line[MAX_LINE];
    while (fgets(line, sizeof line, f)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        run_line(line);
    }
    fclose(f);
    return g_status;
}

int main(int argc, char** argv) {
    if (!getenv("PATH")) setenv("PATH", "/bin", 1);
    g_args = g_arg0;
    if (argc > 2 && !strcmp(argv[1], "-c")) {
        if (argc > 3) g_args = argv + 3, g_nargs = argc - 3;
        return run_line(argv[2]);
    }
    if (argc > 1) {
        g_args = argv + 1, g_nargs = argc - 1;
        return run_script(argv[1]);
    }
    g_interactive = isatty(0);
    if (g_interactive) {
        job_control_init();
        hist_load();
        const char* home = getenv("HOME");
        char rc[300];
        snprintf(rc, sizeof rc, "%s/.shrc", home && strcmp(home, "/") ? home : "");
        if (access(rc, R_OK) == 0) run_script(rc);
    }
    char line[MAX_LINE];
    for (;;) {
        if (g_job_control) jobs_notify();
        if (g_exit_warned) g_exit_warned--; /* the warning holds for the next command only */
        if (g_interactive) prompt();
        int n = read_line(line, sizeof line);
        if (n < 0) {
            if (g_eof_typed && exit_blocked()) { g_eof_typed = 0; continue; }
            break;
        }
        if (g_interactive) {
            char ex[MAX_LINE];
            int r = hist_expand(line, ex, sizeof ex);
            if (r < 0) { g_status = 1; continue; }
            if (r > 0) { strcpy(line, ex); puts(line); fflush(stdout); }
            hist_add(line);
        }
        run_line(line);
    }
    if (g_job_control) tcsetpgrp(0, g_orig_pgid);
    return g_status;
}
