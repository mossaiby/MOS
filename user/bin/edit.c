/* edit: a small full-screen text editor for the console and terminal windows.
 * Keys in the style of nano: arrows, Home/End, PgUp/PgDn, ^S save, ^Q quit, ^F find, ^G go to line,
 * ^K cut line, ^U paste. It draws with the escapes every MOS terminal knows (cursor position,
 * clear, erase line, SGR), takes its size from the terminal (TIOCGWINSZ) and redraws on SIGWINCH. */
#include <errno.h>
#include <fcntl.h>
#include <mos/mos.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define CTL(c) ((c) & 0x1f)
enum { K_UP = 1000, K_DOWN, K_LEFT, K_RIGHT, K_HOME, K_END, K_PGUP, K_PGDN, K_DEL, K_NONE, K_RESIZE };

typedef struct {
    char* s;
    int len, cap;
} Line;

static Line* g_l;
static int g_n, g_lcap;          /* lines; always at least one */
static int g_cy, g_cx;           /* cursor: line and byte offset */
static int g_want = -1;          /* screen column kept while moving up and down */
static int g_top, g_left;        /* first line and first screen column shown */
static int g_rows = 24, g_cols = 80;
static int g_dirty, g_quit_armed, g_cut_chain;
static char* g_name;
static char g_msg[160];
static char* g_clip;             /* cut lines, each ending in '\n' */
static size_t g_cliplen;
static int g_was_raw = -1;
static volatile sig_atomic_t g_resized;

static char* g_out;              /* one write per redraw */
static size_t g_olen, g_ocap;

static void* xrealloc(void* p, size_t n) {
    p = realloc(p, n ? n : 1);
    if (!p) { fputs("edit: out of memory\n", stderr); exit(1); }
    return p;
}

static void emit(const char* s, size_t n) {
    if (g_olen + n > g_ocap) {
        g_ocap = (g_olen + n) * 2 + 256;
        g_out = xrealloc(g_out, g_ocap);
    }
    memcpy(g_out + g_olen, s, n);
    g_olen += n;
}
static void emits(const char* s) { emit(s, strlen(s)); }
static void emitf(const char* f, ...) {
    char b[256];
    va_list ap;
    va_start(ap, f);
    int n = vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    emit(b, n < 0 ? 0 : (size_t)n < sizeof b ? (size_t)n : sizeof b - 1);
}
static void flush_out(void) {
    size_t o = 0;
    while (o < g_olen) {
        ssize_t w = write(1, g_out + o, g_olen - o);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) break;
        o += (size_t)w;
    }
    g_olen = 0;
}

static void status(const char* f, ...) {
    va_list ap;
    va_start(ap, f);
    vsnprintf(g_msg, sizeof g_msg, f, ap);
    va_end(ap);
}

/* ---- the text */
static void line_reserve(Line* l, int n) {
    if (n + 1 > l->cap) {
        l->cap = (n + 1) * 2;
        l->s = xrealloc(l->s, (size_t)l->cap);
    }
}

static void insert_line(int at, const char* s, int len) {
    if (g_n == g_lcap) {
        g_lcap = g_lcap ? g_lcap * 2 : 64;
        g_l = xrealloc(g_l, sizeof(Line) * (size_t)g_lcap);
    }
    memmove(g_l + at + 1, g_l + at, sizeof(Line) * (size_t)(g_n - at));
    Line* l = &g_l[at];
    l->s = NULL;
    l->len = l->cap = 0;
    line_reserve(l, len);
    memcpy(l->s, s, (size_t)len);
    l->len = len;
    l->s[len] = 0;
    g_n++;
}

static void delete_line(int at) {
    free(g_l[at].s);
    memmove(g_l + at, g_l + at + 1, sizeof(Line) * (size_t)(g_n - at - 1));
    g_n--;
    if (g_n == 0) insert_line(0, "", 0);
}

static void line_insert(Line* l, int at, const char* s, int n) {
    line_reserve(l, l->len + n);
    memmove(l->s + at + n, l->s + at, (size_t)(l->len - at + 1));
    memcpy(l->s + at, s, (size_t)n);
    l->len += n;
}

static void line_delete(Line* l, int at, int n) {
    memmove(l->s + at, l->s + at + n, (size_t)(l->len - at - n + 1));
    l->len -= n;
}

