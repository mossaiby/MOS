/* MOS terminal: runs a shell on a pseudo-terminal and renders its output (VT100 subset). */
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
        cell* row;
        if (src < 0) {
            int h = g_hist_n + src;
            if (h < 0 || h < g_hist_n - HIST) continue;
            row = g_hist[h % HIST];
        } else {
            row = g_screen[src];
        }
        for (int col = 0; col < g_cols; col++) {
            unsigned char ch = row[col].ch;
            if (ch == ' ') continue;
            int x = PAD + col * g_cw, y = PAD + r * g_ch;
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

static void key(const mos_event* e) {
    char ch = (char)e->ch;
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
    case MOS_KEY_PGUP: g_scroll += g_rows / 2; if (g_scroll > g_hist_n) g_scroll = g_hist_n; g_dirty = 1; return;
    case MOS_KEY_PGDN: g_scroll -= g_rows / 2; if (g_scroll < 0) g_scroll = 0; g_dirty = 1; return;
    }
    if (!ch) return;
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

int main(int argc, char** argv) {
    for (int r = 0; r < MAXR; r++) clear_row(g_screen[r]);
    g_font = mgui_font_open(MGUI_FONT_MONO, MONO_PX);
    if (g_font) {
        g_cw = mgui_text_width(g_font, "M");
        g_ch = mgui_font_height(g_font);
    }
    g_win = mgui_create("Terminal", -1, -1, g_cols * g_cw + 2 * PAD, g_rows * g_ch + 2 * PAD,
                        MOS_WIN_DECORATED | MOS_WIN_RESIZABLE);
    if (!g_win) { fprintf(stderr, "terminal: cannot create window\n"); return 1; }
    int fds[2];
    if (mos_pty_open(fds)) { perror("pty"); return 1; }
    g_master = fds[0];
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
            case MOS_EV_MOUSE_WHEEL:
                g_scroll -= ev.wheel * 3;
                if (g_scroll < 0) g_scroll = 0;
                if (g_scroll > g_hist_n) g_scroll = g_hist_n;
                g_dirty = 1;
                break;
            case MOS_EV_RESIZE:
                mgui_resize(g_win, (int)ev.w, (int)ev.h);
                layout((int)ev.w, (int)ev.h);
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
