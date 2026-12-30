/* MOS terminal: runs a shell on a pseudo-terminal and renders its output (VT100 subset).
 * Drag with the left button to select text (also in the scrollback); Ctrl+Shift+C or
 * Ctrl+Insert copies it, Ctrl+Shift+V or Shift+Insert pastes the clipboard. */
#include <sys/ioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <pthread.h>
#include <mos/mos.h>
#include <mos/mosgui.h>

#define PAD 4
#define MAXC 200
#define MAXR 100
#define HIST 300

typedef struct { unsigned char ch; uint8_t fg; } cell;

static mgui_window* g_win;
static int g_cols = 80, g_rows = 25;
static cell g_screen[MAXR][MAXC];
static cell g_hist[HIST][MAXC];
static int g_hist_n, g_scroll;
static int g_cx, g_cy, g_fg = 7;
static int g_esc, g_par[8], g_npar;
static int g_master;
static pid_t g_child;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_in[65536];
static int g_in_len, g_eof;
static int g_dirty;
/* text: DejaVu Sans Mono (bitmap 8x16 font if it is missing); cell size in pixels */
#define MONO_PX 15
static mgui_font* g_font;
static int g_cw = 8, g_ch = 16;

static const uint32_t k_pal[16] = {0x1A1A1A, 0xE05050, 0x50C878, 0xE0D050, 0x5090E0, 0xC070D0, 0x40C8D8, 0xD8D8D8,
                                   0x707070, 0xFF7070, 0x70F098, 0xFFF070, 0x70B0FF, 0xE090F0, 0x60E8F8, 0xFFFFFF};
#define BG 0x101418
#define SEL_BG 0x31507A

/* Selection, in absolute lines: line L is g_hist[L % HIST] for L < g_hist_n, else
 * g_screen[L - g_hist_n]. Scrolling keeps a line's number, so a selection stays on its text. */
static int g_sel, g_sel_drag;           /* a selection exists / the button is down */
static int g_sa_l, g_sa_c, g_se_l, g_se_c; /* anchor and moving end (line, column) */

static cell* line_at(int l) {
    if (l < 0 || l < g_hist_n - HIST) return 0;
    if (l < g_hist_n) return g_hist[l % HIST];
    if (l - g_hist_n < g_rows) return g_screen[l - g_hist_n];
    return 0;
}

/* the selection's start and end, in order; the end column is inclusive */
static void sel_range(int* l0, int* c0, int* l1, int* c1) {
    if (g_sa_l < g_se_l || (g_sa_l == g_se_l && g_sa_c <= g_se_c)) {
        *l0 = g_sa_l; *c0 = g_sa_c; *l1 = g_se_l; *c1 = g_se_c;
    } else {
        *l0 = g_se_l; *c0 = g_se_c; *l1 = g_sa_l; *c1 = g_sa_c;
    }
}

static int selected(int l, int col) {
    if (!g_sel) return 0;
    int l0, c0, l1, c1;
    sel_range(&l0, &c0, &l1, &c1);
    if (l < l0 || l > l1) return 0;
    if (l == l0 && col < c0) return 0;
    if (l == l1 && col > c1) return 0;
    return 1;
}

static void clear_row(cell* r) {
    for (int i = 0; i < MAXC; i++) { r[i].ch = ' '; r[i].fg = 7; }
}

static void scroll_up(void) {
    memcpy(g_hist[g_hist_n % HIST], g_screen[0], sizeof g_screen[0]);
    g_hist_n++;
    memmove(g_screen[0], g_screen[1], sizeof(g_screen[0]) * (g_rows - 1));
    clear_row(g_screen[g_rows - 1]);
}

static void newline(void) {
    if (++g_cy >= g_rows) { scroll_up(); g_cy = g_rows - 1; }
}

