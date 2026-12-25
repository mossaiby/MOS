/* more: page through text on the terminal.
 *   more [FILE...]        (standard input without FILE)
 * The text is read into memory and cut into screen rows (long lines wrap; ANSI sequences
 * take no room). Moving forward prints the next rows below the old ones; moving back
 * clears the screen and draws a whole page. Keys come from standard input when files are
 * named, otherwise from standard error (the terminal when more ends a pipeline). */
#include <errno.h>
#include <fcntl.h>
#include <mos/mos.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static char* g_text;        /* all input */
static size_t g_len, g_cap;
static size_t* g_rows;      /* start offset of each screen row; g_rows[g_nrows] = g_len */
static int g_nrows, g_rcap;
static int g_lines = 24, g_cols = 80;
static int g_keyfd = 0;
static int g_was_raw = -1;

static void out(const char* s, size_t n) {
    while (n) {
        ssize_t w = write(1, s, n);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            return;
        }
        s += w;
        n -= (size_t)w;
    }
}
static void outs(const char* s) { out(s, strlen(s)); }

static void restore(void) {
    if (g_was_raw == 0) mos_ioctl(g_keyfd, MOS_TTY_SET_RAW, 0);
    g_was_raw = -1;
}
static void on_signal(int sig) {
    restore();
    signal(sig, SIG_DFL);
    raise(sig);
}

static int append(const char* p, size_t n) {
    if (g_len + n + 1 > g_cap) {
        size_t cap = g_cap ? g_cap : 65536;
        while (cap < g_len + n + 1) cap *= 2;
        char* t = realloc(g_text, cap);
        if (!t) return -1;
        g_text = t;
        g_cap = cap;
    }
    memcpy(g_text + g_len, p, n);
    g_len += n;
    g_text[g_len] = 0;
    return 0;
}

static int slurp(int fd) {
    char buf[4096];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n < 0 ? -1 : 0;
        if (append(buf, (size_t)n) < 0) return -1;
    }
}

static void add_row(size_t off) {
    if (g_nrows + 2 > g_rcap) {
        g_rcap = g_rcap ? g_rcap * 2 : 1024;
        g_rows = realloc(g_rows, (size_t)g_rcap * sizeof *g_rows);
        if (!g_rows) { fputs("more: out of memory\n", stderr); exit(1); }
    }
    g_rows[g_nrows++] = off;
}

/* Cut the text into rows of at most g_cols columns. */
static void layout(void) {
    size_t i = 0;
    g_nrows = 0;
    while (i < g_len) {
        add_row(i);
        int col = 0;
        while (i < g_len && g_text[i] != '\n') {
            unsigned char c = (unsigned char)g_text[i];
            if (c == 27 && i + 1 < g_len && g_text[i + 1] == '[') {   /* CSI: no width */
                size_t j = i + 2;
                while (j < g_len && ((unsigned char)g_text[j] < 0x40 || (unsigned char)g_text[j] > 0x7E)) j++;
                i = j < g_len ? j + 1 : j;
                continue;
            }
            int w = c == '\t' ? 8 - col % 8 : (c >= 0x80 && c < 0xC0) || c < 32 ? 0 : 1;
            if (col + w > g_cols) break;               /* wrap */
            col += w;
            i++;
        }
        if (i < g_len && g_text[i] == '\n') i++;
    }
    g_rows[g_nrows] = g_len;
}

/* Print row r (without its newline) and a newline. */
static void put_row(int r) {
    size_t a = g_rows[r], b = g_rows[r + 1];
    if (b > a && g_text[b - 1] == '\n') b--;
    /* tabs: expand, since terminals here may not */
    int col = 0;
    for (size_t i = a; i < b; i++) {
        char c = g_text[i];
        if (c == '\t') {
            int n = 8 - col % 8;
            out("        ", (size_t)n);
            col += n;
        } else {
            out(&c, 1);
            if (((unsigned char)c & 0xC0) != 0x80 && (unsigned char)c >= 32) col++;
        }
    }
    outs("\x1b[0m\n");
}

