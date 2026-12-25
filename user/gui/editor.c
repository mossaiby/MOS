/* MOS text editor.
 *
 * Text is UTF-8; the cursor moves by characters, and tabs show as 4 columns.
 * Keys: arrows, Home/End, PgUp/PgDn, Ctrl+Home/End; Shift with any of them selects.
 * Ctrl+A select all, Ctrl+C/X/V copy/cut/paste (the compositor clipboard), Ctrl+Z/Y undo/redo,
 * Ctrl+F find (Enter or F3 finds the next), Ctrl+S save, Ctrl+Shift+S save as, Ctrl+Q quit.
 * The mouse places the cursor, drags to select and double-clicks to select a word.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mos/mos.h>
#include <mos/mosgui.h>

#define TOOL_H 32
#define STATUS_H 22
#define LEFT 48
#define TABW 4
#define UNDO_MAX 64

static mgui_font* g_font;                 /* DejaVu Sans Mono, or NULL: the 8x16 bitmap font */
static int g_cw = 8, g_ch = 16;

static mgui_window* g_win;
static char** g_lines;
static int g_n, g_cap;
static int g_cx, g_cy, g_top, g_left;     /* g_cx: byte offset in the line; g_left: first column */
static int g_ax = -1, g_ay = -1;          /* selection anchor (-1: none) */
static int g_want_col = -1;               /* column kept while moving up and down */
static char g_path[256];
static int g_modified;
static char g_status[160];
static int g_dragging;
static long g_last_click;
static int g_clicks;

/* prompt in the status bar */
enum { P_NONE, P_FIND, P_SAVEAS };
static int g_prompt;
static char g_ptext[256];
static char g_find[256];

/* ---------------------------------------------------------------- UTF-8 */

static int u8_next(const char* s, int i) {
    if (!s[i]) return i;
    i++;
    while ((s[i] & 0xC0) == 0x80) i++;
    return i;
}
static int u8_prev(const char* s, int i) {
    if (i <= 0) return 0;
    i--;
    while (i > 0 && (s[i] & 0xC0) == 0x80) i--;
    return i;
}
static int u8_encode(uint32_t c, char* out) {
    if (c < 0x80) { out[0] = (char)c; return 1; }
    if (c < 0x800) { out[0] = (char)(0xC0 | c >> 6); out[1] = (char)(0x80 | (c & 63)); return 2; }
    if (c < 0x10000) { out[0] = (char)(0xE0 | c >> 12); out[1] = (char)(0x80 | ((c >> 6) & 63)); out[2] = (char)(0x80 | (c & 63)); return 3; }
    out[0] = (char)(0xF0 | c >> 18); out[1] = (char)(0x80 | ((c >> 12) & 63));
    out[2] = (char)(0x80 | ((c >> 6) & 63)); out[3] = (char)(0x80 | (c & 63));
    return 4;
}
/* screen column of byte offset `b` */
static int col_of(const char* s, int b) {
    int col = 0;
    for (int i = 0; i < b && s[i]; i = u8_next(s, i)) col = s[i] == '\t' ? (col / TABW + 1) * TABW : col + 1;
    return col;
}
/* byte offset nearest to screen column `col` */
static int byte_at_col(const char* s, int col) {
    int c = 0, i = 0;
    while (s[i]) {
        int nc = s[i] == '\t' ? (c / TABW + 1) * TABW : c + 1;
        if (nc > col) return (col - c) * 2 >= nc - c ? u8_next(s, i) : i;
        c = nc;
        i = u8_next(s, i);
    }
    return i;
}
static int is_word(unsigned char ch) { return ch >= 0x80 || ch == '_' || (ch >= '0' && ch <= '9') || ((ch | 32) >= 'a' && (ch | 32) <= 'z'); }

/* ---------------------------------------------------------------- buffer */

static void ensure(int n) {
    if (n <= g_cap) return;
    g_cap = n * 2 + 16;
    g_lines = realloc(g_lines, (size_t)g_cap * sizeof(char*));
}