static void csi(char f) {
    int p0 = g_npar ? g_par[0] : 0;
    switch (f) {
    case 'J':
        if (p0 == 2) { for (int r = 0; r < MAXR; r++) clear_row(g_screen[r]); g_cx = g_cy = 0; }
        else if (p0 == 0) {
            for (int c = g_cx; c < MAXC; c++) g_screen[g_cy][c].ch = ' ';
            for (int r = g_cy + 1; r < MAXR; r++) clear_row(g_screen[r]);
        }
        break;
    case 'K': for (int c = g_cx; c < MAXC; c++) g_screen[g_cy][c].ch = ' '; break;
    case 'H': case 'f':
        g_cy = (g_npar > 0 && g_par[0]) ? g_par[0] - 1 : 0;
        g_cx = (g_npar > 1 && g_par[1]) ? g_par[1] - 1 : 0;
        if (g_cy >= g_rows) g_cy = g_rows - 1;
        if (g_cx >= g_cols) g_cx = g_cols - 1;
        break;
    case 'A': g_cy -= p0 ? p0 : 1; if (g_cy < 0) g_cy = 0; break;
    case 'B': g_cy += p0 ? p0 : 1; if (g_cy >= g_rows) g_cy = g_rows - 1; break;
    case 'C': g_cx += p0 ? p0 : 1; if (g_cx >= g_cols) g_cx = g_cols - 1; break;
    case 'D': g_cx -= p0 ? p0 : 1; if (g_cx < 0) g_cx = 0; break;
    case 'm':
        if (!g_npar) g_fg = 7;
        for (int i = 0; i < g_npar; i++) {
            int v = g_par[i];
            if (v == 0 || v == 39) g_fg = 7;
            else if (v == 1 && g_fg < 8) g_fg += 8;
            else if (v >= 30 && v <= 37) g_fg = v - 30;
            else if (v >= 90 && v <= 97) g_fg = v - 90 + 8;
        }
        break;
    }
}

static void put(unsigned char c) {
    if (g_esc == 1) {
        g_esc = c == '[' ? 2 : 0;
        g_npar = 0;
        memset(g_par, 0, sizeof g_par);
        return;
    }
    if (g_esc == 2) {
        if (c >= '0' && c <= '9') {
            if (!g_npar) g_npar = 1;
            g_par[g_npar - 1] = g_par[g_npar - 1] * 10 + (c - '0');
        } else if (c == ';') {
            if (g_npar < 8) g_par[g_npar++] = 0;
        } else {
            csi((char)c);
            g_esc = 0;
        }
        return;
    }
    switch (c) {
    case 27: g_esc = 1; return;
    case '\r': g_cx = 0; return;
    case '\n': newline(); return;
    case 8: if (g_cx) g_cx--; return;
    case '\t': g_cx = (g_cx + 8) & ~7; if (g_cx >= g_cols) { g_cx = 0; newline(); } return;
    case 7: return;
    }
    if (c < 32) return;
    if (g_cx >= g_cols) { g_cx = 0; newline(); }
    g_screen[g_cy][g_cx].ch = c;
    g_screen[g_cy][g_cx].fg = (uint8_t)g_fg;
    g_cx++;
}

static void render(void) {
    mgui_canvas c = mgui_canvas_of(g_win);
    mgui_clear(&c, BG);
    int hist_rows = g_scroll < g_hist_n ? g_scroll : g_hist_n;
    for (int r = 0; r < g_rows; r++) {
        int src = r - hist_rows; /* negative: from history */
        int l = g_hist_n + src;
        cell* row = line_at(l);
        if (!row) continue;
        for (int col = 0; col < g_cols; col++) {
            unsigned char ch = row[col].ch;
            int x = PAD + col * g_cw, y = PAD + r * g_ch;
            if (selected(l, col)) mgui_fill_rect(&c, x, y, g_cw, g_ch, SEL_BG);
            if (ch == ' ') continue;
            uint32_t fg = k_pal[row[col].fg & 15];
            if (g_font && ch < 128) {
                char s[2] = {(char)ch, 0};
                mgui_draw_text(&c, g_font, x, y, s, fg);
            } else {
                mgui_char(&c, x + (g_cw - 8) / 2, y + (g_ch - 16) / 2, ch, fg, BG, 0); /* CP437 */
            }
        }
    }
    if (!g_scroll) mgui_fill_rect(&c, PAD + g_cx * g_cw, PAD + g_cy * g_ch + g_ch - 3, g_cw, 2, 0xD0D0D0);
    if (g_scroll) {
        mgui_font* ui = mgui_font_ui();
        mgui_draw_text(&c, ui, c.w - mgui_text_width(ui, "[scrollback]") - 6, 2, "[scrollback]", 0xE0D050);
    }
    mgui_present(g_win);
}

static void* reader(void* arg) {
    (void)arg;
    char buf[4096];
    for (;;) {
        ssize_t n = read(g_master, buf, sizeof buf);
        pthread_mutex_lock(&g_mu);
        if (n <= 0) {
            g_eof = 1;
            pthread_mutex_unlock(&g_mu);
            return 0;
        }
        if (g_in_len + n > (ssize_t)sizeof g_in) n = (ssize_t)sizeof g_in - g_in_len;
        memcpy(g_in + g_in_len, buf, (size_t)n);
        g_in_len += (int)n;
        pthread_mutex_unlock(&g_mu);
    }
}

static void send_str(const char* s) { write(g_master, s, strlen(s)); }