static int load(const char* path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        insert_line(0, "", 0);
        if (errno == ENOENT) { status("New file"); return 0; }
        return -1;
    }
    char* buf = NULL;
    size_t len = 0, cap = 0;
    for (;;) {
        if (len + 4096 > cap) buf = xrealloc(buf, cap = cap * 2 + 8192);
        ssize_t r = read(fd, buf + len, cap - len);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) { int e = errno; close(fd); free(buf); errno = e; return -1; }
        if (r == 0) break;
        len += (size_t)r;
    }
    close(fd);
    /* "a\nb\n" is the lines a, b and an empty last one: saving joins them with '\n' again */
    size_t s = 0;
    for (size_t i = 0; i < len; i++)
        if (buf[i] == '\n') {
            insert_line(g_n, buf + s, (int)(i - s));
            s = i + 1;
        }
    insert_line(g_n, buf + s, (int)(len - s));
    int n = g_n - (g_l[g_n - 1].len == 0);
    status("%d line%s", n, n == 1 ? "" : "s");
    free(buf);
    return 0;
}

static int save(void) {
    int fd = open(g_name, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        status("Cannot write %s: %s", g_name, strerror(errno));
        return -1;
    }
    if (g_l[g_n - 1].len) insert_line(g_n, "", 0);  /* a saved file ends with a newline */
    size_t bytes = 0;
    int ok = 1;
    for (int i = 0; i < g_n && ok; i++) {
        g_olen = 0;
        emit(g_l[i].s, (size_t)g_l[i].len);
        if (i + 1 < g_n) emit("\n", 1);
        size_t o = 0;
        while (o < g_olen && ok) {
            ssize_t w = write(fd, g_out + o, g_olen - o);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) ok = 0;
            else o += (size_t)w;
        }
        bytes += g_olen;
    }
    g_olen = 0;
    if (close(fd) < 0) ok = 0;
    if (!ok) {
        status("Error writing %s: %s", g_name, strerror(errno));
        return -1;
    }
    int n = g_n - (g_l[g_n - 1].len == 0);
    status("Wrote %d line%s, %lu bytes", n, n == 1 ? "" : "s", (unsigned long)bytes);
    g_dirty = 0;
    return 0;
}

/* ---- screen columns: a tab runs to the next multiple of 8; UTF-8 continuation bytes take none */
static int is_cont(unsigned char c) { return (c & 0xc0) == 0x80; }
static int width_at(unsigned char c, int col) { return c == '\t' ? 8 - col % 8 : is_cont(c) ? 0 : 1; }

static int col_of(const Line* l, int cx) {
    int col = 0;
    for (int i = 0; i < cx && i < l->len; i++) col += width_at((unsigned char)l->s[i], col);
    return col;
}

static int cx_of(const Line* l, int want) {
    int col = 0, i = 0;
    while (i < l->len) {
        int w = width_at((unsigned char)l->s[i], col);
        if (col + w > want && w) break;
        col += w;
        i++;
    }
    while (i < l->len && is_cont((unsigned char)l->s[i])) i++;
    return i;
}

/* ---- terminal */
static void query_size(void) {
    struct winsize w = {0, 0, 0, 0};
    const char* e;
    int r = 0, c = 0;
    if (ioctl(1, TIOCGWINSZ, &w) == 0 || ioctl(0, TIOCGWINSZ, &w) == 0) { r = w.ws_row; c = w.ws_col; }
    if (r <= 0 && (e = getenv("LINES"))) r = atoi(e);
    if (c <= 0 && (e = getenv("COLUMNS"))) c = atoi(e);
    g_rows = r >= 3 ? r : 24;
    g_cols = c >= 10 ? c : 80;
}

static void restore_terminal(void) {
    if (g_was_raw == 0) mos_ioctl(0, MOS_TTY_SET_RAW, 0);
    g_was_raw = -1;
    g_olen = 0;
    emitf("\x1b[0m\x1b[%d;1H\x1b[K", g_rows);
    flush_out();
}

static void on_signal(int sig) {
    restore_terminal();
    signal(sig, SIG_DFL);
    raise(sig);
}

static void on_winch(int sig) { (void)sig; g_resized = 1; }

static int read_byte(unsigned char* c) {
    for (;;) {
        ssize_t n = read(0, c, 1);
        if (n == 1) return 1;
        if (n < 0 && errno == EINTR) {
            if (g_resized) return -2;
            continue;
        }
        return -1;
    }
}

