/* MOS shell: line editing with history, quoting, $VAR expansion, pipes (|),
 * redirection (< > >>), background jobs (&), command lists (;), builtins and scripts.
 *   sh              interactive
 *   sh -c "cmd"     run one command line
 *   sh FILE         run a script */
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
#include <mos/mos.h>

#define MAX_LINE 1024
#define MAX_ARGS 64
#define MAX_CMDS 8
#define HIST 32

static int g_status;
static int g_interactive;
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
            if (len == 0) { out("\n"); mos_ioctl(0, MOS_TTY_SET_RAW, 0); return -1; }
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
} pipeline_t;

static char g_store[MAX_LINE * 4];
static size_t g_store_pos;

static char* store_begin(void) { return g_store + g_store_pos; }
static void store_char(char c) {
    if (g_store_pos < sizeof g_store - 1) g_store[g_store_pos++] = c;
}

static void expand_var(const char** p) {
    const char* s = *p + 1;
    char name[64];
    int n = 0;
    if (*s == '?') {
        char tmp[16];
        snprintf(tmp, sizeof tmp, "%d", g_status);
        for (char* t = tmp; *t; t++) store_char(*t);
        *p = s + 1;
        return;
    }
    int brace = *s == '{';
    if (brace) s++;
    while ((isalnum((unsigned char)*s) || *s == '_') && n < 63) name[n++] = *s++;
    name[n] = 0;
    if (brace && *s == '}') s++;
    if (n == 0) { store_char('$'); *p = *p + 1; return; }
    const char* v = getenv(name);
    if (v) while (*v) store_char(*v++);
    *p = s;
}

/* Parses one pipeline from *line (stops at ';' or end). Returns 0 ok, 1 empty, -1 error. */
static int parse(const char** line, pipeline_t* pl) {
    memset(pl, 0, sizeof *pl);
    const char* p = *line;
    cmd_t* c = &pl->cmds[0];
    pl->n = 1;
    char** redirect = 0;
    for (;;) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == ';' || *p == '#') break;
        if (*p == '|') {
            if (c->argc == 0 || pl->n == MAX_CMDS) return -1;
            c = &pl->cmds[pl->n++];
            p++;
            continue;
        }
        if (*p == '&') { pl->background = 1; p++; continue; }
        if (*p == '<') { redirect = &c->in; p++; continue; }
        if (*p == '>') {
            p++;
            c->append = 0;
            if (*p == '>') { c->append = 1; p++; }
            redirect = &c->out;
            continue;
        }
        char* word = store_begin();
        while (*p && !strchr(" \t|&;<>", *p)) {
            if (*p == '\'') {
                p++;
                while (*p && *p != '\'') store_char(*p++);
                if (*p) p++;
            } else if (*p == '"') {
                p++;
                while (*p && *p != '"') {
                    if (*p == '\\' && p[1]) { p++; store_char(*p++); }
                    else if (*p == '$') expand_var(&p);
                    else store_char(*p++);
                }
                if (*p) p++;
            } else if (*p == '\\' && p[1]) {
                p++;
                store_char(*p++);
            } else if (*p == '$') {
                expand_var(&p);
            } else if (*p == '~' && word == store_begin() && (p[1] == '/' || !p[1] || p[1] == ' ')) {
                const char* h = getenv("HOME");
                for (h = h ? h : "/"; *h; h++) store_char(*h);
                p++;
            } else {
                store_char(*p++);
            }
        }
        store_char(0);
        if (redirect) {
            *redirect = word;
            redirect = 0;
        } else if (c->argc < MAX_ARGS - 1) {
            c->argv[c->argc++] = word;
        }
    }
    if (*p == ';') p++;
    if (*p == '#') while (*p) p++;
    *line = p;
    if (redirect) return -1;
    if (pl->n == 1 && pl->cmds[0].argc == 0) return 1;
    for (int i = 0; i < pl->n; i++)
        if (pl->cmds[i].argc == 0) return -1;
    return 0;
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

static void help(void) {
    puts("MOS shell builtins:\n"
         "  cd [dir]  pwd  exit [code]  export NAME=VALUE  unset NAME  set  help  clear\n"
         "  run PROG [ARGS]   start a program detached in the background\n"
         "  source FILE       run a script in this shell\n"
         "Syntax: cmd args | cmd > file >> file < file & ; 'quotes' \"$VAR\" $? ~\n"
         "Programs in /bin: ls cat cp mv rm mkdir rmdir touch echo ps kill free meminfo cpuinfo uname\n"
         "                  sleep wc grep head env hexdump poweroff (and more: ls /bin)");
}