static void insert_line(int at, const char* s, size_t len) {
    ensure(g_n + 1);
    memmove(&g_lines[at + 1], &g_lines[at], (size_t)(g_n - at) * sizeof(char*));
    g_lines[at] = malloc(len + 1);
    memcpy(g_lines[at], s, len);
    g_lines[at][len] = 0;
    g_n++;
}

static void delete_line(int at) {
    free(g_lines[at]);
    memmove(&g_lines[at], &g_lines[at + 1], (size_t)(g_n - at - 1) * sizeof(char*));
    g_n--;
}

static void clear_buffer(void) {
    while (g_n) delete_line(g_n - 1);
}

/* the whole text (lines joined by \n), malloc'd */
static char* text_of(int y0, int x0, int y1, int x1, size_t* len_out) {
    size_t cap = 1;
    for (int y = y0; y <= y1; y++) cap += strlen(g_lines[y]) + 1;
    char* s = malloc(cap);
    size_t n = 0;
    for (int y = y0; y <= y1; y++) {
        const char* l = g_lines[y];
        int a = y == y0 ? x0 : 0, b = y == y1 ? x1 : (int)strlen(l);
        memcpy(s + n, l + a, (size_t)(b - a));
        n += (size_t)(b - a);
        if (y < y1) s[n++] = '\n';
    }
    s[n] = 0;
    if (len_out) *len_out = n;
    return s;
}

static void set_text(const char* s) {
    clear_buffer();
    const char* p = s;
    for (;;) {
        const char* nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len && p[len - 1] == '\r') len--;
        insert_line(g_n, p, len);
        if (!nl) break;
        p = nl + 1;
    }
}

/* ---------------------------------------------------------------- undo */

typedef struct {
    char* text;
    int cx, cy;
} snap;
static snap g_undo[UNDO_MAX], g_redo[UNDO_MAX];
static int g_nundo, g_nredo;
static int g_last_kind;      /* kind of the last edit: typing runs are one undo step */
static long g_last_edit;

static void snap_free(snap* s) { free(s->text); s->text = 0; }

static void push(snap* st, int* n, snap s) {
    if (*n == UNDO_MAX) {
        snap_free(&st[0]);
        memmove(&st[0], &st[1], (UNDO_MAX - 1) * sizeof(snap));
        (*n)--;
    }
    st[(*n)++] = s;
}

static snap current(void) {
    snap s = {text_of(0, 0, g_n - 1, (int)strlen(g_lines[g_n - 1]), 0), g_cx, g_cy};
    return s;
}

/* call before changing the buffer; kind 1 = typing, 2 = deleting, 0 = anything else */
static void before_edit(int kind) {
    long now = mos_uptime_ms();
    if (!kind || kind != g_last_kind || now - g_last_edit > 1500) {
        push(g_undo, &g_nundo, current());
        while (g_nredo) snap_free(&g_redo[--g_nredo]);
    }
    g_last_kind = kind;
    g_last_edit = now;
}

static void restore(snap* from, int* nfrom, snap* to, int* nto, const char* what) {
    if (!*nfrom) { snprintf(g_status, sizeof g_status, "nothing to %s", what); return; }
    push(to, nto, current());
    snap s = from[--*nfrom];
    set_text(s.text);
    g_cy = s.cy;
    g_cx = s.cx;
    snap_free(&s);
    g_ax = g_ay = -1;
    g_last_kind = -1;
}

/* ---------------------------------------------------------------- files */

static void load(void) {
    clear_buffer();
    FILE* f = g_path[0] ? fopen(g_path, "r") : 0;
    if (f) {
        char* line = 0;
        size_t cap = 0;
        ssize_t len;
        while ((len = getline(&line, &cap, f)) > 0) {
            while (len && (line[len - 1] == '\n' || line[len - 1] == '\r')) len--;
            insert_line(g_n, line, (size_t)len);
        }
        free(line);
        fclose(f);
        snprintf(g_status, sizeof g_status, "opened %s (%d lines)", g_path, g_n);
    } else if (g_path[0]) {
        snprintf(g_status, sizeof g_status, "new file %s", g_path);
    }
    if (g_n == 0) insert_line(0, "", 0);
    g_cx = g_cy = g_top = g_left = 0;
    g_ax = g_ay = -1;
}