static int page(void) { return g_lines - 1 > 1 ? g_lines - 1 : 1; }

static void prompt(int bottom) {
    char s[64];
    if (bottom >= g_nrows) snprintf(s, sizeof s, "\x1b[7m--More--(END)\x1b[0m");
    else snprintf(s, sizeof s, "\x1b[7m--More--(%d%%)\x1b[0m", (int)((long)bottom * 100 / g_nrows));
    outs(s);
}
static void clear_prompt(void) { outs("\r\x1b[K"); }

/* Show rows [top, top + page) from a cleared screen. */
static void redraw(int top) {
    outs("\x1b[H\x1b[2J");
    for (int r = top; r < top + page() && r < g_nrows; r++) put_row(r);
}

static int key(void) {
    unsigned char c;
    for (;;) {
        ssize_t n = read(g_keyfd, &c, 1);
        if (n == 1) break;
        if (n < 0 && errno == EINTR) continue;
        return 'q';
    }
    if (c != 27) return c;
    unsigned char s[3];
    if (read(g_keyfd, &s[0], 1) != 1 || (s[0] != '[' && s[0] != 'O')) return 27;
    if (read(g_keyfd, &s[1], 1) != 1) return 27;
    switch (s[1]) {
    case 'A': return 'k';
    case 'B': return 'j';
    case 'H': return 'g';
    case 'F': return 'G';
    }
    if (s[1] >= '0' && s[1] <= '9') {
        if (read(g_keyfd, &s[2], 1) != 1 || s[2] != '~') return 27;
        switch (s[1]) {
        case '1': case '7': return 'g';
        case '4': case '8': return 'G';
        case '5': return 'b';
        case '6': return ' ';
        }
    }
    return 27;
}

/* Read a search string after '/' (echoed on the prompt line). */
static void read_pattern(char* buf, int cap) {
    int n = 0;
    clear_prompt();
    outs("/");
    for (;;) {
        int c = key();
        if (c == '\r' || c == '\n') break;
        if (c == 3 || c == 27) { n = 0; break; }
        if ((c == 127 || c == 8)) {
            if (n) { n--; outs("\b \b"); }
            continue;
        }
        if (c >= 32 && c < 127 && n < cap - 1) {
            char ch = (char)c;
            buf[n++] = ch;
            out(&ch, 1);
        }
    }
    buf[n] = 0;
}

static int row_has(int r, const char* pat) {
    size_t n = strlen(pat), b = g_rows[r + 1];
    for (size_t i = g_rows[r]; i + n <= b; i++)
        if (!memcmp(g_text + i, pat, n)) return 1;
    return 0;
}

static void help(void) {
    outs("\x1b[H\x1b[2J"
         "more keys:\n"
         "  Space f PgDn   next screen        b PgUp      previous screen\n"
         "  Enter j Down   next line          k Up        previous line\n"
         "  d              half screen down   u           half screen up\n"
         "  g Home         first line         G End       last screen\n"
         "  /TEXT          search             n           next match\n"
         "  q Q Ctrl+C     quit\n"
         "\nPress any key.");
    key();
}

