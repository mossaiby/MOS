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
#include <fnmatch.h>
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
static int g_subshell;  /* a forked copy of the shell (a pipeline, $(...), ( list ), ...) */
static int g_line_cancel; /* ^C typed while editing a line */
static int g_job_control;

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
        if (c == '#') { /* a comment, to the end of the line */
            int n = (int)strcspn(s, "\n");
            if (alias_put(o, cap, s, n)) return -1;
            s += n;
            continue;
        }
        if (strchr(";&|()<>\n", c)) {
            if (alias_put(o, cap, s++, 1)) return -1;
            cmdpos = !strchr("<>", c);
            continue;
        }
        const char* w = s;
        int plain = 1;
        while (*s && !strchr(" \t\n;&|()<>", *s)) {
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
        static const char* const before_cmd[] = {"if", "then", "else", "elif", "do", "while", "until", "!", "{", 0};
        int k = 0;
        while (before_cmd[k] && !(strlen(before_cmd[k]) == (size_t)(s - w) && !strncmp(before_cmd[k], w, s - w))) k++;
        cmdpos = cmdpos && before_cmd[k];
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
    "alias", "bg", "break", "cd", "clear", "continue", "eval", "exit", "export", "false", "fg", "help",
    "history", "jobs", "local", "pwd", "read", "return", "run", "set", "shift", "source", "test", "true",
    "unalias", "unset", "wait", 0};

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
            g_line_cancel = 1;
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

/* ------------------------------------------------------------ variables */
/* Variables that are not exported live here; exported ones in the environment. */
typedef struct { char* name; char* value; } var_t;
static var_t* g_vars;
static int g_nvars, g_capvars;

static int is_name(const char* s, size_t n) {
    if (!n || !(isalpha((unsigned char)s[0]) || s[0] == '_')) return 0;
    for (size_t i = 1; i < n; i++)
        if (!(isalnum((unsigned char)s[i]) || s[i] == '_')) return 0;
    return 1;
}
/* NAME= at s: the length of NAME, or 0. */
static size_t assign_len(const char* s) {
    size_t n = 0;
    while (isalnum((unsigned char)s[n]) || s[n] == '_') n++;
    return n && s[n] == '=' && is_name(s, n) ? n : 0;
}
static int var_index(const char* name) {
    for (int i = 0; i < g_nvars; i++)
        if (!strcmp(g_vars[i].name, name)) return i;
    return -1;
}
static const char* var_get(const char* name) {
    int i = var_index(name);
    return i >= 0 ? g_vars[i].value : getenv(name);
}
static void var_drop(int i) {
    free(g_vars[i].name);
    free(g_vars[i].value);
    g_vars[i] = g_vars[--g_nvars];
}
static void var_set(const char* name, const char* value) {
    if (getenv(name)) { setenv(name, value, 1); return; }
    int i = var_index(name);
    char* v = strdup(value);
    if (!v) return;
    if (i >= 0) { free(g_vars[i].value); g_vars[i].value = v; return; }
    if (g_nvars == g_capvars) {
        int cap = g_capvars ? 2 * g_capvars : 32;
        var_t* nv = realloc(g_vars, cap * sizeof *nv);
        if (!nv) { free(v); return; }
        g_vars = nv;
        g_capvars = cap;
    }
    if (!(g_vars[g_nvars].name = strdup(name))) { free(v); return; }
    g_vars[g_nvars++].value = v;
}
static void var_unset(const char* name) {
    int i = var_index(name);
    if (i >= 0) var_drop(i);
    unsetenv(name);
}
/* export NAME[=VALUE]: value 0 exports what NAME holds. */
static void var_export(const char* name, const char* value) {
    int i = var_index(name);
    if (!value && i >= 0) value = g_vars[i].value;
    if (value) setenv(name, value, 1);
    if (i >= 0) var_drop(i);
}

/* Values put back later: local in functions, NAME=VALUE before a builtin. */
typedef struct { char* name; char* value; int env; } saved_t;
static saved_t g_saved[128];
static int g_nsaved;
static void var_save(const char* name) {
    if (g_nsaved == (int)(sizeof g_saved / sizeof g_saved[0])) return;
    const char* v = var_get(name);
    saved_t* s = &g_saved[g_nsaved];
    if (!(s->name = strdup(name))) return;
    s->value = v ? strdup(v) : 0;
    s->env = getenv(name) != 0;
    g_nsaved++;
}
static void var_restore(int mark) {
    while (g_nsaved > mark) {
        saved_t* s = &g_saved[--g_nsaved];
        var_unset(s->name);
        if (s->value) {
            if (s->env) setenv(s->name, s->value, 1);
            else var_set(s->name, s->value);
        }
        free(s->name);
        free(s->value);
    }
}

