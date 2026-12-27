/* MOS shell: line editing with history, quoting, $VAR and $(command) expansion, wildcards
 * (* ? [...]), pipes (|), redirection (< > >>), command lists (; && ||), builtins and scripts. Interactive shells run
 * every pipeline as a job in its own process group: & ^Z jobs fg bg wait kill %N.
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
#include <mos/mos.h>

#define MAX_LINE 1024
#define MAX_ARGS 256
#define MAX_CMDS 8
#define HIST 32

static int g_status;
static char** g_args; /* positional parameters: g_args[0] is $0, then $1 ... */
static int g_nargs = 1;
static char* g_arg0[] = {(char*)"sh", 0};
static int g_interactive;
static int g_eof_typed; /* ^D, as opposed to a terminal that went away */
static char* g_hist[HIST];
static int g_hist_n;

/* ------------------------------------------------------------ line editor */
static void out(const char* s) { write(1, s, strlen(s)); }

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
    printf("\033[92m%s@mos\033[0m:\033[94m%s\033[0m%c ", user, cwd, root ? '#' : '$');
    fflush(stdout);
}

/* Returns length, or -1 on EOF. */
static int read_line(char* buf, int cap) {
    if (!g_interactive) {
        if (!fgets(buf, cap, stdin)) return -1;
        int n = (int)strlen(buf);
        while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
        return n;
    }
    mos_ioctl(0, MOS_TTY_SET_RAW, 1);
    int len = 0, hpos = g_hist_n;
    buf[0] = 0;
    for (;;) {
        char c;
        if (read(0, &c, 1) != 1) { mos_ioctl(0, MOS_TTY_SET_RAW, 0); return -1; }
        if (c == '\r' || c == '\n') {
            out("\n");
            break;
        } else if (c == 127 || c == 8) {
            if (len) { len--; out("\b \b"); }
        } else if (c == 3) { /* ^C */
            out("^C\n");
            len = 0;
            break;
        } else if (c == 4) { /* ^D */
            if (len == 0) { g_eof_typed = 1; out("\n"); mos_ioctl(0, MOS_TTY_SET_RAW, 0); return -1; }
        } else if (c == 21) { /* ^U */
            while (len) { len--; out("\b \b"); }
        } else if (c == 27) { /* ESC [ A/B: history */
            char s[2];
            if (read(0, &s[0], 1) != 1 || s[0] != '[' || read(0, &s[1], 1) != 1) continue;
            int np = hpos;
            if (s[1] == 'A' && hpos > 0) np = hpos - 1;
            else if (s[1] == 'B' && hpos < g_hist_n) np = hpos + 1;
            else continue;
            while (len) { len--; out("\b \b"); }
            hpos = np;
            if (hpos < g_hist_n) {
                strncpy(buf, g_hist[hpos], cap - 1);
                buf[cap - 1] = 0;
                len = (int)strlen(buf);
                write(1, buf, len);
            }
        } else if ((unsigned char)c >= 32 && len < cap - 1) {
            buf[len++] = c;
            write(1, &c, 1);
        }
    }
    buf[len] = 0;
    mos_ioctl(0, MOS_TTY_SET_RAW, 0);
    if (len && (g_hist_n == 0 || strcmp(g_hist[g_hist_n - 1], buf))) {
        if (g_hist_n == HIST) {
            free(g_hist[0]);
            memmove(g_hist, g_hist + 1, sizeof(char*) * (HIST - 1));
            g_hist_n--;
        }
        g_hist[g_hist_n++] = strdup(buf);
    }
    return len;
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
    if (!stopped || g_exit_warned) return 0;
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
        if (g_job_control) tcsetpgrp(0, g_orig_pgid);
        exit(c->argc > 1 ? atoi(c->argv[1]) : g_status);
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

static int execute(pipeline_t* pl) {
    if (pl->n == 1 && !pl->cmds[0].in && !pl->cmds[0].out && builtin(&pl->cmds[0])) return g_status;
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
        if (!failed && find_program(c->argv[0], path, sizeof path)) {
            fprintf(stderr, "sh: %s: command not found\n", c->argv[0]);
            g_status = 127;
            failed = 1;
        }
        if (!failed) {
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
    if (g_interactive) job_control_init();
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
        run_line(line);
    }
    if (g_job_control) tcsetpgrp(0, g_orig_pgid);
    return g_status;
}