static void title(void) {
    char t[300];
    const char* base = strrchr(g_path, '/');
    snprintf(t, sizeof t, "%s%s - Editor", g_modified ? "*" : "", g_path[0] ? (base ? base + 1 : g_path) : "untitled");
    mgui_set_title(g_win, t);
}

static void save(void) {
    if (!g_path[0]) {
        g_prompt = P_SAVEAS;
        snprintf(g_ptext, sizeof g_ptext, "/home/untitled.txt");
        return;
    }
    FILE* f = fopen(g_path, "w");
    if (!f) { snprintf(g_status, sizeof g_status, "cannot write %s", g_path); return; }
    for (int i = 0; i < g_n; i++) fprintf(f, "%s\n", g_lines[i]);
    if (fclose(f) != 0) { snprintf(g_status, sizeof g_status, "error writing %s", g_path); return; }
    g_modified = 0;
    snprintf(g_status, sizeof g_status, "saved %s", g_path);
    title();
}

static void modified(void) {
    if (!g_modified) { g_modified = 1; title(); }
}

/* ---------------------------------------------------------------- view */

static int rows(void) { int r = (g_win->h - TOOL_H - STATUS_H) / g_ch; return r < 1 ? 1 : r; }
static int cols(void) { int c = (g_win->w - LEFT - 8) / g_cw; return c < 1 ? 1 : c; }

static void clamp(void) {
    if (g_cy < 0) g_cy = 0;
    if (g_cy >= g_n) g_cy = g_n - 1;
    int len = (int)strlen(g_lines[g_cy]);
    if (g_cx > len) g_cx = len;
    if (g_cx < 0) g_cx = 0;
    while (g_cx > 0 && (g_lines[g_cy][g_cx] & 0xC0) == 0x80) g_cx--;
    if (g_cy < g_top) g_top = g_cy;
    if (g_cy >= g_top + rows()) g_top = g_cy - rows() + 1;
    int col = col_of(g_lines[g_cy], g_cx);
    if (col < g_left) g_left = col;
    if (col >= g_left + cols()) g_left = col - cols() + 1;
}

static int has_sel(void) { return g_ay >= 0 && (g_ay != g_cy || g_ax != g_cx); }

/* the selection in order: (y0,x0) before (y1,x1) */
static void sel_range(int* y0, int* x0, int* y1, int* x1) {
    if (g_ay < g_cy || (g_ay == g_cy && g_ax < g_cx)) { *y0 = g_ay; *x0 = g_ax; *y1 = g_cy; *x1 = g_cx; }
    else { *y0 = g_cy; *x0 = g_cx; *y1 = g_ay; *x1 = g_ax; }
}