/* ------------------------------------------------------------ parsing */
typedef struct {
    char* argv[MAX_ARGS];
    int argc;
    char* in;
    char* out;
    int append;
    char* err;        /* 2> FILE */
    int err_append;   /* 2>> */
    int err_to_out;   /* 2>&1: 1 to where > goes, 2 to the standard output as it was (> came later) */
    int out_to_err;   /* >&2: likewise */
    char* assign[16]; /* NAME=VALUE words before the command */
    int nassign;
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
static int g_parse_err; /* 1: e.g. an unclosed $(; 2: an error already reported */
static int g_substs;    /* command substitutions run */
enum { W_COMMAND, W_LIST, W_ONE, W_PATTERN };
static int g_wordmode;  /* W_COMMAND: a command; W_LIST: words (for); W_ONE: one word, not split
                         * or matched (case); W_PATTERN: one word as a pattern (case items) */
static pid_t g_last_bg; /* $! */

/* Without job control (scripts, sh -c, a shell on a serial line), background programs stay
   this shell's children, so that wait can wait for them; finished ones are reaped before each
   command, so none is left a zombie. */
#define MAX_BG 64
static struct { pid_t pid; int done, status; } g_bg[MAX_BG];

static void bg_add(pid_t pid) {
    for (int i = 0; i < MAX_BG; i++)
        if (!g_bg[i].pid || g_bg[i].done) { g_bg[i].pid = pid; g_bg[i].done = 0; return; }
    int st; /* full: wait for the oldest rather than lose it */
    waitpid(g_bg[0].pid, &st, 0);
    g_bg[0].pid = pid;
    g_bg[0].done = 0;
}

static void bg_reap(void) {
    for (int i = 0; i < MAX_BG; i++) {
        int st;
        if (g_bg[i].pid && !g_bg[i].done && waitpid(g_bg[i].pid, &st, WNOHANG) == g_bg[i].pid) {
            g_bg[i].done = 1;
            g_bg[i].status = st;
        }
    }
}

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

/* p points just after "$(": returns the matching ')', skipping quotes and nested
 * parentheses, or 0 if there is none. */
static const char* subst_end(const char* p) {
    int depth = 1;
    for (; *p; p++) {
        if (*p == '\\' && p[1]) p++;
        else if (*p == '\'') { while (p[1] && p[1] != '\'') p++; if (p[1]) p++; else return 0; }
        else if (*p == '"') {
            while (p[1] && p[1] != '"') { if (p[1] == '\\' && p[2]) p++; p++; }
            if (p[1]) p++; else return 0;
        }
        else if (*p == '(') depth++;
        else if (*p == ')' && --depth == 0) return p;
    }
    return 0;
}
/* p points at "$((": the last ')' of "))", or 0 if it is not arithmetic. */
static const char* arith_end(const char* p) {
    const char* e = subst_end(p + 2);
    return e && e > p + 3 && e[-1] == ')' ? e : 0;
}
/* p points just after "${": the matching '}', or 0. */
static const char* brace_end(const char* p) {
    int depth = 1;
    for (; *p; p++) {
        if (*p == '\\' && p[1]) p++;
        else if (*p == '\'') { while (p[1] && p[1] != '\'') p++; if (p[1]) p++; else return 0; }
        else if (*p == '"') {
            while (p[1] && p[1] != '"') { if (p[1] == '\\' && p[2]) p++; p++; }
            if (p[1]) p++; else return 0;
        }
        else if (*p == '$' && p[1] == '{') { depth++; p++; }
        else if (*p == '}' && --depth == 0) return p;
    }
    return 0;
}

static char* subst_run(const char* cmd, size_t n);

/* p points just after a backquote: the closing one, or 0. */
static const char* bq_end(const char* p) {
    for (; *p; p++) {
        if (*p == '\\' && p[1]) p++;
        else if (*p == '`') return p;
    }
    return 0;
}
/* `cmd` (s..e, inside the backquotes): \` \\ and \$ lose the backslash. */
static char* bq_run(const char* s, const char* e) {
    char cmd[MAX_LINE];
    size_t n = 0;
    for (; s < e && n < sizeof cmd - 1; s++) {
        if (*s == '\\' && s + 1 < e && strchr("`\\$", s[1])) s++;
        cmd[n++] = *s;
    }
    return subst_run(cmd, n);
}
static int arith(const char* expr, long* out);
static const char* dollar_value(const char** p, char* buf, size_t cap);

/* Expands s..e into out as one word: quotes removed, $NAME ${...} $(...) $((...)) replaced,
 * nothing split or matched. */
static void expand_str(const char* s, const char* e, char* out, size_t cap) {
    size_t n = 0;
    int dq = 0;
#define PUT(ch) do { if (n < cap - 1) out[n++] = (ch); } while (0)
    while (s < e) {
        if (*s == '\'' && !dq) {
            for (s++; s < e && *s != '\''; s++) PUT(*s);
            if (s < e) s++;
        } else if (*s == '"') {
            dq = !dq;
            s++;
        } else if (*s == '\\' && s + 1 < e) {
            if (dq && !strchr("$`\"\\\n", s[1])) PUT('\\');
            PUT(s[1]);
            s += 2;
        } else if (*s == '$' && s[1] == '(' && s[2] == '(' && arith_end(s)) {
            const char* ae = arith_end(s);
            char ex[MAX_LINE];
            long v = 0;
            expand_str(s + 3, ae - 1, ex, sizeof ex);
            if (!g_noexec && arith(ex, &v)) g_parse_err = 2;
            char num[24];
            snprintf(num, sizeof num, "%ld", v);
            for (const char* q = num; *q; q++) PUT(*q);
            s = ae + 1;
        } else if (*s == '`') {
            const char* se = bq_end(s + 1);
            if (!se) { g_parse_err = 1; break; }
            if (!g_noexec) {
                char* o = bq_run(s + 1, se);
                for (const char* q = o; *q; q++) PUT(*q);
                free(o);
            }
            s = se + 1;
        } else if (*s == '$' && s[1] == '(') {
            const char* se = subst_end(s + 2);
            if (!se) { g_parse_err = 1; break; }
            if (!g_noexec) {
                char* o = subst_run(s + 2, (size_t)(se - s - 2));
                for (const char* q = o; *q; q++) PUT(*q);
                free(o);
            }
            s = se + 1;
        } else if (*s == '$') {
            char vb[MAX_LINE];
            const char* v = dollar_value(&s, vb, sizeof vb);
            if (v == (const char*)-1) PUT('$');
            else for (; v && *v; v++) PUT(*v);
        } else {
            PUT(*s);
            s++;
        }
    }
#undef PUT
    out[n] = 0;
}

/* The value of a positional or special parameter, or of a variable. */
static const char* param_value(const char* name, size_t n, char* buf, size_t cap) {
    if (n == 1 && strchr("?#$!@*", name[0])) {
        switch (name[0]) {
        case '?': snprintf(buf, cap, "%d", g_status); return buf;
        case '#': snprintf(buf, cap, "%d", g_nargs - 1); return buf;
        case '$': snprintf(buf, cap, "%d", (int)getpid()); return buf;
        case '!': if (!g_last_bg) return 0; snprintf(buf, cap, "%d", (int)g_last_bg); return buf;
        default: { /* $@ $*: joined by spaces */
            size_t k = 0;
            buf[0] = 0;
            for (int i = 1; i < g_nargs; i++) k += snprintf(buf + k, k < cap ? cap - k : 0, "%s%s", i > 1 ? " " : "", g_args[i]);
            return buf;
        }
        }
    }
    if (isdigit((unsigned char)name[0])) {
        int k = 0;
        for (size_t i = 0; i < n && k < 100000; i++) k = k * 10 + (name[i] - '0');
        return k < g_nargs ? g_args[k] : 0;
    }
    char nm[64];
    snprintf(nm, sizeof nm, "%.*s", (int)n, name);
    return var_get(nm);
}

/* *p points at '$'. Returns the value (0: unset; (char*)-1: a lone '$') and moves *p past the
 * expansion. Made-up values go to buf. ${NAME:-WORD} := :+ :? (also without the colon),
 * ${#NAME}, ${NAME#PAT} ## % %%. */
static const char* dollar_value(const char** p, char* buf, size_t cap) {
    const char* s = *p + 1;
    if (*s && strchr("?#$!@*", *s)) { *p = s + 1; return param_value(s, 1, buf, cap); }
    if (isdigit((unsigned char)*s)) { *p = s + 1; return param_value(s, 1, buf, cap); }
    if (isalpha((unsigned char)*s) || *s == '_') {
        const char* b = s;
        while (isalnum((unsigned char)*s) || *s == '_') s++;
        *p = s;
        return param_value(b, (size_t)(s - b), buf, cap);
    }
    if (*s != '{') { *p = s; return (const char*)-1; }
    const char* e = brace_end(s + 1);
    if (!e) { g_parse_err = 1; *p = s + strlen(s); return 0; }
    *p = e + 1;
    s++;
    int len = 0;
    if (*s == '#' && s + 1 < e) { len = 1; s++; }
    const char* name = s;
    if (*s && strchr("?#$!@*", *s)) s++;
    else if (isdigit((unsigned char)*s)) while (isdigit((unsigned char)*s)) s++;
    else while (isalnum((unsigned char)*s) || *s == '_') s++;
    size_t nlen = (size_t)(s - name);
    if (!nlen) { fprintf(stderr, "sh: ${%.*s}: bad substitution\n", (int)(e - name), name); g_parse_err = 2; return 0; }
    char vb[MAX_LINE];
    const char* v = param_value(name, nlen, vb, sizeof vb);
    if (len) { snprintf(buf, cap, "%zu", v ? strlen(v) : (size_t)0); return buf; }
    if (s == e) return v;
    int colon = *s == ':';
    if (colon) s++;
    char op = *s++;
    if (op == '#' || op == '%') {
        int longest = *s == op;
        if (longest) s++;
        char pat[MAX_LINE], val[MAX_LINE];
        expand_str(s, e, pat, sizeof pat);
        snprintf(val, sizeof val, "%s", v ? v : "");
        size_t n = strlen(val);
        snprintf(buf, cap, "%s", val);
        for (size_t k = 0; k <= n; k++) {
            size_t i = op == '#' ? (longest ? n - k : k) : (longest ? k : n - k);
            if (op == '#') {
                char c = val[i];
                val[i] = 0;
                int m = fnmatch(pat, val, 0) == 0;
                val[i] = c;
                if (m) { snprintf(buf, cap, "%s", val + i); break; }
            } else if (fnmatch(pat, val + i, 0) == 0) {
                snprintf(buf, cap, "%.*s", (int)i, val);
                break;
            }
        }
        return buf;
    }
    if (!strchr("-=+?", op)) { fprintf(stderr, "sh: bad substitution\n"); g_parse_err = 2; return 0; }
    int use = colon ? !(v && *v) : !v; /* the word replaces the value (-, =, ?) */
    if (op == '+') {
        if (use) return "";
        expand_str(s, e, buf, cap);
        return buf;
    }
    if (!use) return v;
    expand_str(s, e, buf, cap);
    if (op == '=') {
        if (!is_name(name, nlen)) { fprintf(stderr, "sh: $%.*s: cannot assign\n", (int)nlen, name); g_parse_err = 2; return 0; }
        char nm[64];
        snprintf(nm, sizeof nm, "%.*s", (int)nlen, name);
        if (!g_noexec) var_set(nm, buf);
    } else if (op == '?') {
        if (!g_noexec) {
            fprintf(stderr, "sh: %.*s: %s\n", (int)nlen, name, *buf ? buf : "parameter not set");
            g_parse_err = 2;
            if (!g_interactive) exit(1);
        }
        return 0;
    }
    return buf;
}

/* ---- $((arithmetic)): C integer expressions on long, variables by name */
typedef struct { const char* p; int err; } ar_t;
static long ar_assign(ar_t* a);
static void ar_ws(ar_t* a) { while (isspace((unsigned char)*a->p)) a->p++; }
static long ar_var(const char* name, size_t n) {
    char nm[64];
    snprintf(nm, sizeof nm, "%.*s", (int)n, name);
    const char* v = var_get(nm);
    return v ? strtol(v, 0, 0) : 0;
}
static long ar_unary(ar_t* a) {
    ar_ws(a);
    char c = *a->p;
    if ((c == '-' || c == '+') && a->p[1] != c) { a->p++; long v = ar_unary(a); return c == '-' ? -v : v; }
    if (c == '!') { a->p++; return !ar_unary(a); }
    if (c == '~') { a->p++; return ~ar_unary(a); }
    if (c == '(') {
        a->p++;
        long v = ar_assign(a);
        ar_ws(a);
        if (*a->p == ')') a->p++;
        else a->err = 1;
        return v;
    }
    if (isdigit((unsigned char)c)) {
        char* e;
        long v = strtol(a->p, &e, 0);
        a->p = e;
        return v;
    }
    if (isalpha((unsigned char)c) || c == '_') {
        const char* b = a->p;
        while (isalnum((unsigned char)*a->p) || *a->p == '_') a->p++;
        return ar_var(b, (size_t)(a->p - b));
    }
    a->err = 1;
    return 0;
}
static const char* const g_arops[10][5] = {
    {"||"}, {"&&"}, {"|"}, {"^"}, {"&"}, {"==", "!="}, {"<=", ">=", "<", ">"}, {"<<", ">>"}, {"+", "-"}, {"*", "/", "%"}};
static long ar_bin(ar_t* a, int lv) {
    if (lv == 10) return ar_unary(a);
    long l = ar_bin(a, lv + 1);
    for (;;) {
        ar_ws(a);
        const char* op = 0;
        for (int i = 0; i < 5 && g_arops[lv][i]; i++) {
            size_t n = strlen(g_arops[lv][i]);
            if (strncmp(a->p, g_arops[lv][i], n)) continue;
            if (n == 1 && (a->p[1] == a->p[0] || a->p[1] == '=')) continue; /* || += <= ... */
            if (n == 2 && a->p[2] == '=' && (lv == 7)) continue;              /* <<= >>= */
            op = g_arops[lv][i];
            break;
        }
        if (!op) return l;
        a->p += strlen(op);
        long r = ar_bin(a, lv + 1);
        if ((op[0] == '/' || op[0] == '%') && !r) { a->err = 2; r = 1; }
        switch (op[0]) {
        case '|': l = op[1] ? (l || r) : (l | r); break;
        case '&': l = op[1] ? (l && r) : (l & r); break;
        case '^': l ^= r; break;
        case '=': l = l == r; break;
        case '!': l = l != r; break;
        case '<': l = op[1] == '=' ? l <= r : op[1] == '<' ? l << r : l < r; break;
        case '>': l = op[1] == '=' ? l >= r : op[1] == '>' ? l >> r : l > r; break;
        case '+': l += r; break;
        case '-': l -= r; break;
        case '*': l *= r; break;
        case '/': l /= r; break;
        case '%': l %= r; break;
        }
    }
}
static long ar_cond(ar_t* a) {
    long c = ar_bin(a, 0);
    ar_ws(a);
    if (*a->p != '?') return c;
    a->p++;
    long x = ar_assign(a);
    ar_ws(a);
    if (*a->p != ':') { a->err = 1; return 0; }
    a->p++;
    long y = ar_assign(a);
    return c ? x : y;
}
static long ar_assign(ar_t* a) {
    ar_ws(a);
    const char* b = a->p;
    if (isalpha((unsigned char)*b) || *b == '_') {
        const char* q = b;
        while (isalnum((unsigned char)*q) || *q == '_') q++;
        size_t n = (size_t)(q - b);
        while (*q == ' ' || *q == '\t') q++;
        static const char* const ops[] = {"<<=", ">>=", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "=", 0};
        for (int i = 0; ops[i]; i++) {
            size_t k = strlen(ops[i]);
            if (strncmp(q, ops[i], k) || (k == 1 && q[1] == '=')) continue;
            a->p = q + k;
            long r = ar_assign(a), l = ar_var(b, n);
            switch (ops[i][0]) {
            case '=': l = r; break;
            case '+': l += r; break;
            case '-': l -= r; break;
            case '*': l *= r; break;
            case '/': if (r) l /= r; else a->err = 2; break;
            case '%': if (r) l %= r; else a->err = 2; break;
            case '&': l &= r; break;
            case '|': l |= r; break;
            case '^': l ^= r; break;
            case '<': l <<= r; break;
            case '>': l >>= r; break;
            }
            char nm[64], num[24];
            snprintf(nm, sizeof nm, "%.*s", (int)n, b);
            snprintf(num, sizeof num, "%ld", l);
            if (!a->err && !g_noexec) var_set(nm, num);
            return l;
        }
    }
    return ar_cond(a);
}
/* Returns 0, or -1 after reporting the error. */
static int arith(const char* expr, long* out) {
    ar_t a = {expr, 0};
    *out = ar_assign(&a);
    ar_ws(&a);
    if (*a.p && !a.err) a.err = 1;
    if (!a.err) return 0;
    fprintf(stderr, "sh: %s: %s\n", expr, a.err == 2 ? "division by zero" : "arithmetic syntax error");
    *out = 0;
    return -1;
}

/* Runs a command line in a forked copy of this shell (which knows its functions and
 * variables) and returns its standard output, without trailing newlines (malloc'd; "" on
 * failure). $? becomes its exit status. */
static int run_text(const char* text);
static char* subst_run(const char* cmd, size_t n) {
    char* text = strndup(cmd, n);
    char* out = malloc(1);
    size_t len = 0;
    if (!text || !out) { free(text); free(out); return strdup(""); }
    g_substs++;
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC)) { free(text); out[0] = 0; return out; }
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid == 0) {
        g_subshell = 1;
        g_interactive = 0;
        if (g_job_control) { /* runs in the foreground job's group: ^C ends it */
            signal(SIGINT, SIG_DFL);
            signal(SIGQUIT, SIG_DFL);
            signal(SIGTSTP, SIG_DFL);
            g_job_control = 0;
        }
        close(pfd[0]);
        dup2(pfd[1], 1);
        close(pfd[1]);
        run_text(text);
        fflush(stdout);
        _exit(g_status);
    }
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
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        g_status = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
    } else {
        perror("sh: fork");
        g_status = 127;
    }
    close(pfd[0]);
    free(text);
    while (len && out[len - 1] == '\n') len--;
    out[len] = 0;
    return out;
}

static void end_word(cmd_t* c, char*** redirect, char* word);
static void add_arg(cmd_t* c, char* a);