/* Ctrl+Shift+V (or Shift+Insert): type the clipboard text into the shell */
static void paste(void) {
    size_t n;
    int kind;
    char* t = mgui_clipboard_get(&n, &kind);
    if (!t) return;
    for (size_t i = 0; i < n; i++)
        if (t[i] == '\n') t[i] = '\r';
    for (size_t o = 0; o < n;) {
        ssize_t w = write(g_master, t + o, n - o);
        if (w <= 0) break;
        o += (size_t)w;
    }
    free(t);
    if (g_scroll) { g_scroll = 0; g_dirty = 1; }
}

/* the absolute line and column under a mouse position */
static void cell_at(int x, int y, int* l, int* col) {
    int r = (y - PAD) / g_ch, c = (x - PAD) / g_cw;
    if (y < PAD) r = 0;
    if (x < PAD) c = 0;
    if (r >= g_rows) r = g_rows - 1;
    if (c >= g_cols) c = g_cols - 1;
    int hist_rows = g_scroll < g_hist_n ? g_scroll : g_hist_n;
    *l = g_hist_n - hist_rows + r;
    *col = c;
}

static void mouse(const mos_event* e) {
    int l, col;
    cell_at(e->x, e->y, &l, &col);
    if (e->type == MOS_EV_MOUSE_DOWN && (e->button & MOS_BTN_LEFT)) {
        g_sel = 0;
        g_sel_drag = 1;
        g_sa_l = g_se_l = l;
        g_sa_c = g_se_c = col;
        g_dirty = 1;
    } else if (e->type == MOS_EV_MOUSE_MOVE && g_sel_drag) {
        if (!(e->button & MOS_BTN_LEFT)) { g_sel_drag = 0; return; }
        if (l != g_se_l || col != g_se_c) {
            g_se_l = l;
            g_se_c = col;
            g_sel = 1; /* a click alone selects nothing */
            g_dirty = 1;
        }
    } else if (e->type == MOS_EV_MOUSE_UP) {
        g_sel_drag = 0;
    }
}

/* Ctrl+Shift+C (or Ctrl+Insert): the selected text to the clipboard, rows ending in newlines,
 * trailing blanks dropped */
static void copy(void) {
    if (!g_sel) return;
    int l0, c0, l1, c1;
    sel_range(&l0, &c0, &l1, &c1);
    size_t cap = (size_t)(l1 - l0 + 1) * (MAXC + 1) + 1, n = 0;
    char* t = malloc(cap);
    if (!t) return;
    for (int l = l0; l <= l1; l++) {
        cell* row = line_at(l);
        int a = l == l0 ? c0 : 0, b = l == l1 ? c1 : g_cols - 1;
        size_t start = n;
        if (row)
            for (int c = a; c <= b; c++) t[n++] = (char)row[c].ch;
        while (n > start && t[n - 1] == ' ') n--;
        if (l < l1) t[n++] = '\n';
    }
    mgui_clipboard_set(t, n, MOS_CLIP_TEXT);
    free(t);
}

static void key(const mos_event* e) {
    char ch = (char)e->ch;
    if (((e->mods & (MOS_MOD_CTRL | MOS_MOD_SHIFT)) == (MOS_MOD_CTRL | MOS_MOD_SHIFT) && (e->key | 32) == 'c') ||
        ((e->mods & MOS_MOD_CTRL) && !(e->mods & MOS_MOD_SHIFT) && e->key == MOS_KEY_INSERT)) {
        copy();
        return;
    }
    if (((e->mods & (MOS_MOD_CTRL | MOS_MOD_SHIFT)) == (MOS_MOD_CTRL | MOS_MOD_SHIFT) && (e->key | 32) == 'v') ||
        ((e->mods & MOS_MOD_SHIFT) && e->key == MOS_KEY_INSERT)) {
        paste();
        return;
    }
    switch (e->key) {
    case MOS_KEY_UP: send_str("\033[A"); return;
    case MOS_KEY_DOWN: send_str("\033[B"); return;
    case MOS_KEY_RIGHT: send_str("\033[C"); return;
    case MOS_KEY_LEFT: send_str("\033[D"); return;
    case MOS_KEY_HOME: send_str("\033[H"); return;
    case MOS_KEY_END: send_str("\033[F"); return;
    case MOS_KEY_DELETE: send_str("\033[3~"); return;
    case MOS_KEY_PGUP: g_scroll += g_rows / 2; if (g_scroll > g_hist_n) g_scroll = g_hist_n; g_dirty = 1; return;
    case MOS_KEY_PGDN: g_scroll -= g_rows / 2; if (g_scroll < 0) g_scroll = 0; g_dirty = 1; return;
    }
    if (!ch) return;
    if (g_sel) { g_sel = 0; g_dirty = 1; }
    if (ch == '\n') ch = '\r';
    if (ch == 8) ch = 127;
    if (g_scroll) { g_scroll = 0; g_dirty = 1; }
    write(g_master, &ch, 1);
}