static void draw(void) {
    mgui_canvas c = mgui_canvas_of(g_win);
    mgui_font* ui = mgui_font_ui();
    int uh = mgui_font_height(ui);
    mgui_clear(&c, 0xFFFFFF);
    mgui_fill_rect(&c, 0, 0, c.w, TOOL_H, MGUI_BG);
    static const char* btn[] = {"Save", "Reload", "Undo", "Redo", "Find"};
    for (int i = 0, x = 4; i < 5; i++) {
        int w = mgui_text_width(ui, btn[i]) + 20;
        mgui_button(&c, x, 4, w, 24, btn[i], 0);
        x += w + 4;
    }
    mgui_fill_rect(&c, 0, TOOL_H, LEFT - 6, c.h - TOOL_H - STATUS_H, 0xEEF0F4);
    int sy0 = 0, sx0 = 0, sy1 = -1, sx1 = 0;
    if (has_sel()) sel_range(&sy0, &sx0, &sy1, &sx1);
    mgui_canvas clip = mgui_canvas_sub(&c, LEFT, TOOL_H, c.w - LEFT, c.h - TOOL_H - STATUS_H);
    for (int r = 0; r < rows() && g_top + r < g_n; r++) {
        int i = g_top + r, y = TOOL_H + r * g_ch;
        char num[12];
        snprintf(num, sizeof num, "%4d", i + 1);
        mgui_draw_text(&c, g_font, 4, y, num, i == g_cy ? 0x506080 : 0x9CA4B4);
        const char* s = g_lines[i];
        if (i == g_cy && !has_sel()) mgui_fill_rect(&clip, LEFT, y, c.w - LEFT, g_ch, 0xF4F7FC);
        int col = 0;
        for (int k = 0;; k = u8_next(s, k)) {
            int in_sel = i >= sy0 && i <= sy1 && (i > sy0 || k >= sx0) && (i < sy1 || k < sx1);
            int ncol = s[k] == '\t' ? (col / TABW + 1) * TABW : col + 1;
            int x = LEFT + (col - g_left) * g_cw;
            if (!s[k]) {  /* the selected line break */
                if (in_sel && i < sy1) mgui_fill_rect(&clip, x, y, g_cw / 2, g_ch, 0xB8D0F0);
                break;
            }
            if (col - g_left > cols() + 1) break;
            if (ncol > g_left) {
                if (in_sel) mgui_fill_rect(&clip, x, y, (ncol - col) * g_cw, g_ch, 0xB8D0F0);
                if (s[k] != '\t' && s[k] != ' ') {
                    char ch[5] = {0};
                    memcpy(ch, s + k, (size_t)(u8_next(s, k) - k));
                    if (g_font) mgui_draw_text(&clip, g_font, x, y, ch, MGUI_FG);
                    else mgui_char(&clip, x, y + (g_ch - 16) / 2, (unsigned char)(ch[1] ? '?' : ch[0]), MGUI_FG, 0, 0);
                }
            }
            col = ncol;
        }
    }
    int ccol = col_of(g_lines[g_cy], g_cx);
    if (g_cy >= g_top && g_cy < g_top + rows())
        mgui_fill_rect(&clip, LEFT + (ccol - g_left) * g_cw, TOOL_H + (g_cy - g_top) * g_ch, 2, g_ch, MGUI_ACCENT);

    int sy = c.h - STATUS_H;
    mgui_fill_rect(&c, 0, sy, c.w, STATUS_H, 0xD8DAE0);
    if (g_prompt) {
        const char* q = g_prompt == P_FIND ? "Find:" : "Save as:";
        int x = 8 + mgui_draw_text(&c, mgui_font_ui_bold(), 8, sy + (STATUS_H - uh) / 2, q, 0x203050);
        mgui_fill_rect(&c, x + 6, sy + 1, c.w - x - 12, STATUS_H - 2, 0xFFFFFF);
        int tw = mgui_draw_text(&c, ui, x + 10, sy + (STATUS_H - uh) / 2, g_ptext, MGUI_FG);
        mgui_fill_rect(&c, x + 10 + tw, sy + 3, 1, STATUS_H - 6, MGUI_FG);
    } else {
        char st[260];
        if (has_sel()) {
            size_t n;
            int a, b, d, e;
            sel_range(&a, &b, &d, &e);
            free(text_of(a, b, d, e, &n));
            snprintf(st, sizeof st, "Ln %d, Col %d   (%zu bytes selected)   %s", g_cy + 1, ccol + 1, n, g_status);
        } else {
            snprintf(st, sizeof st, "Ln %d, Col %d   %s", g_cy + 1, ccol + 1, g_status);
        }
        mgui_draw_text(&c, ui, 8, sy + (STATUS_H - uh) / 2, st, 0x303040);
    }
    mgui_present(g_win);
}

/* ---------------------------------------------------------------- editing */

static void delete_range(int y0, int x0, int y1, int x1) {
    char* a = g_lines[y0];
    const char* b = g_lines[y1];
    size_t la = (size_t)x0, lb = strlen(b + x1);
    char* m = malloc(la + lb + 1);
    memcpy(m, a, la);
    memcpy(m + la, b + x1, lb + 1);
    for (int y = y1; y > y0; y--) delete_line(y);
    free(g_lines[y0]);
    g_lines[y0] = m;
    g_cy = y0;
    g_cx = x0;
}