static int read_key(void) {
    unsigned char c, s[3];
    int r = read_byte(&c);
    if (r == -2) return K_RESIZE;
    if (r < 0) return CTL('q');            /* the terminal went away */
    if (c != 27) return c;
    if (read_byte(&s[0]) != 1 || (s[0] != '[' && s[0] != 'O')) return K_NONE;
    if (read_byte(&s[1]) != 1) return K_NONE;
    switch (s[1]) {
    case 'A': return K_UP;
    case 'B': return K_DOWN;
    case 'C': return K_RIGHT;
    case 'D': return K_LEFT;
    case 'H': return K_HOME;
    case 'F': return K_END;
    }
    if (s[1] < '0' || s[1] > '9') return K_NONE;
    if (read_byte(&s[2]) != 1) return K_NONE;
    while (s[2] != '~' && s[2] >= '0' && s[2] <= ';')   /* modifiers such as ESC [ 1 ; 5 C */
        if (read_byte(&s[2]) != 1) return K_NONE;
    if (s[2] != '~') return K_NONE;
    switch (s[1]) {
    case '1': case '7': return K_HOME;
    case '4': case '8': return K_END;
    case '3': return K_DEL;
    case '5': return K_PGUP;
    case '6': return K_PGDN;
    }
    return K_NONE;
}

/* ---- drawing */
static int text_rows(void) { return g_rows - 1; }

static void scroll_to_cursor(void) {
    if (g_cy < g_top) g_top = g_cy;
    if (g_cy >= g_top + text_rows()) g_top = g_cy - text_rows() + 1;
    int col = col_of(&g_l[g_cy], g_cx);
    if (col < g_left) g_left = col;
    if (col >= g_left + g_cols) g_left = col - g_cols + 1;
}

static void draw_line(const Line* l) {
    int col = 0, shown = 0, lead_shown = 0;
    for (int i = 0; i < l->len; i++) {
        unsigned char c = (unsigned char)l->s[i];
        int w = width_at(c, col);
        if (c == '\t') {
            for (int k = 0; k < w; k++, col++)
                if (col >= g_left && shown < g_cols) { emit(" ", 1); shown++; }
            continue;
        }
        if (w == 0) {                       /* the rest of a character shown or not */
            if (lead_shown) emit((const char*)&c, 1);
            continue;
        }
        lead_shown = col >= g_left && shown < g_cols;
        if (lead_shown) {
            if (c < 32 || c == 127) emit("?", 1);
            else emit((const char*)&c, 1);
            shown++;
        } else if (shown >= g_cols) {
            break;
        }
        col++;
    }
}

static void draw_status(const char* text) {
    char b[512];
    int n = snprintf(b, sizeof b, "%s", text);
    if (n > g_cols - 1) n = g_cols - 1;   /* never the last cell: it would scroll the screen */
    emitf("\x1b[%d;1H\x1b[7m", g_rows);
    emit(b, (size_t)n);
    for (; n < g_cols - 1; n++) emit(" ", 1);
    emits("\x1b[0m");
}

static void redraw(void) {
    scroll_to_cursor();
    g_olen = 0;
    for (int r = 0; r < text_rows(); r++) {
        emitf("\x1b[%d;1H", r + 1);
        int i = g_top + r;
        if (i < g_n) draw_line(&g_l[i]);
        else emits("~");
        emits("\x1b[K");
    }
    char st[512];
    if (g_msg[0]) {
        snprintf(st, sizeof st, " %s", g_msg);
    } else {
        char left[256];
        snprintf(left, sizeof left, " %s%s", g_name ? g_name : "[new]", g_dirty ? " [modified]" : "");
        snprintf(st, sizeof st, "%-*s  %d,%d  ^S save ^Q quit ^F find ^G line ^K cut ^U paste",
                 g_cols > 70 ? g_cols - 62 : 1, left, g_cy + 1, col_of(&g_l[g_cy], g_cx) + 1);
    }
    draw_status(st);
    emitf("\x1b[%d;%dH", g_cy - g_top + 1, col_of(&g_l[g_cy], g_cx) - g_left + 1);
    flush_out();
}