static void pager(void) {
    int top = 0;                 /* first row on screen */
    int bottom;                  /* rows shown: [top, bottom) */
    char pat[128] = "";
    bottom = top + page() < g_nrows ? top + page() : g_nrows;
    for (int r = top; r < bottom; r++) put_row(r);
    if (bottom >= g_nrows) return;   /* fits on one screen */
    for (;;) {
        prompt(bottom);
        int c = key();
        int newtop = top;
        switch (c) {
        case 'q': case 'Q': case 3:
            clear_prompt();
            return;
        case ' ': case 'f': case 6:
            if (bottom >= g_nrows) { clear_prompt(); return; }
            newtop = bottom;
            break;
        case '\r': case '\n': case 'j': case 14:
            if (bottom >= g_nrows) continue;
            clear_prompt();
            put_row(bottom++);
            top = bottom - page() > 0 ? bottom - page() : 0;
            continue;
        case 'd': newtop = top + page() / 2; break;
        case 'b': case 2: newtop = top - page(); break;
        case 'k': case 16: newtop = top - 1; break;
        case 'u': newtop = top - page() / 2; break;
        case 'g': newtop = 0; break;
        case 'G': newtop = g_nrows - page(); break;
        case 'h': case '?': help(); redraw(top); continue;
        case '/': read_pattern(pat, sizeof pat); /* fallthrough */
        case 'n': {
            if (!pat[0]) continue;
            int r = top + 1;
            while (r < g_nrows && !row_has(r, pat)) r++;
            if (r >= g_nrows) {
                clear_prompt();
                outs("\x1b[7mPattern not found\x1b[0m ");
                key();
                clear_prompt();
                continue;
            }
            newtop = r;
            break;
        }
        default:
            continue;
        }
        if (newtop > g_nrows - page()) newtop = g_nrows - page();
        if (newtop < 0) newtop = 0;
        if (newtop == top && c != '/' && c != 'n') continue;
        clear_prompt();
        if (newtop >= top && newtop <= bottom) {
            /* forward: print the rows that are new */
            int end = newtop + page() < g_nrows ? newtop + page() : g_nrows;
            for (int r = bottom; r < end; r++) put_row(r);
            top = newtop;
            bottom = end;
        } else {
            top = newtop;
            redraw(top);
            bottom = top + page() < g_nrows ? top + page() : g_nrows;
        }
    }
}

int main(int argc, char** argv) {
    /* the terminal's size, else LINES and COLUMNS, else 24 x 80 */
    const char* e;
    struct winsize w = {0, 0, 0, 0};
    if (ioctl(1, TIOCGWINSZ, &w) < 0) ioctl(2, TIOCGWINSZ, &w);
    if (w.ws_row > 2) g_lines = w.ws_row;
    else if ((e = getenv("LINES")) && atoi(e) > 2) g_lines = atoi(e);
    if (w.ws_col > 10) g_cols = w.ws_col;
    else if ((e = getenv("COLUMNS")) && atoi(e) > 10) g_cols = atoi(e);
    int status = 0;
    int nfiles = argc - 1;
    if (nfiles == 0) {
        if (slurp(0) < 0) { perror("more: standard input"); return 1; }
    }
    for (int i = 1; i < argc; i++) {
        int fd = open(argv[i], O_RDONLY);
        if (fd < 0) {
            fprintf(stderr, "more: %s: %s\n", argv[i], strerror(errno));
            status = 1;
            continue;
        }
        if (nfiles > 1) {
            char head[300];
            snprintf(head, sizeof head, "%s::::::::::::::\n%s\n::::::::::::::\n", g_len ? "\n" : "", argv[i]);
            append(head, strlen(head));
        }
        if (slurp(fd) < 0) {
            fprintf(stderr, "more: %s: %s\n", argv[i], strerror(errno));
            status = 1;
        }
        close(fd);
    }
    if (!g_len) return status;
    if (!isatty(1)) {               /* not a terminal: copy */
        out(g_text, g_len);
        return status;
    }
    g_keyfd = nfiles ? 0 : 2;
    if (!isatty(g_keyfd)) {
        if (isatty(0)) g_keyfd = 0;
        else if (isatty(2)) g_keyfd = 2;
        else { out(g_text, g_len); return status; }
    }
    layout();
    g_was_raw = mos_ioctl(g_keyfd, MOS_TTY_GET_RAW, 0);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    if (g_was_raw == 0) mos_ioctl(g_keyfd, MOS_TTY_SET_RAW, 1);
    pager();
    restore();
    return status;
}