static int delete_selection(void) {
    if (!has_sel()) { g_ax = g_ay = -1; return 0; }
    int y0, x0, y1, x1;
    sel_range(&y0, &x0, &y1, &x1);
    delete_range(y0, x0, y1, x1);
    g_ax = g_ay = -1;
    modified();
    return 1;
}

/* insert text (may hold newlines) at the cursor */
static void insert_text(const char* s, size_t n) {
    char* line = g_lines[g_cy];
    size_t len = strlen(line);
    char* tail = strdup(line + g_cx);
    line[g_cx] = 0;
    size_t i = 0;
    while (i <= n) {
        size_t j = i;
        while (j < n && s[j] != '\n') j++;
        size_t seg = j - i;
        if (seg && s[j - 1] == '\r' && j < n) seg--;
        char* cur = g_lines[g_cy];
        size_t cl = strlen(cur);
        cur = g_lines[g_cy] = realloc(cur, cl + seg + 1);
        memcpy(cur + cl, s + i, seg);
        cur[cl + seg] = 0;
        if (j >= n) { g_cx = (int)(cl + seg); break; }
        insert_line(g_cy + 1, "", 0);
        g_cy++;
        i = j + 1;
    }
    char* cur = g_lines[g_cy];
    size_t cl = strlen(cur), tl = strlen(tail);
    cur = g_lines[g_cy] = realloc(cur, cl + tl + 1);
    memcpy(cur + cl, tail, tl + 1);
    free(tail);
    (void)len;
    modified();
}

static void copy_sel(int cut) {
    if (!has_sel()) { snprintf(g_status, sizeof g_status, "nothing selected"); return; }
    int y0, x0, y1, x1;
    size_t n;
    sel_range(&y0, &x0, &y1, &x1);
    char* t = text_of(y0, x0, y1, x1, &n);
    int r = mgui_clipboard_set(t, n, MOS_CLIP_TEXT);
    free(t);
    if (r < 0) { snprintf(g_status, sizeof g_status, "the clipboard is not available"); return; }
    if (cut) { before_edit(0); delete_selection(); }
    snprintf(g_status, sizeof g_status, "%s %zu bytes", cut ? "cut" : "copied", n);
}

static void paste(void) {
    size_t n;
    int kind;
    char* t = mgui_clipboard_get(&n, &kind);
    if (!t) { snprintf(g_status, sizeof g_status, "the clipboard is not available"); return; }
    if (n) {
        before_edit(0);
        delete_selection();
        insert_text(t, n);   /* file paths paste as text too */
        snprintf(g_status, sizeof g_status, "pasted %zu bytes", n);
    }
    free(t);
}

static void select_all(void) {
    g_ay = 0;
    g_ax = 0;
    g_cy = g_n - 1;
    g_cx = (int)strlen(g_lines[g_cy]);
}

static int find_next(int wrap) {
    if (!g_find[0]) return 0;
    int y = g_cy, x = g_cx;
    for (int pass = 0; pass <= g_n; pass++) {
        const char* hit = strstr(g_lines[y] + x, g_find);
        if (hit) {
            g_ay = y;
            g_ax = (int)(hit - g_lines[y]);
            g_cy = y;
            g_cx = g_ax + (int)strlen(g_find);
            if (g_cy >= g_top + rows() || g_cy < g_top) g_top = g_cy - rows() / 2;
            if (g_top < 0) g_top = 0;
            snprintf(g_status, sizeof g_status, "found \"%.100s\"", g_find);
            return 1;
        }
        x = 0;
        if (++y >= g_n) {
            if (!wrap) break;
            y = 0;
        }
    }
    snprintf(g_status, sizeof g_status, "\"%.100s\" not found", g_find);
    return 0;
}