/* Returns 1 if handled as a builtin. */
static int builtin(cmd_t* c) {
    const char* n = c->argv[0];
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
        fflush(stdout);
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
    if (!strcmp(n, "source") || !strcmp(n, ".")) {
        g_status = c->argc > 1 ? run_script(c->argv[1]) : 1;
        return 1;
    }
    if (!strcmp(n, "run")) {
        if (c->argc < 2) { fputs("usage: run PROG [ARGS]\n", stderr); g_status = 1; return 1; }
        char path[256];
        if (find_program(c->argv[1], path, sizeof path)) {
            fprintf(stderr, "run: %s: not found\n", c->argv[1]);
            g_status = 127;
            return 1;
        }
        pid_t pid = mos_spawn(path, c->argv + 1, environ, 0, MOS_SPAWN_DETACH);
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
    for (int i = 0; i < pl->n; i++) {
        cmd_t* c = &pl->cmds[i];
        int fds[3] = {0, 1, 2};
        int to_close[4], ntc = 0;
        int pipefd[2] = {-1, -1};
        if (prev_read >= 0) { fds[0] = prev_read; to_close[ntc++] = prev_read; }
        if (i < pl->n - 1) {
            if (pipe(pipefd)) { perror("pipe"); failed = 1; break; }
            fds[1] = pipefd[1];
            to_close[ntc++] = pipefd[1];
        }
        if (c->in) {
            int fd = open(c->in, O_RDONLY);
            if (fd < 0) { fprintf(stderr, "sh: %s: %s\n", c->in, strerror(errno)); failed = 1; }
            else { fds[0] = fd; to_close[ntc++] = fd; }
        }
        if (c->out) {
            int fd = open(c->out, O_WRONLY | O_CREAT | (c->append ? O_APPEND : O_TRUNC), 0644);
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
            pid_t pid = mos_spawn(path, c->argv, environ, fds, pl->background ? MOS_SPAWN_DETACH : 0);
            if (pid < 0) {
                fprintf(stderr, "sh: %s: %s\n", c->argv[0], strerror(errno));
                failed = 1;
            } else {
                pids[npids++] = pid;
            }
        }
        for (int k = 0; k < ntc; k++) close(to_close[k]);
        prev_read = pipefd[0];
        if (failed) break;
    }
    if (prev_read >= 0) close(prev_read);
    if (pl->background) {
        for (int i = 0; i < npids; i++) printf("[%d]\n", pids[i]);
        return 0;
    }
    if (npids) mos_ioctl(0, MOS_TTY_SET_FG, pids[npids - 1]);
    for (int i = 0; i < npids; i++) {
        int st = 0;
        if (waitpid(pids[i], &st, 0) > 0 && i == npids - 1) {
            g_status = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
            if (WIFSIGNALED(st) && WTERMSIG(st) != SIGINT && WTERMSIG(st) != SIGPIPE)
                fprintf(stderr, "%s\n", strsignal_name(WTERMSIG(st)));
        }
    }
    mos_ioctl(0, MOS_TTY_SET_FG, 0);
    if (failed && g_status == 0) g_status = 1;
    return g_status;
}

static int run_line(const char* line) {
    const char* p = line;
    while (*p) {
        pipeline_t pl;
        g_store_pos = 0;
        int r = parse(&p, &pl);
        if (r < 0) {
            fputs("sh: syntax error\n", stderr);
            g_status = 2;
            return 2;
        }
        if (r == 0) execute(&pl);
    }
    return g_status;
}

static int run_script(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) { fprintf(stderr, "sh: %s: %s\n", path, strerror(errno)); return 127; }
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
    if (argc > 2 && !strcmp(argv[1], "-c")) return run_line(argv[2]);
    if (argc > 1) return run_script(argv[1]);
    g_interactive = isatty(0);
    char line[MAX_LINE];
    for (;;) {
        if (g_interactive) prompt();
        int n = read_line(line, sizeof line);
        if (n < 0) break;
        run_line(line);
    }
    return g_status;
}