/* A one-line question on the status line; returns a malloc'd answer, or NULL when cancelled. */
static char* prompt(const char* q, const char* initial) {
    size_t cap = 128, len = 0;
    char* a = xrealloc(NULL, cap);
    a[0] = 0;
    if (initial) {
        len = strlen(initial);
        if (len + 1 > cap) a = xrealloc(a, cap = len + 1);
        memcpy(a, initial, len + 1);
    }
    for (;;) {
        char st[512];
        size_t ql = strlen(q);
        size_t room = (size_t)g_cols > ql + 3 ? (size_t)g_cols - ql - 3 : 1;
        const char* tail = len > room ? a + len - room : a;
        snprintf(st, sizeof st, " %s%s", q, tail);
        g_olen = 0;
        draw_status(st);
        int x = 2 + (int)ql + (int)strlen(tail);
        emitf("\x1b[%d;%dH", g_rows, x < g_cols ? x : g_cols - 1);
        flush_out();
        int k = read_key();
        if (k == K_RESIZE) {
            g_resized = 0;
            query_size();
            redraw();
        } else if (k == '\r' || k == '\n') {
            return a;
        } else if (k == 27 || k == CTL('c') || k == CTL('q') || k == K_NONE) {
            free(a);
            return NULL;
        } else if (k == 127 || k == CTL('h')) {
            while (len && is_cont((unsigned char)a[len - 1])) len--;
            if (len) len--;
            a[len] = 0;
        } else if (k >= 32 && k < 256 && k != 127) {
            if (len + 2 > cap) a = xrealloc(a, cap *= 2);
            a[len++] = (char)k;
            a[len] = 0;
        }
    }
}

/* ---- commands */
static void move_to(int cy, int cx) {
    g_cy = cy < 0 ? 0 : cy >= g_n ? g_n - 1 : cy;
    g_cx = cx < 0 ? 0 : cx > g_l[g_cy].len ? g_l[g_cy].len : cx;
}

static void vertical(int by) {
    if (g_want < 0) g_want = col_of(&g_l[g_cy], g_cx);
    int cy = g_cy + by;
    cy = cy < 0 ? 0 : cy >= g_n ? g_n - 1 : cy;
    g_cy = cy;
    g_cx = cx_of(&g_l[g_cy], g_want);
}

static void insert_char(char c) {
    line_insert(&g_l[g_cy], g_cx, &c, 1);
    g_cx++;
    g_dirty = 1;
}

static void newline(void) {
    Line* l = &g_l[g_cy];
    insert_line(g_cy + 1, l->s + g_cx, l->len - g_cx);
    l = &g_l[g_cy];               /* insert_line may move the array */
    l->len = g_cx;
    l->s[g_cx] = 0;
    g_cy++;
    g_cx = 0;
    g_dirty = 1;
}

static void backspace(void) {
    if (g_cx > 0) {
        int at = g_cx - 1;
        while (at > 0 && is_cont((unsigned char)g_l[g_cy].s[at])) at--;
        line_delete(&g_l[g_cy], at, g_cx - at);
        g_cx = at;
    } else if (g_cy > 0) {
        Line* p = &g_l[g_cy - 1];
        int at = p->len;
        line_insert(p, at, g_l[g_cy].s, g_l[g_cy].len);
        delete_line(g_cy);
        g_cy--;
        g_cx = at;
    } else {
        return;
    }
    g_dirty = 1;
}

static void delete_forward(void) {
    Line* l = &g_l[g_cy];
    if (g_cx < l->len) {
        int end = g_cx + 1;
        while (end < l->len && is_cont((unsigned char)l->s[end])) end++;
        line_delete(l, g_cx, end - g_cx);
    } else if (g_cy + 1 < g_n) {
        line_insert(l, l->len, g_l[g_cy + 1].s, g_l[g_cy + 1].len);
        delete_line(g_cy + 1);
    } else {
        return;
    }
    g_dirty = 1;
}

static void cut_line(void) {
    if (!g_cut_chain) g_cliplen = 0;
    Line* l = &g_l[g_cy];
    g_clip = xrealloc(g_clip, g_cliplen + (size_t)l->len + 1);
    memcpy(g_clip + g_cliplen, l->s, (size_t)l->len);
    g_cliplen += (size_t)l->len;
    g_clip[g_cliplen++] = '\n';
    if (g_cy == g_n - 1) {        /* the last line (after the final newline) stays, empty */
        l->len = 0;
        l->s[0] = 0;
    } else {
        delete_line(g_cy);
    }
    g_cx = 0;
    g_dirty = 1;
}

static void paste(void) {
    size_t s = 0;
    for (size_t i = 0; i < g_cliplen; i++)
        if (g_clip[i] == '\n') {
            insert_line(g_cy, g_clip + s, (int)(i - s));
            g_cy++;
            s = i + 1;
        }
    g_cx = 0;
    if (g_cliplen) g_dirty = 1;
}