static void prompt_key(const mos_event* e) {
    if (e->key == MOS_KEY_ESC) { g_prompt = P_NONE; return; }
    if (e->key == MOS_KEY_ENTER) {
        if (g_prompt == P_FIND) {
            snprintf(g_find, sizeof g_find, "%s", g_ptext);
            g_prompt = P_NONE;
            find_next(1);
        } else if (g_ptext[0]) {
            snprintf(g_path, sizeof g_path, "%s", g_ptext);
            g_prompt = P_NONE;
            save();
        }
        return;
    }
    if (((e->mods & MOS_MOD_CTRL) && (e->key | 32) == 'v') || ((e->mods & MOS_MOD_SHIFT) && e->key == MOS_KEY_INSERT)) {
        mgui_clipboard_paste_line(g_ptext, sizeof g_ptext);
        return;
    }
    size_t n = strlen(g_ptext);
    if (e->key == MOS_KEY_BACKSPACE) {
        g_ptext[u8_prev(g_ptext, (int)n)] = 0;
        return;
    }
    if (e->ch >= 32 && e->ch != 127 && n + 4 < sizeof g_ptext) {
        n += (size_t)u8_encode(e->ch, g_ptext + n);
        g_ptext[n] = 0;
    }
}

/* move the cursor; with Shift the selection grows, without it the selection goes away */
static void begin_move(int shift) {
    if (shift) {
        if (g_ay < 0) { g_ay = g_cy; g_ax = g_cx; }
    } else {
        g_ax = g_ay = -1;
    }
}