/* Parses one pipeline from *line (stops at ';', newline, '&', '&&', '||' or end; pl->next_op
 * says which). Unquoted words with * ? [ become the matching file names (sorted; the word
 * itself if none match). $(cmd) is replaced by the output of cmd, and an unquoted $NAME by
 * its value, split into words unless in double quotes. NAME=VALUE words before the command
 * are assignments. Returns 0 ok, 1 empty, -1 error. */
static int parse(const char** line, pipeline_t* pl) {
    memset(pl, 0, sizeof *pl);
    const char* p = *line;
    pl->text = p;
    cmd_t* c = &pl->cmds[0];
    pl->n = 1;
    char** redirect = 0;
    g_parse_err = 0;
    char* word = 0;
    int have = 0;   /* the word exists, even if empty ("") */
    int nosplit = 0; /* an assignment or a redirection target: one word */
    const char* ifs = var_get("IFS");
    if (!ifs) ifs = " \t\n";

    /* Starts a word, and ends one: a redirection target or one or more arguments. */
#define BEGIN_WORD() (word = store_begin(), g_pat_pos = 0, g_glob = 0, have = 0)
#define END_WORD() end_word(c, &redirect, word)
#define SPLIT_WORD() do { if (nosplit) store_char(' '); else { END_WORD(); BEGIN_WORD(); } } while (0)

    for (;;) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == ';' || *p == '\n' || *p == '#') break;
        if ((p[0] == '&' && p[1] == '&') || (p[0] == '|' && p[1] == '|')) {
            pl->next_op = *p == '&' ? OP_AND : OP_OR;
            pl->text_len = (int)(p - *line);
            p += 2;
            break;
        }
        if (*p == '|') {
            if ((c->argc == 0 && !c->nassign) || pl->n == MAX_CMDS) return -1;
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
        if (p[0] == '2' && p[1] == '>') { /* 2> FILE, 2>> FILE, 2>&1 */
            p += 2;
            if (p[0] == '&' && p[1] == '1') { c->err_to_out = c->out ? 1 : 2; p += 2; continue; }
            c->err_append = *p == '>';
            if (*p == '>') p++;
            c->err_to_out = 0;
            redirect = &c->err;
            continue;
        }
        if (*p == '>') {
            p++;
            if (p[0] == '&' && p[1] == '2') { c->out_to_err = c->err ? 1 : 2; p += 2; continue; }
            c->append = 0;
            if (*p == '>') { c->append = 1; p++; }
            redirect = &c->out;
            c->out_to_err = 0;
            continue;
        }
        BEGIN_WORD();
        int assign = g_wordmode == W_COMMAND && !redirect && assign_len(p)
            && (c->argc == 0 || (c->argc == 1 && (!strcmp(c->argv[0], "export") || !strcmp(c->argv[0], "local"))));
        nosplit = assign || redirect || g_wordmode >= W_ONE;
        while (*p && !strchr(" \t\n|&;<>", *p)) {
            if (*p == '\'') {
                have = 1;
                p++;
                while (*p && *p != '\'') store_char(*p++);
                if (*p) p++;
            } else if (*p == '"') {
                have = 1;
                p++;
                while (*p && *p != '"') {
                    if (*p == '\\' && p[1]) {
                        if (!strchr("$`\"\\\n", p[1])) store_char('\\');
                        p++;
                        if (*p != '\n') store_char(*p);
                        p++;
                    }
                    else if (*p == '$' && p[1] == '(' && p[2] == '(' && arith_end(p)) {
                        const char* e = arith_end(p);
                        char ex[MAX_LINE], num[24];
                        long v = 0;
                        expand_str(p + 3, e - 1, ex, sizeof ex);
                        if (!g_noexec && arith(ex, &v)) g_parse_err = 2;
                        snprintf(num, sizeof num, "%ld", v);
                        store_str(num);
                        p = e + 1;
                    }
                    else if ((*p == '$' && p[1] == '(') || *p == '`') {
                        int bq = *p == '`';
                        const char* e = bq ? bq_end(p + 1) : subst_end(p + 2);
                        if (!e) { g_parse_err = 1; p += strlen(p); break; }
                        if (!g_noexec) {
                            char* out = bq ? bq_run(p + 1, e) : subst_run(p + 2, (size_t)(e - p - 2));
                            for (char* o = out; *o; o++) store_char(*o);
                            free(out);
                        }
                        p = e + 1;
                    }
                    else if (*p == '$' && p[1] == '@') { /* "$@": each argument a word of its own */
                        for (int i = 1; i < g_nargs; i++) {
                            if (i > 1) { SPLIT_WORD(); have = 1; }
                            store_str(g_args[i]);
                        }
                        if (g_nargs == 1 && p[-1] == '"' && p[2] == '"' && word == store_begin()
                            && (!p[3] || strchr(" \t\n;|&", p[3])))
                            have = 0; /* "$@" alone without arguments: no word */
                        p += 2;
                    }
                    else if (*p == '$') {
                        char vb[MAX_LINE];
                        const char* v = dollar_value(&p, vb, sizeof vb);
                        if (v == (const char*)-1) store_char('$');
                        else store_str(v);
                    }
                    else store_char(*p++);
                }
                if (*p) p++;
            } else if (*p == '\\' && p[1]) {
                have = 1;
                p++;
                store_char(*p++);
            } else if (*p == '$' && p[1] == '(' && p[2] == '(' && arith_end(p)) {
                const char* e = arith_end(p);
                char ex[MAX_LINE], num[24];
                long v = 0;
                expand_str(p + 3, e - 1, ex, sizeof ex);
                if (!g_noexec && arith(ex, &v)) g_parse_err = 2;
                snprintf(num, sizeof num, "%ld", v);
                store_str(num);
                have = 1;
                p = e + 1;
            } else if ((*p == '$' && p[1] == '(') || *p == '`') {
                int bq = *p == '`';
                const char* e = bq ? bq_end(p + 1) : subst_end(p + 2);
                if (!e) { g_parse_err = 1; p += strlen(p); break; }
                if (!g_noexec) { /* unquoted: the output is split at $IFS */
                    char* out = bq ? bq_run(p + 1, e) : subst_run(p + 2, (size_t)(e - p - 2));
                    for (char* o = out; *o; o++) {
                        if (strchr(ifs, *o) && !nosplit) {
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
                    if (i > 1) SPLIT_WORD();
                    store_str(g_args[i]);
                    have = 1;
                }
                p += 2;
            } else if (*p == '$') { /* unquoted: split at $IFS; empty: no word */
                char vb[MAX_LINE];
                const char* v = dollar_value(&p, vb, sizeof vb);
                if (v == (const char*)-1) { store_char('$'); have = 1; }
                else for (; v && *v; v++) {
                    if (strchr(ifs, *v) && !nosplit) {
                        if (have) { END_WORD(); BEGIN_WORD(); }
                    } else {
                        store_char(*v);
                        have = 1;
                    }
                }
            } else if (*p == '~' && word == store_begin() && (p[1] == '/' || !p[1] || strchr(" \t\n;|&", p[1]))) {
                const char* h = getenv("HOME");
                for (h = h ? h : "/"; *h; h++) store_char(*h);
                p++;
                have = 1;
            } else {
                store_glob(*p++);
                have = 1;
            }
        }
        if (assign) {
            store_char(0);
            if (c->argc == 1) add_arg(c, word); /* export NAME=VALUE: one word */
            else if (c->nassign < (int)(sizeof c->assign / sizeof c->assign[0])) c->assign[c->nassign++] = word;
        } else if (have) END_WORD();
    }
#undef BEGIN_WORD
#undef END_WORD
#undef SPLIT_WORD
    if (pl->next_op == OP_SEQ) pl->text_len = (int)(p - *line);
    if (*p == '#') while (*p && *p != '\n') p++;
    if (*p == ';' || *p == '\n') p++;
    *line = p;
    if (g_parse_err) return -1;
    if (redirect) return -1;
    cmd_t* c0 = &pl->cmds[0];
    if (pl->n == 1 && c0->argc == 0) return c0->nassign || c0->in || c0->out || c0->err ? 0 : 1;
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
    if (g_wordmode == W_PATTERN) { /* the pattern itself, quoted characters escaped */
        char* a = store_begin();
        for (const char* s = g_pat; *s; s++)
            if (g_store_pos < sizeof g_store - 1) g_store[g_store_pos++] = *s;
        if (g_store_pos < sizeof g_store - 1) g_store[g_store_pos++] = 0;
        add_arg(c, a);
        return;
    }
    if (g_glob && !g_noexec && g_wordmode != W_ONE) {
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

/* The words of text, expanded as mode says (W_LIST, W_ONE or W_PATTERN): a malloc'd array
 * of malloc'd strings, 0-terminated; *n their number. 0 after an error. */
static char** expand_words(const char* text, int mode, int* n) {
    pipeline_t* pl = malloc(sizeof *pl);
    if (!pl) return 0;
    const char* p = text;
    int saved = g_wordmode;
    g_wordmode = mode;
    g_store_pos = 0;
    int r = parse(&p, pl);
    g_wordmode = saved;
    char** v = 0;
    if (r >= 0) {
        cmd_t* c = &pl->cmds[0];
        int k = r == 1 ? 0 : c->argc;
        v = calloc(k + 1, sizeof *v);
        for (int i = 0; v && i < k; i++) v[i] = strdup(c->argv[i]);
        *n = k;
    } else if (g_parse_err != 2) fputs("sh: syntax error\n", stderr);
    free(pl);
    return v;
}
static void free_words(char** v) {
    for (int i = 0; v && v[i]; i++) free(v[i]);
    free(v);
}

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
static int g_seq, g_exit_warned;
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

static job_t* job_new(const char* text, int len) {
    for (int i = 0; i < MAX_JOBS; i++) {
        job_t* j = &g_jobs[i];
        if (j->used) continue;
        memset(j, 0, sizeof *j);
        int n = len;
        const char* s = text;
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
        if (!strcmp(n, "jobs")) return 1;
        if (!strcmp(n, "wait")) { /* wait [PID...]: for those, or for every background program */
            int any = c->argc < 2;
            for (int i = 0; i < MAX_BG; i++) {
                int want = any;
                for (int k = 1; k < c->argc && !want; k++) want = atoi(c->argv[k]) == g_bg[i].pid;
                if (!g_bg[i].pid || !want) continue;
                if (!g_bg[i].done) {
                    int st = 0;
                    pid_t r;
                    while ((r = waitpid(g_bg[i].pid, &st, 0)) < 0 && errno == EINTR) {}
                    g_bg[i].done = 1;
                    g_bg[i].status = r > 0 ? st : 0;
                }
                int st = g_bg[i].status;
                if (!any) g_status = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
                g_bg[i].pid = 0;
            }
            return 1;
        }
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
         "  cd [dir]  pwd  true  false  exit [code]  export NAME[=VALUE]  unset [-f] NAME  set [-- ARGS]\n"
         "  help  clear  shift [N]  local NAME[=VALUE]  read [-r] [-p PROMPT] [NAME...]  eval ARGS\n"
         "  test EXPR  [ EXPR ]  break [N]  continue [N]  return [N]\n"
         "  run PROG [ARGS]   start a program detached in the background\n"
         "  source FILE       run a script in this shell\n"
         "  history [N|-c]    list (the last N) or clear the history; !! !N !-N !text !$ !* reuse it\n"
         "  alias [NAME[=VALUE]]  unalias NAME|-a\n"
         "Editing: arrows Home End Del, ^A ^E ^B ^F ^K ^U ^W ^Y ^T ^L, ^P ^N history, ^R search, Tab completes\n"
         "  jobs  fg [%N]  bg [%N]  wait [%N]  kill [-SIG] %N   (^Z stops the running program)\n"
         "Syntax: cmd args | cmd > file >> file < file 2> file 2>&1 & ; && || ! 'quotes' \"$VAR\" $(cmd) ~ * ?\n"
         "  NAME=VALUE  ${NAME:-WORD} ${#NAME} ${NAME%PAT}  $((1 + 2))  { list; }  ( list )  NAME() { list; }\n"
         "  if LIST; then LIST; elif LIST; then LIST; else LIST; fi   while LIST; do LIST; done   until ...\n"
         "  for NAME in WORDS; do LIST; done   case WORD in PAT|PAT) LIST;; esac\n"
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

/* ------------------------------------------------------------ the syntax tree */
/* Simple commands are kept as text and expanded each time they run (parse()); the tree above
 * them holds the compound commands. */
enum { N_LIST, N_ANDOR, N_PIPE, N_SIMPLE, N_IF, N_WHILE, N_FOR, N_CASE, N_ITEM, N_FUNC, N_GROUP, N_SUB };
typedef struct node node_t;
struct node {
    int type;
    int bg;        /* N_LIST items: ends in & */
    int op;        /* N_ANDOR items: OP_AND or OP_OR to the next one */
    int neg;       /* N_PIPE: ! */
    int until;     /* N_WHILE */
    char* text;    /* N_SIMPLE command; N_PIPE of simple commands: all of it; N_FOR, N_FUNC name;
                    * N_CASE word; N_ITEM patterns, separated by unquoted | */
    char* words;   /* N_FOR: the words after in (0: "$@") */
    char* redir;   /* compound commands: redirections after them */
    char* src;     /* N_PIPE: the source, for the job list */
    node_t *a, *b, *c; /* N_LIST, N_ANDOR, N_PIPE: the first item; N_IF: condition, then, else;
                        * N_WHILE: condition, body; others: body (N_CASE: first N_ITEM) */
    node_t* next;
};

static node_t* new_node(int type) {
    node_t* n = calloc(1, sizeof *n);
    if (!n) { fputs("sh: out of memory\n", stderr); exit(1); }
    n->type = type;
    return n;
}

static void node_free(node_t* n) {
    while (n) {
        node_t* next = n->next;
        free(n->text);
        free(n->words);
        free(n->redir);
        free(n->src);
        node_free(n->a);
        node_free(n->b);
        node_free(n->c);
        free(n);
        n = next;
    }
}

static char* dup_or_0(const char* s) { return s ? strdup(s) : 0; }
static node_t* node_copy(const node_t* n) {
    node_t* first = 0;
    node_t** tail = &first;
    for (; n; n = n->next) {
        node_t* c = new_node(n->type);
        c->bg = n->bg;
        c->op = n->op;
        c->neg = n->neg;
        c->until = n->until;
        c->text = dup_or_0(n->text);
        c->words = dup_or_0(n->words);
        c->redir = dup_or_0(n->redir);
        c->src = dup_or_0(n->src);
        c->a = node_copy(n->a);
        c->b = node_copy(n->b);
        c->c = node_copy(n->c);
        *tail = c;
        tail = &c->next;
    }
    return first;
}

/* ---- functions */
typedef struct { char* name; node_t* body; } func_t;
static func_t* g_funcs;
static int g_nfuncs, g_capfuncs;
static int g_func_depth, g_source_depth, g_loop_depth;
static int g_break, g_continue, g_return; /* levels of loops to leave; continue; return pending */
static int g_sigint;                      /* a foreground command was ended by ^C */
#define STOPPED_FLOW() (g_break || g_continue || g_return || g_sigint)

static node_t* func_find(const char* name) {
    for (int i = 0; i < g_nfuncs; i++)
        if (!strcmp(g_funcs[i].name, name)) return g_funcs[i].body;
    return 0;
}
/* Old bodies are kept: a function may be redefining itself while it runs. */
static void func_set(const char* name, node_t* body) {
    for (int i = 0; i < g_nfuncs; i++)
        if (!strcmp(g_funcs[i].name, name)) { g_funcs[i].body = body; return; }
    if (g_nfuncs == g_capfuncs) {
        int cap = g_capfuncs ? 2 * g_capfuncs : 16;
        func_t* f = realloc(g_funcs, cap * sizeof *f);
        if (!f) return;
        g_funcs = f;
        g_capfuncs = cap;
    }
    g_funcs[g_nfuncs].name = strdup(name);
    g_funcs[g_nfuncs++].body = body;
}
static int func_unset(const char* name) {
    for (int i = 0; i < g_nfuncs; i++)
        if (!strcmp(g_funcs[i].name, name)) {
            free(g_funcs[i].name);
            g_funcs[i] = g_funcs[--g_nfuncs];
            return 1;
        }
    return 0;
}

static int exec_node(node_t* n);
static int run_text(const char* text);

/* Runs a function with c's arguments as $1 ... ; locals and $@ are put back afterwards. */
static int call_func(node_t* body, cmd_t* c) {
    if (g_func_depth >= 200) { fputs("sh: functions nested too deeply\n", stderr); return g_status = 2; }
    char** owned = calloc(c->argc + 1, sizeof *owned);
    char** args = calloc(c->argc + 1, sizeof *args);
    if (!owned || !args) { free(owned); free(args); return g_status = 1; }
    args[0] = g_args[0];
    for (int i = 1; i < c->argc; i++) args[i] = owned[i] = strdup(c->argv[i]);
    char** saved_args = g_args;
    int saved_n = g_nargs, saved_loops = g_loop_depth, mark = g_nsaved;
    g_args = args;
    g_nargs = c->argc;
    g_loop_depth = 0;
    g_func_depth++;
    exec_node(body);
    g_func_depth--;
    g_return = 0;
    g_break = g_continue = 0;
    var_restore(mark);
    g_args = saved_args;
    g_nargs = saved_n;
    g_loop_depth = saved_loops;
    for (int i = 1; i < c->argc; i++) free(owned[i]);
    free(owned);
    free(args);
    return g_status;
}

/* set -- ARGS: new positional parameters (copies, freed by the next set). */
static char** g_set_args;
static int g_set_n;
static void set_args(char** v, int n) {
    char** a = calloc(n + 2, sizeof *a);
    if (!a) return;
    a[0] = g_args[0];
    for (int i = 0; i < n; i++) a[i + 1] = strdup(v[i]);
    if (g_set_args) {
        for (int i = 1; i <= g_set_n; i++) free(g_set_args[i]);
        free(g_set_args);
    }
    g_set_args = a;
    g_set_n = n;
    g_args = a;
    g_nargs = n + 1;
}

/* ---- test and [ */
typedef struct { char** v; int n, i, err; } tst_t;
static int tst_or(tst_t* t);
static int tst_binop(const char* s) {
    static const char* const ops[] = {"=", "==", "!=", "<", ">", "-eq", "-ne", "-lt", "-le", "-gt", "-ge", "-nt", "-ot", 0};
    for (int i = 0; ops[i]; i++)
        if (!strcmp(s, ops[i])) return 1;
    return 0;
}
static int tst_unop(const char* s) {
    return s[0] == '-' && s[1] && !s[2] && strchr("efdrwxszntLhcpb", s[1]);
}
static long tst_int(tst_t* t, const char* s) {
    char* e;
    while (*s == ' ') s++;
    long v = strtol(s, &e, 10);
    while (*e == ' ') e++;
    if (!*s || *e) {
        fprintf(stderr, "test: %s: integer expression expected\n", s);
        t->err = 1;
    }
    return v;
}
static int tst_primary(tst_t* t) {
    if (t->i >= t->n) { t->err = 1; return 0; }
    const char* a = t->v[t->i];
    if (t->i + 2 < t->n && tst_binop(t->v[t->i + 1])) {
        const char* op = t->v[t->i + 1];
        const char* b = t->v[t->i + 2];
        t->i += 3;
        if (!strcmp(op, "=") || !strcmp(op, "==")) return !strcmp(a, b);
        if (!strcmp(op, "!=")) return strcmp(a, b) != 0;
        if (!strcmp(op, "<")) return strcmp(a, b) < 0;
        if (!strcmp(op, ">")) return strcmp(a, b) > 0;
        if (op[1] == 'n' || op[1] == 'o') { /* -nt -ot: modification times */
            struct stat sa, sb;
            int ha = stat(a, &sa) == 0, hb = stat(b, &sb) == 0;
            if (op[1] == 'n') return ha && (!hb || sa.st_mtime > sb.st_mtime);
            return hb && (!ha || sa.st_mtime < sb.st_mtime);
        }
        long x = tst_int(t, a), y = tst_int(t, b);
        if (!strcmp(op, "-eq")) return x == y;
        if (!strcmp(op, "-ne")) return x != y;
        if (!strcmp(op, "-lt")) return x < y;
        if (!strcmp(op, "-le")) return x <= y;
        if (!strcmp(op, "-gt")) return x > y;
        return x >= y;
    }
    if (!strcmp(a, "(") && t->i + 1 < t->n) {
        t->i++;
        int r = tst_or(t);
        if (t->i < t->n && !strcmp(t->v[t->i], ")")) t->i++;
        else t->err = 1;
        return r;
    }
    if (tst_unop(a) && t->i + 1 < t->n) {
        const char* b = t->v[t->i + 1];
        t->i += 2;
        struct stat st;
        switch (a[1]) {
        case 'z': return !*b;
        case 'n': return *b != 0;
        case 't': return isatty(atoi(b));
        case 'r': return access(b, R_OK) == 0;
        case 'w': return access(b, W_OK) == 0;
        case 'x': return access(b, X_OK) == 0;
        }
        if (stat(b, &st)) return 0;
        switch (a[1]) {
        case 'e': return 1;
        case 'f': return S_ISREG(st.st_mode);
        case 'd': return S_ISDIR(st.st_mode);
        case 's': return st.st_size > 0;
        case 'L': case 'h': return S_ISLNK(st.st_mode);
        case 'c': return S_ISCHR(st.st_mode);
        case 'p': return S_ISFIFO(st.st_mode);
        default: return 0;
        }
    }
    t->i++;
    return *a != 0;
}
static int tst_not(tst_t* t) {
    if (t->i < t->n && !strcmp(t->v[t->i], "!") && !(t->i + 2 < t->n && tst_binop(t->v[t->i + 1]))) {
        t->i++;
        return !tst_not(t);
    }
    return tst_primary(t);
}
static int tst_and(tst_t* t) {
    int r = tst_not(t);
    while (t->i < t->n && !strcmp(t->v[t->i], "-a")) {
        t->i++;
        int s = tst_not(t);
        r = r && s;
    }
    return r;
}
static int tst_or(tst_t* t) {
    int r = tst_and(t);
    while (t->i < t->n && !strcmp(t->v[t->i], "-o")) {
        t->i++;
        int s = tst_and(t);
        r = r || s;
    }
    return r;
}
/* Returns the exit status: 0 true, 1 false, 2 an error. */
static int test_cmd(cmd_t* c) {
    int n = c->argc - 1;
    if (!strcmp(c->argv[0], "[")) {
        if (n < 1 || strcmp(c->argv[c->argc - 1], "]")) { fputs("[: missing ]\n", stderr); return 2; }
        n--;
    }
    if (n == 0) return 1;
    tst_t t = {c->argv + 1, n, 0, 0};
    int r = tst_or(&t);
    if (!t.err && t.i < t.n) { fprintf(stderr, "test: %s: unexpected argument\n", t.v[t.i]); return 2; }
    if (t.err) { if (t.i >= t.n) fputs("test: argument expected\n", stderr); return 2; }
    return !r;
}

/* ---- read [-r] [-p PROMPT] [NAME...] */
static int read_cmd(cmd_t* c) {
    int raw = 0, i = 1;
    for (; i < c->argc && c->argv[i][0] == '-' && c->argv[i][1]; i++) {
        if (!strcmp(c->argv[i], "-r")) raw = 1;
        else if (!strcmp(c->argv[i], "-p") && i + 1 < c->argc) {
            if (isatty(0)) fputs(c->argv[i + 1], stderr);
            i++;
        } else if (!strcmp(c->argv[i], "--")) { i++; break; }
        else { fprintf(stderr, "read: %s: bad option\n", c->argv[i]); return 2; }
    }
    char* line = malloc(MAX_LINE * 4);
    if (!line) return 1;
    size_t n = 0, cap = MAX_LINE * 4;
    char esc[MAX_LINE * 4]; /* 1 where the character was escaped: not a separator */
    int got = 0, eof = 0;
    for (;;) {
        char ch;
        ssize_t r = read(0, &ch, 1);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { eof = 1; break; }
        got = 1;
        if (ch == '\n') break;
        if (ch == '\\' && !raw) {
            if (read(0, &ch, 1) <= 0) { eof = 1; break; }
            if (ch == '\n') continue; /* a line continued */
            if (n < cap - 1) esc[n] = 1, line[n++] = ch;
            continue;
        }
        if (n < cap - 1) esc[n] = 0, line[n++] = ch;
    }
    line[n] = 0;
    const char* ifs = var_get("IFS");
    if (!ifs) ifs = " \t\n";
#define IS_IFS(k) (!esc[k] && strchr(ifs, line[k]) && line[k])
#define IS_WS(k) (IS_IFS(k) && strchr(" \t\n", line[k]))
    const char* one[] = {"REPLY"};
    const char** names = i < c->argc ? (const char**)c->argv + i : one;
    int nn = i < c->argc ? c->argc - i : 1;
    size_t k = 0;
    for (int v = 0; v < nn; v++) {
        while (k < n && IS_WS(k)) k++;
        size_t b = k, e;
        if (v == nn - 1) { /* the rest of the line, without trailing blanks */
            e = n;
            while (e > b && IS_WS(e - 1)) e--;
            k = n;
        } else {
            while (k < n && !IS_IFS(k)) k++;
            e = k;
            if (k < n) { /* one separator, with the blanks around it */
                while (k < n && IS_WS(k)) k++;
                if (k < n && IS_IFS(k) && !IS_WS(k)) k++;
            }
        }
        char save = line[e];
        line[e] = 0;
        if (!is_name(names[v], strlen(names[v]))) fprintf(stderr, "read: %s: not a valid name\n", names[v]);
        else var_set(names[v], line + b);
        line[e] = save;
    }
#undef IS_IFS
#undef IS_WS
    free(line);
    return eof && (!got || !n) ? 1 : eof;
}

/* Returns 1 if handled as a builtin. */
static int builtin(cmd_t* c) {
    const char* n = c->argv[0];
    node_t* f = func_find(n);
    if (f) { call_func(f, c); return 1; }
    if (!strcmp(n, "true") || !strcmp(n, ":")) { g_status = 0; return 1; }
    if (!strcmp(n, "false")) { g_status = 1; return 1; }
    if (!strcmp(n, "test") || !strcmp(n, "[")) { g_status = test_cmd(c); return 1; }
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
        int code = c->argc > 1 ? atoi(c->argv[1]) : g_status;
        fflush(stdout);
        fflush(stderr);
        if (g_subshell) _exit(code);
        if (g_job_control) tcsetpgrp(0, g_orig_pgid);
        exit(code);
    }
    if (!strcmp(n, "export") || !strcmp(n, "local")) {
        int local = n[0] == 'l';
        g_status = 0;
        if (local && !g_func_depth) { fputs("local: only in a function\n", stderr); g_status = 1; return 1; }
        if (c->argc == 1 && !local) {
            for (char** e = environ; e && *e; e++) printf("export %s\n", *e);
            return 1;
        }
        for (int i = 1; i < c->argc; i++) {
            char* eq = strchr(c->argv[i], '=');
            size_t len = eq ? (size_t)(eq - c->argv[i]) : strlen(c->argv[i]);
            if (!is_name(c->argv[i], len)) {
                fprintf(stderr, "%s: %s: not a valid name\n", n, c->argv[i]);
                g_status = 1;
                continue;
            }
            char name[64];
            snprintf(name, sizeof name, "%.*s", (int)len, c->argv[i]);
            if (local) {
                var_save(name);
                if (eq) var_set(name, eq + 1);
                else var_unset(name);
            } else var_export(name, eq ? eq + 1 : 0);
        }
        return 1;
    }
    if (!strcmp(n, "unset")) {
        int fn = 0;
        g_status = 0;
        for (int i = 1; i < c->argc; i++) {
            if (!strcmp(c->argv[i], "-f")) { fn = 1; continue; }
            if (!strcmp(c->argv[i], "-v")) { fn = 0; continue; }
            if (fn) func_unset(c->argv[i]);
            else var_unset(c->argv[i]);
        }
        return 1;
    }
    if (!strcmp(n, "set") || !strcmp(n, "env")) {
        if (!strcmp(n, "env") && c->argc > 1) return 0;
        if (n[0] == 's' && c->argc > 1) { /* set [--] ARGS: the positional parameters */
            int k = 1;
            if (!strcmp(c->argv[1], "--")) k = 2;
            else if (c->argv[1][0] == '-' || c->argv[1][0] == '+') {
                fprintf(stderr, "set: %s: no options are supported\n", c->argv[1]);
                g_status = 2;
                return 1;
            }
            set_args(c->argv + k, c->argc - k);
            g_status = 0;
            return 1;
        }
        for (char** e = environ; e && *e; e++) puts(*e);
        if (n[0] == 's')
            for (int i = 0; i < g_nvars; i++) printf("%s=%s\n", g_vars[i].name, g_vars[i].value);
        g_status = 0;
        return 1;
    }
    if (!strcmp(n, "read")) { g_status = read_cmd(c); return 1; }
    if (!strcmp(n, "break") || !strcmp(n, "continue")) {
        int k = c->argc > 1 ? atoi(c->argv[1]) : 1;
        if (k < 1) { fprintf(stderr, "%s: %s: bad count\n", n, c->argv[1]); g_status = 1; return 1; }
        g_status = 0;
        if (!g_loop_depth) return 1; /* outside a loop: nothing to do */
        if (k > g_loop_depth) k = g_loop_depth;
        if (n[0] == 'b') g_break = k;
        else g_continue = k;
        return 1;
    }
    if (!strcmp(n, "return")) {
        if (!g_func_depth && !g_source_depth) { fputs("return: not in a function\n", stderr); g_status = 1; return 1; }
        g_status = c->argc > 1 ? atoi(c->argv[1]) & 255 : g_status;
        g_return = 1;
        return 1;
    }
    if (!strcmp(n, "eval")) {
        size_t len = 1;
        for (int i = 1; i < c->argc; i++) len += strlen(c->argv[i]) + 1;
        char* s = malloc(len);
        if (!s) return 1;
        s[0] = 0;
        for (int i = 1; i < c->argc; i++) {
            if (i > 1) strcat(s, " ");
            strcat(s, c->argv[i]);
        }
        g_status = 0;
        run_text(s);
        free(s);
        return 1;
    }
    if (!strcmp(n, "help")) { help(); g_status = 0; return 1; }
    if (!strcmp(n, "clear")) { out("\033[2J\033[H"); g_status = 0; return 1; }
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
        if (c->argc < 2) { fprintf(stderr, "usage: %s FILE\n", n); g_status = 2; return 1; }
        g_source_depth++;
        g_status = run_script(c->argv[1]);
        g_source_depth--;
        g_return = 0;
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
        "help", "clear", "shift", "source", ".", "history", "alias", "unalias", "jobs", "fg", "bg", "wait", "run",
        "test", "[", "read", "break", "continue", "return", "local", "eval", 0};
    const char* n = c->argv[0];
    if (func_find(n)) return 1;
    for (int i = 0; names[i]; i++)
        if (!strcmp(n, names[i])) return 1;
    if (!strcmp(n, "env")) return c->argc == 1;
    if (!strcmp(n, "kill"))
        for (int i = 1; i < c->argc; i++)
            if (c->argv[i][0] == '%') return 1;
    return 0;
}

/* Opens c's < > 2> files: fds[0..2], -1 where there is none. */
static int open_redir(const cmd_t* c, int fds[3]) {
    fds[0] = fds[1] = fds[2] = -1;
    if (c->in && (fds[0] = open(c->in, O_RDONLY | O_CLOEXEC)) < 0) {
        fprintf(stderr, "sh: %s: %s\n", c->in, strerror(errno));
        return -1;
    }
    if (c->out && (fds[1] = open(c->out, O_WRONLY | O_CREAT | O_CLOEXEC | (c->append ? O_APPEND : O_TRUNC), 0644)) < 0) {
        fprintf(stderr, "sh: %s: %s\n", c->out, strerror(errno));
        if (fds[0] >= 0) close(fds[0]);
        return -1;
    }
    if (c->err && (fds[2] = open(c->err, O_WRONLY | O_CREAT | O_CLOEXEC | (c->err_append ? O_APPEND : O_TRUNC), 0644)) < 0) {
        fprintf(stderr, "sh: %s: %s\n", c->err, strerror(errno));
        for (int k = 0; k < 2; k++) if (fds[k] >= 0) close(fds[k]);
        return -1;
    }
    return 0;
}

/* Puts c's redirections in place in this shell; saved[] gets what to put back. */
static int redir_apply(const cmd_t* c, int saved[3]) {
    int fds[3];
    saved[0] = saved[1] = saved[2] = -1;
    if (open_redir(c, fds)) return -1;
    fflush(stdout);
    fflush(stderr);
    int to[3];
    for (int k = 0; k < 3; k++) to[k] = fds[k] >= 0 ? fds[k] : k;
    if (c->err_to_out) to[2] = c->err_to_out == 2 ? 1 : to[1];
    if (c->out_to_err) to[1] = c->out_to_err == 2 ? 2 : to[2];
    for (int k = 0; k < 3; k++)
        if (to[k] != k) saved[k] = fcntl(k, F_DUPFD_CLOEXEC, 10);
    for (int k = 0; k < 3; k++) {
        if (to[k] == k) continue;
        int from = to[k];
        if (from < 3 && saved[from] >= 0) from = saved[from]; /* that one as it was */
        dup2(from, k);
    }
    for (int k = 0; k < 3; k++)
        if (fds[k] >= 0) close(fds[k]);
    return 0;
}
static void redir_restore(int saved[3]) {
    fflush(stdout);
    fflush(stderr);
    for (int k = 0; k < 3; k++) {
        if (saved[k] < 0) continue;
        dup2(saved[k], k);
        close(saved[k]);
    }
}

/* NAME=VALUE words before a command: for its time only (in the environment, so that the
 * programs it starts see them). Returns the mark to give var_restore. */
static int assign_temp(const cmd_t* c) {
    int mark = g_nsaved;
    for (int i = 0; i < c->nassign; i++) {
        char* eq = strchr(c->assign[i], '=');
        char name[64];
        snprintf(name, sizeof name, "%.*s", (int)(eq - c->assign[i]), c->assign[i]);
        var_save(name);
        setenv(name, eq + 1, 1);
    }
    return mark;
}

/* A builtin in this shell, its redirections in place for the time it runs. */
static int run_builtin(cmd_t* c) {
    int saved[3];
    if (redir_apply(c, saved)) return g_status = 1;
    int mark = assign_temp(c);
    c->argv[c->argc] = 0;
    builtin(c);
    if (c->nassign && strcmp(c->argv[0], "local")) var_restore(mark); /* not what local just set */
    redir_restore(saved);
    return g_status;
}

/* A forked copy of this shell, for a builtin in a pipeline, a compound command in a pipeline or
 * the background, or ( list ). Returns 0 in the child (its fds 0-2 set from fds), the pid in the
 * parent. In the child, programs it starts stay in its process group. */
static pid_t fork_shell(const int fds[3], const int* to_close, int ntc, int other, pid_t pgid, int fg) {
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid) return pid;
    g_subshell = 1;
    g_interactive = 0;
    memset(g_bg, 0, sizeof g_bg); /* the parent's background programs are not this copy's */
    if (g_job_control) {
        setpgid(0, pgid);
        if (fg) tcsetpgrp(0, pgid ? pgid : getpid());
        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGTSTP, SIG_DFL);
        signal(SIGTTIN, SIG_DFL);
        signal(SIGTTOU, SIG_DFL);
        g_job_control = 0;
    }
    for (int k = 0; fds && k < 3; k++)
        if (fds[k] != k) dup2(fds[k], k);
    for (int k = 0; k < ntc; k++) close(to_close[k]);
    if (other >= 0) close(other);
    return 0;
}

/* $? from a wait status; notes ^C. */
static void wait_status(int st) {
    g_status = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
    if (WIFSIGNALED(st) && WTERMSIG(st) == SIGINT) g_sigint = 1;
    if (WIFSIGNALED(st) && WTERMSIG(st) != SIGINT && WTERMSIG(st) != SIGPIPE)
        fprintf(stderr, "%s\n", strsignal_name(WTERMSIG(st)));
}

static int execute(pipeline_t* pl) {
    cmd_t* c0 = &pl->cmds[0];
    if (pl->n == 1 && c0->argc == 0) { /* only assignments and redirections */
        int fds[3];
        if (open_redir(c0, fds)) return g_status = 1;
        for (int k = 0; k < 3; k++) if (fds[k] >= 0) close(fds[k]);
        for (int i = 0; i < c0->nassign; i++) {
            char* eq = strchr(c0->assign[i], '=');
            *eq = 0;
            var_set(c0->assign[i], eq + 1);
            *eq = '=';
        }
        return g_status;
    }
    if (pl->n == 1 && !pl->background && is_builtin(c0)) return run_builtin(c0);
    pid_t pids[MAX_CMDS];
    int npids = 0;
    int prev_read = -1;
    int failed = 0;
    job_t* job = g_job_control ? job_new(pl->text, pl->text_len) : 0;
    if (g_job_control && !job) { fputs("sh: too many jobs\n", stderr); return g_status = 1; }
    int flags = job ? MOS_SPAWN_PGROUP | (pl->background ? 0 : MOS_SPAWN_FOREGROUND) : 0;
    if (!job) bg_reap();
    for (int i = 0; i < pl->n; i++) {
        cmd_t* c = &pl->cmds[i];
        int fds[3] = {0, 1, 2};
        int to_close[5], ntc = 0;
        int pipefd[2] = {-1, -1};
        if (prev_read >= 0) { fds[0] = prev_read; to_close[ntc++] = prev_read; }
        if (i < pl->n - 1) {
            if (pipe2(pipefd, O_CLOEXEC)) { perror("pipe"); failed = 1; break; }
            fds[1] = pipefd[1];
            to_close[ntc++] = pipefd[1];
        }
        int rfds[3];
        int was1 = fds[1], was2 = fds[2];
        if (open_redir(c, rfds)) failed = 1;
        else
            for (int k = 0; k < 3; k++)
                if (rfds[k] >= 0) { fds[k] = rfds[k]; to_close[ntc++] = rfds[k]; }
        if (c->err_to_out) fds[2] = c->err_to_out == 2 ? was1 : fds[1];
        if (c->out_to_err) fds[1] = c->out_to_err == 2 ? was2 : fds[2];
        char path[256];
        int bi = !failed && c->argc && is_builtin(c);
        if (bi) {
            c->argv[c->argc] = 0;
            int mark = assign_temp(c);
            pid_t pid = fork_shell(fds, to_close, ntc, pipefd[0], job ? job->pgid : 0, job && !pl->background);
            if (pid == 0) {
                builtin(c);
                fflush(stdout);
                _exit(g_status);
            }
            var_restore(mark);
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
        if (!bi && !failed && (!c->argc || find_program(c->argv[0], path, sizeof path))) {
            if (c->argc) fprintf(stderr, "sh: %s: command not found\n", c->argv[0]);
            g_status = 127;
            failed = 1;
        }
        if (!bi && !failed) {
            c->argv[c->argc] = 0;
            fflush(stdout);
            int mark = assign_temp(c);
            pid_t pid = mos_spawn_group(path, c->argv, environ, fds, flags | MOS_SPAWN_INHERIT, job ? job->pgid : 0);
            var_restore(mark);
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
        if (npids) g_last_bg = pids[npids - 1];
        if (!job)
            for (int i = 0; i < npids; i++) bg_add(pids[i]);
        if (job && npids) printf("[%d] %d\n", (int)(job - g_jobs) + 1, pids[npids - 1]);
        else if (g_interactive) for (int i = 0; i < npids; i++) printf("[%d]\n", pids[i]);
        return failed ? g_status : (g_status = 0);
    }
    if (job) {
        int before = g_status;
        if (npids) job_foreground(job);
        if (failed) g_status = before; /* e.g. 127: a later command was not found */
    } else {
        for (int i = 0; i < npids; i++) {
            int st = 0;
            if (waitpid(pids[i], &st, 0) > 0 && i == npids - 1) wait_status(st);
        }
    }
    if (failed && g_status == 0) g_status = 1;
    return g_status;
}

/* Expands and runs the text of a simple command or a pipeline of them. */
static int run_simple(const char* text) {
    size_t mark = g_store_pos;
    pipeline_t* pl = malloc(sizeof *pl);
    if (!pl) { fputs("sh: out of memory\n", stderr); return g_status = 1; }
    const char* p = text;
    int substs = g_substs;
    int r = parse(&p, pl);
    if (r < 0) {
        if (g_parse_err != 2) fputs("sh: syntax error\n", stderr);
        g_status = g_parse_err == 2 ? 1 : 2;
    } else if (r == 0) {
        if (pl->n == 1 && pl->cmds[0].argc == 0 && substs == g_substs) g_status = 0;
        execute(pl);
    }
    free(pl);
    g_store_pos = mark;
    return g_status;
}

/* ------------------------------------------------------------ the parser for the tree */
typedef struct {
    const char* p;
    int err;        /* a syntax error (reported) */
    int incomplete; /* the text ended inside a command: more lines would complete it */
    int depth;      /* inside ( ): an unquoted ) ends a command */
    int quiet;      /* only checking whether the text is complete */
} ps_t;

static void ps_error(ps_t* s, const char* what) {
    if (s->err) return;
    s->err = 1;
    if (!*s->p) s->incomplete = 1;
    if (s->quiet) return;
    if (!*s->p) fputs("sh: syntax error: unexpected end of input\n", stderr);
    else {
        int n = 0;
        while (s->p[n] && !strchr(" \t\n", s->p[n]) && n < 20) n++;
        fprintf(stderr, "sh: syntax error near '%.*s'%s%s\n", n ? n : 1, s->p, what ? ": " : "", what ? what : "");
    }
}

/* Blanks, backslash-newlines and comments. */
static void skip_blank(ps_t* s) {
    for (;;) {
        if (*s->p == ' ' || *s->p == '\t' || *s->p == '\r') s->p++;
        else if (s->p[0] == '\\' && s->p[1] == '\n') s->p += 2;
        else if (*s->p == '#') { while (*s->p && *s->p != '\n') s->p++; }
        else return;
    }
}
static void skip_nl(ps_t* s) {
    for (;;) {
        skip_blank(s);
        if (*s->p != '\n') return;
        s->p++;
    }
}

/* The end of the word at p (quotes, $( ), ${ } and escapes inside), or 0 if a quote is open. */
static const char* word_end(const char* p, int depth) {
    while (*p && !strchr(" \t\r\n;&|<>", *p) && !(depth && *p == ')')) {
        if (*p == '\\') { if (!p[1]) return 0; p += 2; }
        else if (*p == '\'') { p = strchr(p + 1, '\''); if (!p) return 0; p++; }
        else if (*p == '"') {
            for (p++; *p && *p != '"'; p++) if (*p == '\\' && p[1]) p++;
            if (!*p) return 0;
            p++;
        }
        else if (*p == '$' && p[1] == '(') { const char* e = subst_end(p + 2); if (!e) return 0; p = e + 1; }
        else if (*p == '`') { const char* e = bq_end(p + 1); if (!e) return 0; p = e + 1; }
        else if (*p == '$' && p[1] == '{') { const char* e = brace_end(p + 2); if (!e) return 0; p = e + 1; }
        else p++;
    }
    return p;
}

/* Whether the reserved word w is next (followed by a delimiter). */
static int at_word(ps_t* s, const char* w) {
    size_t n = strlen(w);
    if (strncmp(s->p, w, n)) return 0;
    char c = s->p[n];
    return !c || strchr(" \t\r\n;&|<>()", c);
}
static int at_end_word(ps_t* s) { /* a word that ends a list */
    static const char* const ends[] = {"then", "else", "elif", "fi", "do", "done", "esac", "}", 0};
    for (int i = 0; ends[i]; i++)
        if (at_word(s, ends[i])) return 1;
    return (s->depth && *s->p == ')') || (s->p[0] == ';' && s->p[1] == ';');
}
static int expect_word(ps_t* s, const char* w) {
    skip_nl(s);
    if (at_word(s, w)) { s->p += strlen(w); return 1; }
    char what[32];
    snprintf(what, sizeof what, "expected '%s'", w);
    ps_error(s, what);
    return 0;
}

/* A copy of p..e with backslash-newlines (outside single quotes) removed. */
static char* copy_text(const char* p, const char* e) {
    char* t = malloc((size_t)(e - p) + 1);
    if (!t) return 0;
    size_t n = 0;
    int sq = 0, dq = 0;
    while (p < e) {
        if (*p == '\'' && !dq) sq = !sq;
        else if (*p == '"' && !sq) dq = !dq;
        else if (*p == '\\' && !sq && p + 1 < e) {
            if (p[1] == '\n') { p += 2; continue; }
            t[n++] = *p++;
        }
        t[n++] = *p++;
    }
    while (n && strchr(" \t\r", t[n - 1])) n--;
    t[n] = 0;
    return t;
}

/* Redirections and their words, up to the end of the command: the text, or 0 if none. */
static char* p_redirs(ps_t* s, int words_too) {
    const char* b = s->p;
    for (;;) {
        skip_blank(s);
        const char* q = s->p;
        if (q[0] == '2' && q[1] == '>') q += 2;
        else if (*q == '<' || *q == '>') q++;
        else if (words_too && *q && !strchr("\n;&|)", *q)) { /* an argument word */
            const char* e = word_end(q, s->depth);
            if (!e) { s->p += strlen(s->p); ps_error(s, 0); return 0; }
            if (e == q) { ps_error(s, 0); return 0; }
            s->p = e;
            continue;
        }
        else break;
        if (q[-1] == '>' && *q == '>') q++;
        if (*q == '&' && (q[1] == '1' || q[1] == '2')) { s->p = q + 2; continue; }
        s->p = q;
        skip_blank(s);
        const char* e = word_end(s->p, s->depth);
        if (!e || e == s->p) { if (!e) s->p += strlen(s->p); ps_error(s, "a file name expected"); return 0; }
        s->p = e;
    }
    return s->p > b ? copy_text(b, s->p) : 0;
}

static node_t* p_list(ps_t* s);
static node_t* p_command(ps_t* s);

/* if LIST then LIST [elif LIST then LIST]... [else LIST] fi; "if" already read. */
static node_t* p_if(ps_t* s) {
    node_t* n = new_node(N_IF);
    n->a = p_list(s);
    if (s->err || !expect_word(s, "then")) return n;
    n->b = p_list(s);
    if (s->err) return n;
    skip_nl(s);
    if (at_word(s, "elif")) { s->p += 4; n->c = p_if(s); return n; }
    if (at_word(s, "else")) { s->p += 4; n->c = p_list(s); if (s->err) return n; }
    expect_word(s, "fi");
    return n;
}

static node_t* p_compound(ps_t* s, int* is) {
    *is = 1;
    if (at_word(s, "if")) { s->p += 2; return p_if(s); }
    if (at_word(s, "while") || at_word(s, "until")) {
        node_t* n = new_node(N_WHILE);
        n->until = s->p[0] == 'u';
        s->p += 5;
        n->a = p_list(s);
        if (s->err || !expect_word(s, "do")) return n;
        n->b = p_list(s);
        if (!s->err) expect_word(s, "done");
        return n;
    }
    if (at_word(s, "for")) {
        node_t* n = new_node(N_FOR);
        s->p += 3;
        skip_blank(s);
        const char* b = s->p;
        while (isalnum((unsigned char)*s->p) || *s->p == '_') s->p++;
        if (!is_name(b, (size_t)(s->p - b))) { ps_error(s, "a name expected"); return n; }
        n->text = strndup(b, (size_t)(s->p - b));
        skip_nl(s);
        if (at_word(s, "in")) {
            s->p += 2;
            const char* w = s->p;
            for (;;) {
                skip_blank(s);
                if (!*s->p || strchr("\n;", *s->p)) break;
                const char* e = word_end(s->p, s->depth);
                if (!e) { s->p += strlen(s->p); ps_error(s, 0); return n; }
                if (e == s->p) { ps_error(s, 0); return n; }
                s->p = e;
            }
            n->words = copy_text(w, s->p);
            if (*s->p == ';') s->p++;
        } else if (*s->p == ';') s->p++;
        if (!expect_word(s, "do")) return n;
        n->a = p_list(s);
        if (!s->err) expect_word(s, "done");
        return n;
    }
    if (at_word(s, "case")) {
        node_t* n = new_node(N_CASE);
        s->p += 4;
        skip_blank(s);
        const char* e = word_end(s->p, s->depth);
        if (!e || e == s->p) { if (!e) s->p += strlen(s->p); ps_error(s, "a word expected"); return n; }
        n->text = copy_text(s->p, e);
        s->p = e;
        if (!expect_word(s, "in")) return n;
        node_t** tail = &n->a;
        for (;;) {
            skip_nl(s);
            if (at_word(s, "esac")) { s->p += 4; return n; }
            if (!*s->p) { ps_error(s, 0); return n; }
            if (*s->p == '(') s->p++;
            skip_blank(s);
            const char* b = s->p;
            for (;;) { /* PAT | PAT ... ) */
                skip_blank(s);
                const char* we = s->p;
                while (*we && !strchr(" \t\r\n;&|<>()", *we)) {
                    const char* x = word_end(we, 1);
                    if (!x) { s->p += strlen(s->p); ps_error(s, 0); return n; }
                    if (x == we) break;
                    we = x;
                }
                if (we == s->p) { ps_error(s, "a pattern expected"); return n; }
                s->p = we;
                skip_blank(s);
                if (*s->p == '|') { s->p++; continue; }
                if (*s->p == ')') break;
                ps_error(s, "')' expected");
                return n;
            }
            node_t* it = new_node(N_ITEM);
            it->text = copy_text(b, s->p);
            *tail = it;
            tail = &it->next;
            s->p++;
            int d = s->depth;
            s->depth = 0; /* in the body, ) is a word again */
            it->a = p_list(s);
            s->depth = d;
            if (s->err) return n;
            skip_nl(s);
            if (s->p[0] == ';' && s->p[1] == ';') { s->p += 2; continue; }
            if (at_word(s, "esac")) { s->p += 4; return n; }
            ps_error(s, "';;' expected");
            return n;
        }
    }
    if (at_word(s, "{")) {
        node_t* n = new_node(N_GROUP);
        s->p++;
        n->a = p_list(s);
        if (!s->err) expect_word(s, "}");
        return n;
    }
    if (*s->p == '(') {
        node_t* n = new_node(N_SUB);
        s->p++;
        s->depth++;
        n->a = p_list(s);
        s->depth--;
        if (s->err) return n;
        skip_nl(s);
        if (*s->p == ')') s->p++;
        else ps_error(s, "')' expected");
        return n;
    }
    *is = 0;
    return 0;
}

/* A command: compound (with redirections after it), a function definition or a simple one. */
static node_t* p_command(ps_t* s) {
    skip_blank(s);
    int is;
    node_t* n = p_compound(s, &is);
    if (is) {
        if (!s->err) n->redir = p_redirs(s, 0);
        return n;
    }
    /* NAME ( ) COMMAND */
    const char* q = s->p;
    while (isalnum((unsigned char)*q) || *q == '_' || *q == '-' || *q == '.') q++;
    const char* ne = q;
    while (*q == ' ' || *q == '\t') q++;
    if (ne > s->p && q[0] == '(') {
        const char* r = q + 1;
        while (*r == ' ' || *r == '\t') r++;
        if (*r == ')') {
            node_t* f = new_node(N_FUNC);
            f->text = strndup(s->p, (size_t)(ne - s->p));
            s->p = r + 1;
            skip_nl(s);
            f->a = p_command(s);
            if (!s->err && f->a && f->a->type == N_SIMPLE) ps_error(s, "a function body is a compound command");
            return f;
        }
    }
    if (at_end_word(s) || !*s->p || strchr("\n;&|)", *s->p)) { ps_error(s, 0); return 0; }
    const char* b = s->p;
    free(p_redirs(s, 1));
    if (s->err) return 0;
    node_t* c = new_node(N_SIMPLE);
    c->text = copy_text(b, s->p);
    return c;
}

/* [!] command [| command]... */
static node_t* p_pipe(ps_t* s) {
    node_t* n = new_node(N_PIPE);
    skip_blank(s);
    const char* b = s->p;
    if (at_word(s, "!")) { n->neg = 1; s->p++; skip_blank(s); b = s->p; }
    node_t** tail = &n->a;
    int simple = 1, k = 0;
    for (;;) {
        node_t* c = p_command(s);
        if (!c) break;
        *tail = c;
        tail = &c->next;
        k++;
        simple &= c->type == N_SIMPLE;
        if (s->err) break;
        skip_blank(s);
        if (s->p[0] == '|' && s->p[1] != '|') {
            s->p++;
            skip_nl(s);
            if (k == MAX_CMDS) { ps_error(s, "too many commands in a pipeline"); break; }
            continue;
        }
        break;
    }
    if (s->err) return n;
    n->src = copy_text(b, s->p);
    if (simple) { /* all of it as one text for parse() */
        size_t len = 1;
        for (node_t* c = n->a; c; c = c->next) len += strlen(c->text) + 3;
        n->text = malloc(len + 2);
        n->text[0] = 0;
        for (node_t* c = n->a; c; c = c->next) {
            if (c != n->a) strcat(n->text, " | ");
            strcat(n->text, c->text);
        }
    }
    return n;
}

/* pipeline [&& pipeline | || pipeline]... */
static node_t* p_andor(ps_t* s) {
    node_t* n = new_node(N_ANDOR);
    node_t** tail = &n->a;
    for (;;) {
        node_t* p = p_pipe(s);
        *tail = p;
        tail = &p->next;
        if (s->err) return n;
        skip_blank(s);
        if ((s->p[0] == '&' && s->p[1] == '&') || (s->p[0] == '|' && s->p[1] == '|')) {
            p->op = *s->p == '&' ? OP_AND : OP_OR;
            s->p += 2;
            skip_nl(s);
            continue;
        }
        return n;
    }
}

/* Items separated by ; & or newlines, up to a word that ends the list. */
static node_t* p_list(ps_t* s) {
    node_t* n = new_node(N_LIST);
    node_t** tail = &n->a;
    for (;;) {
        skip_nl(s);
        if (!*s->p || at_end_word(s)) break;
        node_t* it = p_andor(s);
        *tail = it;
        tail = &it->next;
        if (s->err) break;
        skip_blank(s);
        if (*s->p == '&' && s->p[1] != '&') { it->bg = 1; s->p++; continue; }
        if (*s->p == ';' && s->p[1] != ';') { s->p++; continue; }
        if (*s->p == '\n') continue;
        break;
    }
    if (!s->err && *s->p && !at_end_word(s) && *s->p != '\n') ps_error(s, 0);
    return n;
}

/* One line at the top: items up to a newline (compound commands may span lines). */
static node_t* p_line(ps_t* s) {
    node_t* n = new_node(N_LIST);
    node_t** tail = &n->a;
    for (;;) {
        skip_blank(s);
        if (!*s->p || *s->p == '\n') break;
        if (at_end_word(s) || *s->p == ')') { ps_error(s, 0); break; }
        node_t* it = p_andor(s);
        *tail = it;
        tail = &it->next;
        if (s->err) break;
        skip_blank(s);
        if (*s->p == '&' && s->p[1] != '&') { it->bg = 1; s->p++; continue; }
        if (*s->p == ';' && s->p[1] != ';') { s->p++; continue; }
        if (*s->p && *s->p != '\n') { ps_error(s, 0); break; }
    }
    if (*s->p == '\n') s->p++;
    return n;
}

/* Whether text is a complete command, or needs more lines (an open quote, compound command,
 * or a line ending in | && ||). */
static int text_incomplete(const char* text) {
    ps_t s = {text, 0, 0, 0, 1};
    for (;;) {
        skip_nl(&s);
        if (!*s.p) return 0;
        node_t* n = p_line(&s);
        node_free(n);
        if (s.err) return s.incomplete;
    }
}

/* ------------------------------------------------------------ running the tree */
static int exec_redir(node_t* n, int (*run)(node_t*));

/* A forked copy of the shell runs n; the parent waits (fg) or not. */
static int exec_forked(node_t* n, int bg, int (*run)(node_t*)) {
    job_t* job = g_job_control && !bg ? job_new(n->src ? n->src : "(...)", (int)strlen(n->src ? n->src : "(...)")) : 0;
    pid_t pid = fork_shell(0, 0, 0, -1, 0, job != 0);
    if (pid == 0) {
        if (bg && !g_job_control) { /* not stopped by ^C typed for the foreground */
            signal(SIGINT, SIG_IGN);
            signal(SIGQUIT, SIG_IGN);
        }
        run(n);
        fflush(stdout);
        _exit(g_status);
    }
    if (pid < 0) { perror("sh: fork"); if (job) job->used = 0; return g_status = 1; }
    if (bg) {
        g_last_bg = pid;
        if (!g_job_control) bg_add(pid);
        if (g_interactive) printf("[%d]\n", pid);
        return g_status = 0;
    }
    if (job) {
        job->pgid = pid;
        setpgid(pid, pid);
        tcsetpgrp(0, pid);
        job->pids[job->n++] = pid;
        job_foreground(job);
        return g_status;
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    wait_status(st);
    return g_status;
}

/* A pipeline with compound commands in it: each part in a forked shell. */
static int exec_pipe(node_t* n) {
    pid_t pids[MAX_CMDS];
    int np = 0, prev = -1;
    job_t* job = g_job_control ? job_new(n->src, (int)strlen(n->src)) : 0;
    for (node_t* c = n->a; c; c = c->next) {
        int fds[3] = {0, 1, 2}, pfd[2] = {-1, -1}, tc[2], ntc = 0;
        if (prev >= 0) { fds[0] = prev; tc[ntc++] = prev; }
        if (c->next) {
            if (pipe2(pfd, O_CLOEXEC)) { perror("pipe"); break; }
            fds[1] = pfd[1];
            tc[ntc++] = pfd[1];
        }
        pid_t pid = fork_shell(fds, tc, ntc, pfd[0], job ? job->pgid : 0, job != 0);
        if (pid == 0) {
            if (c->type == N_SIMPLE) run_simple(c->text);
            else exec_node(c);
            fflush(stdout);
            _exit(g_status);
        }
        for (int k = 0; k < ntc; k++) close(tc[k]);
        prev = pfd[0];
        if (pid < 0) { perror("sh: fork"); break; }
        pids[np++] = pid;
        if (job) {
            if (!job->pgid) job->pgid = pid;
            setpgid(pid, job->pgid);
            tcsetpgrp(0, job->pgid);
            job->pids[job->n++] = pid;
        }
    }
    if (prev >= 0) close(prev);
    if (job) {
        if (np) job_foreground(job);
        else job->used = 0;
        return g_status;
    }
    for (int i = 0; i < np; i++) {
        int st = 0;
        while (waitpid(pids[i], &st, 0) < 0 && errno == EINTR) {}
        if (i == np - 1) wait_status(st);
    }
    return g_status;
}

static int exec_list(node_t* n) {
    for (node_t* it = n->a; it && !STOPPED_FLOW(); it = it->next) {
        if (it->bg) {
            node_t* p = it->a;
            if (!p->next && p->text && !p->neg) { /* a pipeline of programs: a job */
                size_t len = strlen(p->text);
                char* t = malloc(len + 3);
                memcpy(t, p->text, len);
                memcpy(t + len, " &", 3);
                run_simple(t);
                free(t);
            } else {
                exec_forked(it, 1, exec_node);
            }
            continue;
        }
        exec_node(it);
    }
    return g_status;
}

static int exec_loop_end(void) { /* after a loop body: 1 to leave the loop */
    if (g_break) { g_break--; return 1; }
    if (g_continue) { if (--g_continue) return 1; }
    return g_return || g_sigint;
}

static int exec_body(node_t* n) {
    switch (n->type) {
    case N_GROUP: return exec_node(n->a);
    case N_SUB: return exec_forked(n->a, 0, exec_node);
    case N_IF:
        exec_node(n->a);
        if (STOPPED_FLOW()) return g_status;
        if (g_status == 0) return exec_node(n->b);
        if (n->c) return exec_node(n->c);
        return g_status = 0;
    case N_WHILE: {
        int status = 0;
        g_loop_depth++;
        for (;;) {
            exec_node(n->a);
            if (STOPPED_FLOW()) {
                if (exec_loop_end()) break;
                continue;
            }
            if ((g_status == 0) == n->until) break;
            exec_node(n->b);
            status = g_status;
            if (exec_loop_end()) break;
        }
        g_loop_depth--;
        return g_status = status;
    }
    case N_FOR: {
        int count = 0;
        char** w;
        if (n->words) w = expand_words(n->words, W_LIST, &count);
        else {
            count = g_nargs - 1;
            w = calloc(count + 1, sizeof *w);
            for (int i = 0; w && i < count; i++) w[i] = strdup(g_args[i + 1]);
        }
        if (!w) return g_status = 1;
        int status = 0;
        g_loop_depth++;
        for (int i = 0; i < count; i++) {
            var_set(n->text, w[i]);
            exec_node(n->a);
            status = g_status;
            if (exec_loop_end()) break;
        }
        g_loop_depth--;
        free_words(w);
        return g_status = status;
    }
    case N_CASE: {
        int k = 0;
        char** w = expand_words(n->text, W_ONE, &k);
        if (!w) return g_status = 1;
        const char* word = k ? w[0] : "";
        g_status = 0;
        for (node_t* it = n->a; it; it = it->next) {
            /* the patterns, split at unquoted | */
            const char* p = it->text;
            int match = 0;
            while (*p && !match) {
                const char* e = p;
                char q = 0;
                for (; *e; e++) {
                    if (q) { if (*e == q) q = 0; else if (q == '"' && *e == '\\' && e[1]) e++; }
                    else if (*e == '\'' || *e == '"') q = *e;
                    else if (*e == '\\' && e[1]) e++;
                    else if (*e == '|') break;
                }
                char* one = strndup(p, (size_t)(e - p));
                int pk = 0;
                char** pv = one ? expand_words(one, W_PATTERN, &pk) : 0;
                match = pv && fnmatch(pk ? pv[0] : "", word, 0) == 0;
                free_words(pv);
                free(one);
                p = *e ? e + 1 : e;
            }
            if (match) { exec_node(it->a); break; }
        }
        free_words(w);
        return g_status;
    }
    }
    return g_status;
}

static int exec_redir(node_t* n, int (*run)(node_t*)) {
    if (!n->redir) return run(n);
    size_t len = strlen(n->redir);
    char* t = malloc(len + 3);
    if (!t) return g_status = 1;
    memcpy(t, ": ", 2);
    memcpy(t + 2, n->redir, len + 1);
    size_t mark = g_store_pos;
    pipeline_t* pl = malloc(sizeof *pl);
    const char* p = t;
    int saved[3], ok = pl && parse(&p, pl) == 0 && redir_apply(&pl->cmds[0], saved) == 0;
    g_store_pos = mark;
    if (ok) {
        run(n);
        redir_restore(saved);
    } else g_status = 1;
    free(pl);
    free(t);
    return g_status;
}

static int exec_node(node_t* n) {
    if (!n) return g_status;
    switch (n->type) {
    case N_LIST: return exec_list(n);
    case N_ANDOR: {
        int op = OP_SEQ;
        for (node_t* p = n->a; p && !STOPPED_FLOW(); p = p->next) {
            if (op == OP_SEQ || (op == OP_AND ? g_status == 0 : g_status != 0)) exec_node(p);
            op = p->op;
        }
        return g_status;
    }
    case N_PIPE:
        if (n->text) run_simple(n->text);
        else if (!n->a->next) exec_node(n->a);
        else exec_pipe(n);
        if (n->neg) g_status = !g_status;
        return g_status;
    case N_SIMPLE: return run_simple(n->text);
    case N_FUNC:
        func_set(n->text, node_copy(n->a));
        return g_status = 0;
    default:
        return exec_redir(n, exec_body);
    }
}

/* Runs text, one line at a time (with aliases expanded as each line is read). */
static int run_units(const char* text, int aliases) {
    ps_t s = {text, 0, 0, 0, 0};
    for (;;) {
        skip_nl(&s);
        if (!*s.p || STOPPED_FLOW()) break;
        const char* b = s.p;
        if (aliases && g_nalias) { /* expand the line, then parse it again */
            ps_t q = s;
            q.quiet = 1;
            node_free(p_line(&q));
            if (!q.err) {
                size_t len = (size_t)(q.p - b);
                char* line = strndup(b, len);
                char* ex = malloc(2 * len + MAX_LINE);
                if (!line || !ex) { free(line); free(ex); return g_status = 1; }
                g_alias_len = 0;
                if (alias_expand(line, ex, (int)(2 * len + MAX_LINE), 0)) {
                    fputs("sh: line too long after aliases\n", stderr);
                    g_status = 2;
                } else {
                    ex[g_alias_len] = 0;
                    run_units(ex, 0);
                }
                free(line);
                free(ex);
                s.p = q.p;
                continue;
            }
        }
        node_t* n = p_line(&s);
        if (s.err) {
            node_free(n);
            return g_status = 2;
        }
        exec_node(n);
        node_free(n);
    }
    return g_status;
}
static int run_text(const char* text) { return run_units(text, 1); }

static int run_script(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) { fprintf(stderr, "sh: %s: %s\n", path, strerror(errno)); return 127; }
    fcntl(fileno(f), F_SETFD, FD_CLOEXEC);
    size_t n = 0, cap = 4096;
    char* text = malloc(cap);
    size_t r;
    while (text && (r = fread(text + n, 1, cap - n - 1, f)) > 0) {
        n += r;
        if (n == cap - 1) {
            char* t = realloc(text, cap * 2);
            if (!t) { free(text); text = 0; break; }
            text = t;
            cap *= 2;
        }
    }
    fclose(f);
    if (!text) { fputs("sh: out of memory\n", stderr); return 1; }
    text[n] = 0;
    run_text(text);
    free(text);
    return g_status;
}

/* How two typed lines join in the history: "; " unless the first ends where a command goes on. */
static const char* hist_joiner(const char* s) {
    size_t n = strlen(s);
    while (n && strchr(" \t", s[n - 1])) n--;
    if (!n) return " ";
    if (strchr("|&;({", s[n - 1])) return " ";
    static const char* const words[] = {"do", "then", "else", "in", 0};
    for (int i = 0; words[i]; i++) {
        size_t k = strlen(words[i]);
        if (n >= k && !strncmp(s + n - k, words[i], k) && (n == k || strchr(" \t;", s[n - k - 1]))) return " ";
    }
    return "; ";
}

int main(int argc, char** argv) {
    if (!getenv("PATH")) setenv("PATH", "/bin:/usr/bin", 1);
    g_args = g_arg0;
    if (argc > 2 && !strcmp(argv[1], "-c")) {
        if (argc > 3) g_args = argv + 3, g_nargs = argc - 3;
        return run_text(argv[2]);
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
    char* text = 0; /* lines read so far of an incomplete command */
    char* hist = 0; /* the same, joined into one line for the history */
    for (;;) {
        if (g_job_control) jobs_notify();
        if (g_exit_warned) g_exit_warned--; /* the warning holds for the next command only */
        if (g_interactive) {
            if (text) { strcpy(g_prompt, "> "); g_pw = 2; fputs(g_prompt, stdout); fflush(stdout); }
            else prompt();
        }
        g_line_cancel = 0;
        int n = read_line(line, sizeof line);
        if (n < 0) {
            if (text) { run_text(text); free(text); free(hist); text = hist = 0; } /* reports the error */
            if (g_eof_typed && exit_blocked()) { g_eof_typed = 0; continue; }
            break;
        }
        if (g_line_cancel) { free(text); free(hist); text = hist = 0; continue; }
        if (g_interactive) {
            char ex[MAX_LINE];
            int r = hist_expand(line, ex, sizeof ex);
            if (r < 0) { g_status = 1; free(text); free(hist); text = hist = 0; continue; }
            if (r > 0) { strcpy(line, ex); puts(line); fflush(stdout); }
        }
        size_t tl = text ? strlen(text) : 0, hl = hist ? strlen(hist) : 0, ll = strlen(line);
        char* t = realloc(text, tl + ll + 2);
        char* h = realloc(hist, hl + ll + 3);
        if (!t || !h) { fputs("sh: out of memory\n", stderr); break; }
        const char* j = hl ? hist_joiner(h) : "";
        if (tl) t[tl++] = '\n';
        memcpy(t + tl, line, ll + 1);
        if (!hl) h[0] = 0;
        strcat(h, j);
        strcat(h, line);
        text = t;
        hist = h;
        if (text_incomplete(text)) continue;
        if (g_interactive && hist[0]) hist_add(hist);
        g_sigint = 0;
        run_text(text);
        g_break = g_continue = g_return = 0;
        free(text);
        free(hist);
        text = hist = 0;
    }
    if (g_job_control) tcsetpgrp(0, g_orig_pgid);
    return g_status;
}