static void layout(int w, int h) {
    g_cols = (w - 2 * PAD) / g_cw;
    g_rows = (h - 2 * PAD) / g_ch;
    if (g_cols > MAXC) g_cols = MAXC;
    if (g_rows > MAXR) g_rows = MAXR;
    if (g_cols < 10) g_cols = 10;
    if (g_rows < 3) g_rows = 3;
    if (g_cy >= g_rows) {
        int shift = g_cy - g_rows + 1;
        for (int i = 0; i < shift; i++) scroll_up();
        g_cy = g_rows - 1;
    }
}

/* Tell the programs in the terminal its size (TIOCSWINSZ on the master: SIGWINCH to the job). */
static void report_size(void) {
    struct winsize w = {(unsigned short)g_rows, (unsigned short)g_cols, 0, 0};
    ioctl(g_master, TIOCSWINSZ, &w);
}

int main(int argc, char** argv) {
    for (int r = 0; r < MAXR; r++) clear_row(g_screen[r]);
    g_font = mgui_font_open(MGUI_FONT_MONO, MONO_PX);
    if (g_font) {
        g_cw = mgui_text_width(g_font, "M");
        g_ch = mgui_font_height(g_font);
    }
    mos_screen_info si;   /* fit the first monitor (a phone's screen is narrower than 80 columns) */
    if (mgui_screen(&si) == 0) {
        int sw = si.nscreens ? (int)si.screens[0].w : (int)si.width;
        int sh = si.nscreens ? (int)si.screens[0].h : (int)si.height;
        int maxc = (sw - 2 * PAD - 16) / g_cw, maxr = (sh - 2 * PAD - 80) / g_ch;
        if (g_cols > maxc) g_cols = maxc < 10 ? 10 : maxc;
        if (g_rows > maxr) g_rows = maxr < 3 ? 3 : maxr;
    }
    g_win = mgui_create("Terminal", -1, -1, g_cols * g_cw + 2 * PAD, g_rows * g_ch + 2 * PAD,
                        MOS_WIN_DECORATED | MOS_WIN_RESIZABLE);
    if (!g_win) { fprintf(stderr, "terminal: cannot create window\n"); return 1; }
    int fds[2];
    if (mos_pty_open(fds)) { perror("pty"); return 1; }
    g_master = fds[0];
    report_size();
    char* sh_argv[] = {"sh", 0};
    char** cmd = argc > 1 ? argv + 1 : sh_argv;
    int stdio_fds[3] = {fds[1], fds[1], fds[1]};
    char path[128];
    snprintf(path, sizeof path, "%s%s", cmd[0][0] == '/' ? "" : "/bin/", cmd[0]);
    g_child = mos_spawn(path, cmd, environ, stdio_fds, MOS_SPAWN_SETSID | MOS_SPAWN_CTTY);
    close(fds[1]);
    if (g_child < 0) { perror("spawn"); return 1; }
    pthread_t t;
    pthread_create(&t, 0, reader, 0);
    render();
    for (;;) {
        mos_event ev;
        int r = mgui_next_event(g_win, &ev, 15);
        if (r > 0) {
            switch (ev.type) {
            case MOS_EV_KEY_DOWN: key(&ev); break;
            case MOS_EV_MOUSE_DOWN: case MOS_EV_MOUSE_MOVE: case MOS_EV_MOUSE_UP: mouse(&ev); break;
            case MOS_EV_MOUSE_WHEEL:
                g_scroll -= ev.wheel * 3;
                if (g_scroll < 0) g_scroll = 0;
                if (g_scroll > g_hist_n) g_scroll = g_hist_n;
                g_dirty = 1;
                break;
            case MOS_EV_RESIZE:
                mgui_resize(g_win, (int)ev.w, (int)ev.h);
                layout((int)ev.w, (int)ev.h);
                report_size();
                g_dirty = 1;
                break;
            case MOS_EV_CLOSE:
                kill(g_child, SIGTERM);
                mgui_destroy(g_win);
                return 0;
            case MOS_EV_FOCUS: break;
            }
        }
        pthread_mutex_lock(&g_mu);
        if (g_in_len) {
            for (int i = 0; i < g_in_len; i++) put((unsigned char)g_in[i]);
            g_in_len = 0;
            g_dirty = 1;
        }
        int eof = g_eof;
        pthread_mutex_unlock(&g_mu);
        if (g_dirty) { render(); g_dirty = 0; }
        if (eof) break;
    }
    int st;
    waitpid(g_child, &st, 0);
    mgui_destroy(g_win);
    return 0;
}