static void key(const mos_event* e) {
    if (g_prompt) { prompt_key(e); return; }
    int ctrl = e->mods & MOS_MOD_CTRL, shift = e->mods & MOS_MOD_SHIFT;
    int vertical = e->key == MOS_KEY_UP || e->key == MOS_KEY_DOWN || e->key == MOS_KEY_PGUP || e->key == MOS_KEY_PGDN;
    if (!vertical) g_want_col = -1;
    if (ctrl && e->key < 0x100) {
        switch (e->key | 32) {
        case 's':
            if (shift) { g_prompt = P_SAVEAS; snprintf(g_ptext, sizeof g_ptext, "%s", g_path[0] ? g_path : "/home/untitled.txt"); }
            else save();
            break;
        case 'q': mgui_destroy(g_win); exit(0);
        case 'a': select_all(); break;
        case 'c': copy_sel(0); break;
        case 'x': copy_sel(1); break;
        case 'v': paste(); break;
        case 'z': restore(g_undo, &g_nundo, g_redo, &g_nredo, "undo"); modified(); break;
        case 'y': restore(g_redo, &g_nredo, g_undo, &g_nundo, "redo"); modified(); break;
        case 'f': g_prompt = P_FIND; snprintf(g_ptext, sizeof g_ptext, "%s", g_find); break;
        }
        clamp();
        return;
    }
    char* line = g_lines[g_cy];
    int len = (int)strlen(line);
    switch (e->key) {
    case MOS_KEY_LEFT:
        if (has_sel() && !shift) { int a, b, c, d; sel_range(&a, &b, &c, &d); g_cy = a; g_cx = b; g_ax = g_ay = -1; break; }
        begin_move(shift);
        if (ctrl) { /* by word */
            while (g_cx > 0 && !is_word((unsigned char)line[g_cx - 1])) g_cx--;
            while (g_cx > 0 && is_word((unsigned char)line[g_cx - 1])) g_cx--;
        } else if (g_cx > 0) g_cx = u8_prev(line, g_cx);
        else if (g_cy > 0) { g_cy--; g_cx = (int)strlen(g_lines[g_cy]); }
        break;
    case MOS_KEY_RIGHT:
        if (has_sel() && !shift) { int a, b, c, d; sel_range(&a, &b, &c, &d); g_cy = c; g_cx = d; g_ax = g_ay = -1; break; }
        begin_move(shift);
        if (ctrl) {
            while (g_cx < len && is_word((unsigned char)line[g_cx])) g_cx++;
            while (g_cx < len && !is_word((unsigned char)line[g_cx])) g_cx++;
        } else if (g_cx < len) g_cx = u8_next(line, g_cx);
        else if (g_cy < g_n - 1) { g_cy++; g_cx = 0; }
        break;
    case MOS_KEY_UP: case MOS_KEY_DOWN: case MOS_KEY_PGUP: case MOS_KEY_PGDN: {
        begin_move(shift);
        if (g_want_col < 0) g_want_col = col_of(line, g_cx);
        int d = e->key == MOS_KEY_UP ? -1 : e->key == MOS_KEY_DOWN ? 1 : e->key == MOS_KEY_PGUP ? -rows() : rows();
        g_cy += d;
        if (g_cy < 0) g_cy = 0;
        if (g_cy >= g_n) g_cy = g_n - 1;
        if (e->key == MOS_KEY_PGUP || e->key == MOS_KEY_PGDN) g_top += d;
        if (g_top > g_n - rows()) g_top = g_n - rows();
        if (g_top < 0) g_top = 0;
        g_cx = byte_at_col(g_lines[g_cy], g_want_col);
        break;
    }
    case MOS_KEY_HOME:
        begin_move(shift);
        if (ctrl) g_cy = 0;
        else {  /* first press: after the indentation; second: column 0 */
            int ind = 0;
            while (line[ind] == ' ' || line[ind] == '\t') ind++;
            g_cx = g_cx == ind ? 0 : ind;
        }
        if (ctrl) g_cx = 0;
        break;
    case MOS_KEY_END:
        begin_move(shift);
        if (ctrl) g_cy = g_n - 1;
        g_cx = (int)strlen(g_lines[g_cy]);
        break;
    case MOS_KEY_ENTER: {
        before_edit(0);
        delete_selection();
        line = g_lines[g_cy];
        int ind = 0;  /* keep the indentation */
        while (ind < g_cx && (line[ind] == ' ' || line[ind] == '\t')) ind++;
        char* rest = strdup(line + g_cx);
        size_t rl = strlen(rest);
        char* nl = malloc((size_t)ind + rl + 1);
        memcpy(nl, line, (size_t)ind);
        memcpy(nl + ind, rest, rl + 1);
        free(rest);
        line[g_cx] = 0;
        insert_line(g_cy + 1, nl, (size_t)ind + rl);
        free(nl);
        g_cy++;
        g_cx = ind;
        modified();
        break;
    }
    case MOS_KEY_BACKSPACE:
        before_edit(2);
        if (delete_selection()) break;
        if (g_cx > 0) {
            int p = ctrl ? g_cx : u8_prev(line, g_cx);
            if (ctrl) {
                while (p > 0 && !is_word((unsigned char)line[p - 1])) p--;
                while (p > 0 && is_word((unsigned char)line[p - 1])) p--;
            }
            delete_range(g_cy, p, g_cy, g_cx);
            modified();
        } else if (g_cy > 0) {
            int plen = (int)strlen(g_lines[g_cy - 1]);
            delete_range(g_cy - 1, plen, g_cy, 0);
            modified();
        }
        break;
    case MOS_KEY_DELETE:
        before_edit(2);
        if (delete_selection()) break;
        if (g_cx < len) { delete_range(g_cy, g_cx, g_cy, u8_next(line, g_cx)); modified(); }
        else if (g_cy < g_n - 1) { delete_range(g_cy, g_cx, g_cy + 1, 0); modified(); }
        break;
    case MOS_KEY_F1 + 2:  /* F3 */
        if (shift) break;
        find_next(1);
        break;
    case MOS_KEY_TAB:
        before_edit(1);
        delete_selection();
        insert_text("    ", (size_t)(TABW - col_of(g_lines[g_cy], g_cx) % TABW));
        break;
    case MOS_KEY_ESC:
        g_ax = g_ay = -1;
        break;
    default:
        if (e->ch >= 32 && e->ch != 127) {
            char u[4];
            int n = u8_encode(e->ch, u);
            before_edit(e->ch == ' ' ? 0 : 1);
            delete_selection();
            insert_text(u, (size_t)n);
        }
    }
    clamp();
}

static void cursor_from_mouse(int mx, int my) {
    int r = (my - TOOL_H) / g_ch;
    if (my < TOOL_H) r = -1;
    g_cy = g_top + r;
    if (g_cy < 0) g_cy = 0;
    if (g_cy >= g_n) g_cy = g_n - 1;
    int col = g_left + (mx - LEFT + g_cw / 2) / g_cw;
    if (mx < LEFT) col = g_left;
    g_cx = byte_at_col(g_lines[g_cy], col < 0 ? 0 : col);
}