static void find(void) {
    static char* last;
    char* q = prompt(last ? "Find (Enter: again): " : "Find: ", NULL);
    if (!q) { status("Cancelled"); return; }
    if (!q[0] && last) {
        free(q);
        q = strdup(last);
    }
    if (!q[0]) { free(q); return; }
    free(last);
    last = q;
    for (int k = 0; k <= g_n; k++) {
        int i = (g_cy + k) % g_n;
        const char* from = g_l[i].s + (k == 0 ? (g_cx < g_l[i].len ? g_cx + 1 : g_l[i].len) : 0);
        const char* hit = strstr(from, q);
        if (k == g_n && hit && hit - g_l[i].s > g_cx) hit = NULL;
        if (hit) {
            if (k && i <= g_cy) status("Search wrapped");
            g_cy = i;
            g_cx = (int)(hit - g_l[i].s);
            return;
        }
    }
    status("\"%s\" not found", q);
}

static void goto_line(void) {
    char* a = prompt("Go to line: ", NULL);
    if (!a) { status("Cancelled"); return; }
    if (a[0]) move_to(atoi(a) - 1, 0);
    free(a);
}

static int do_save(void) {
    if (!g_name) {
        char* a = prompt("Save as: ", NULL);
        if (!a || !a[0]) { free(a); status("Not saved"); return -1; }
        g_name = a;
    }
    return save();
}

int main(int argc, char** argv) {
    int start = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '+' && argv[i][1]) start = atoi(argv[i] + 1);
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            puts("usage: edit [+LINE] [FILE]");
            return 0;
        } else if (!g_name) g_name = strdup(argv[i]);
        else { fputs("usage: edit [+LINE] [FILE]\n", stderr); return 2; }
    }
    if (!isatty(0)) {
        fputs("edit: standard input is not a terminal\n", stderr);
        return 1;
    }
    if (g_name) {
        if (load(g_name) < 0) { fprintf(stderr, "edit: %s: %s\n", g_name, strerror(errno)); return 1; }
    } else {
        insert_line(0, "", 0);
        status("New buffer: ^S asks for a name");
    }
    if (start > 0) move_to(start - 1, 0);

    query_size();
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_winch;      /* no SA_RESTART: a resize interrupts the read and redraws */
    sigaction(SIGWINCH, &sa, NULL);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    g_was_raw = mos_ioctl(0, MOS_TTY_GET_RAW, 0);
    if (g_was_raw == 0) mos_ioctl(0, MOS_TTY_SET_RAW, 1);
    g_olen = 0;
    emits("\x1b[0m\x1b[H\x1b[2J");

    for (;;) {
        redraw();
        int k = read_key();
        if (k == K_RESIZE) {
            g_resized = 0;
            query_size();
            emits("\x1b[H\x1b[2J");
            continue;
        }
        g_msg[0] = 0;
        if (k != K_UP && k != K_DOWN && k != K_PGUP && k != K_PGDN) g_want = -1;
        int chain = k == CTL('k');
        if (k != CTL('q') && k != CTL('x')) g_quit_armed = 0;
        switch (k) {
        case K_UP: vertical(-1); break;
        case K_DOWN: vertical(1); break;
        case K_PGUP: vertical(-(text_rows() - 1)); break;
        case K_PGDN: vertical(text_rows() - 1); break;
        case K_LEFT:
            if (g_cx > 0) {
                g_cx--;
                while (g_cx > 0 && is_cont((unsigned char)g_l[g_cy].s[g_cx])) g_cx--;
            } else if (g_cy > 0) {
                g_cy--;
                g_cx = g_l[g_cy].len;
            }
            break;
        case K_RIGHT:
            if (g_cx < g_l[g_cy].len) {
                g_cx++;
                while (g_cx < g_l[g_cy].len && is_cont((unsigned char)g_l[g_cy].s[g_cx])) g_cx++;
            } else if (g_cy + 1 < g_n) {
                g_cy++;
                g_cx = 0;
            }
            break;
        case K_HOME: case CTL('a'): g_cx = 0; break;
        case K_END: case CTL('e'): g_cx = g_l[g_cy].len; break;
        case K_DEL: delete_forward(); break;
        case 127: case CTL('h'): backspace(); break;
        case '\r': case '\n': newline(); break;
        case CTL('s'): case CTL('o'): do_save(); break;
        case CTL('f'): case CTL('w'): find(); break;
        case CTL('g'): goto_line(); break;
        case CTL('k'): cut_line(); break;
        case CTL('u'): paste(); break;
        case CTL('l'): emits("\x1b[H\x1b[2J"); break;
        case CTL('q'): case CTL('x'):
            if (g_dirty && !g_quit_armed) {
                status("Unsaved changes: ^S saves, ^Q again quits without saving");
                g_quit_armed = 1;
                break;
            }
            restore_terminal();
            return 0;
        default:
            if (k == '\t' || (k >= 32 && k < 256 && k != 127)) insert_char((char)k);
            break;
        }
        g_cut_chain = chain;
    }
}