static void toolbar_click(int x) {
    static const char* btn[] = {"Save", "Reload", "Undo", "Redo", "Find"};
    mgui_font* ui = mgui_font_ui();
    for (int i = 0, bx = 4; i < 5; i++) {
        int w = mgui_text_width(ui, btn[i]) + 20;
        if (x >= bx && x < bx + w) {
            switch (i) {
            case 0: save(); break;
            case 1: load(); g_modified = 0; title(); break;
            case 2: restore(g_undo, &g_nundo, g_redo, &g_nredo, "undo"); modified(); break;
            case 3: restore(g_redo, &g_nredo, g_undo, &g_nundo, "redo"); modified(); break;
            case 4: g_prompt = P_FIND; snprintf(g_ptext, sizeof g_ptext, "%s", g_find); break;
            }
        }
        bx += w + 4;
    }
}

int main(int argc, char** argv) {
    if (argc > 1) snprintf(g_path, sizeof g_path, "%s", argv[1]);
    g_font = mgui_font_open(MGUI_FONT_MONO, 15);
    if (g_font) {
        g_cw = mgui_text_width(g_font, "M");
        g_ch = mgui_font_height(g_font);
    }
    g_win = mgui_create("Editor", -1, -1, 720, 500, MOS_WIN_DECORATED | MOS_WIN_RESIZABLE);
    if (!g_win) return 1;
    load();
    title();
    draw();
    for (;;) {
        mos_event ev;
        if (mgui_next_event(g_win, &ev, 0) <= 0) continue;
        if (ev.type == MOS_EV_CLOSE) break;
        if (ev.type == MOS_EV_KEY_DOWN) key(&ev);
        else if (ev.type == MOS_EV_RESIZE) { mgui_resize(g_win, (int)ev.w, (int)ev.h); clamp(); }
        else if (ev.type == MOS_EV_MOUSE_DOWN && (ev.button & 1)) {
            if (ev.y < TOOL_H) toolbar_click(ev.x);
            else if (ev.y < g_win->h - STATUS_H) {
                long now = mos_uptime_ms();
                g_clicks = now - g_last_click < 450 ? g_clicks + 1 : 1;
                g_last_click = now;
                g_prompt = P_NONE;
                if (ev.mods & MOS_MOD_SHIFT) { if (g_ay < 0) { g_ay = g_cy; g_ax = g_cx; } }
                else { g_ax = g_ay = -1; }
                cursor_from_mouse(ev.x, ev.y);
                const char* l = g_lines[g_cy];
                if (g_clicks == 2) {  /* a word */
                    int a = g_cx, b = g_cx;
                    while (a > 0 && is_word((unsigned char)l[a - 1])) a--;
                    while (l[b] && is_word((unsigned char)l[b])) b++;
                    g_ay = g_cy; g_ax = a; g_cx = b;
                } else if (g_clicks >= 3) {  /* the line */
                    g_ay = g_cy; g_ax = 0; g_cx = (int)strlen(l);
                } else {
                    if (g_ay < 0) { g_ay = g_cy; g_ax = g_cx; }
                    g_dragging = 1;
                }
                clamp();
            }
        } else if (ev.type == MOS_EV_MOUSE_MOVE) {
            if (!g_dragging || !(ev.button & 1)) continue;
            cursor_from_mouse(ev.x, ev.y);
            clamp();
        } else if (ev.type == MOS_EV_MOUSE_UP) {
            if (!g_dragging) continue;
            g_dragging = 0;
            if (!has_sel()) g_ax = g_ay = -1;
        } else if (ev.type == MOS_EV_MOUSE_WHEEL) {
            g_top -= ev.wheel * 3;
            if (g_top > g_n - 1) g_top = g_n - 1;
            if (g_top < 0) g_top = 0;
        } else continue;
        draw();
    }
    mgui_destroy(g_win);
    return 0;
}
