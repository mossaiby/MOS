/* MOS text editor: open/edit/save text files. Ctrl+S saves, Ctrl+Q quits. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mos/mos.h>
#include <mos/mosgui.h>

#define TOOL_H 30
#define STATUS_H 20
#define LEFT 44
/* text: DejaVu Sans Mono (the 8x16 bitmap font if it is missing); cell size in pixels */
static mgui_font* g_font;
static int g_cw = 8, g_ch = 16;

static mgui_window* g_win;
static char** g_lines;
static int g_n, g_cap;
static int g_cx, g_cy, g_top, g_left;
static char g_path[256];
static int g_modified;
static char g_status[128];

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

static void load(void) {
    g_n = 0;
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
}

static void save(void) {
    if (!g_path[0]) strcpy(g_path, "/home/untitled.txt");
    FILE* f = fopen(g_path, "w");
    if (!f) { snprintf(g_status, sizeof g_status, "cannot write %s", g_path); return; }
    for (int i = 0; i < g_n; i++) fprintf(f, "%s\n", g_lines[i]);
    fclose(f);
    g_modified = 0;
    snprintf(g_status, sizeof g_status, "saved %s", g_path);
}

static void title(void) {
    char t[64];
    const char* base = strrchr(g_path, '/');
    snprintf(t, sizeof t, "%s%s - Editor", g_modified ? "*" : "", g_path[0] ? (base ? base + 1 : g_path) : "untitled");
    mgui_set_title(g_win, t);
}

static int rows(void) { return (g_win->h - TOOL_H - STATUS_H) / g_ch; }
static int cols(void) { return (g_win->w - LEFT - 8) / g_cw; }

static void draw(void) {
    mgui_canvas c = mgui_canvas_of(g_win);
    mgui_clear(&c, 0xFFFFFF);
    mgui_fill_rect(&c, 0, 0, c.w, TOOL_H, MGUI_BG);
    mgui_button(&c, 4, 3, 64, 24, "Save", 0);
    mgui_button(&c, 72, 3, 80, 24, "Reload", 0);
    mgui_fill_rect(&c, 0, TOOL_H, LEFT - 4, c.h - TOOL_H - STATUS_H, 0xEEF0F4);
    for (int r = 0; r < rows() && g_top + r < g_n; r++) {
        int i = g_top + r, y = TOOL_H + r * g_ch;
        char num[8];
        snprintf(num, sizeof num, "%4d", i + 1);
        mgui_draw_text(&c, g_font, 2, y, num, 0x9098A8);
        const char* s = g_lines[i];
        int len = (int)strlen(s);
        mgui_canvas clip = mgui_canvas_sub(&c, LEFT, TOOL_H, c.w - LEFT, c.h - TOOL_H - STATUS_H);
        for (int k = g_left; k < len && k - g_left < cols() + 1; k++)
            if (g_font && (unsigned char)s[k] < 128) {
                char ch[2] = {s[k], 0};
                mgui_draw_text(&clip, g_font, LEFT + (k - g_left) * g_cw, y, ch, MGUI_FG);
            } else {
                mgui_char(&clip, LEFT + (k - g_left) * g_cw, y + (g_ch - 16) / 2, (unsigned char)s[k], MGUI_FG, 0, 0);
            }
    }
    int cy = TOOL_H + (g_cy - g_top) * g_ch, cx = LEFT + (g_cx - g_left) * g_cw;
    mgui_fill_rect(&c, cx, cy, 2, g_ch, MGUI_ACCENT);
    mgui_fill_rect(&c, 0, c.h - STATUS_H, c.w, STATUS_H, 0xD8DAE0);
    char st[200];
    snprintf(st, sizeof st, "Ln %d, Col %d   %s", g_cy + 1, g_cx + 1, g_status);
    mgui_draw_text(&c, mgui_font_ui(), 6, c.h - STATUS_H + (STATUS_H - mgui_font_height(mgui_font_ui())) / 2, st, 0x303040);
    mgui_present(g_win);
}

static void clamp(void) {
    if (g_cy < 0) g_cy = 0;
    if (g_cy >= g_n) g_cy = g_n - 1;
    int len = (int)strlen(g_lines[g_cy]);
    if (g_cx > len) g_cx = len;
    if (g_cx < 0) g_cx = 0;
    if (g_cy < g_top) g_top = g_cy;
    if (g_cy >= g_top + rows()) g_top = g_cy - rows() + 1;
    if (g_cx < g_left) g_left = g_cx;
    if (g_cx >= g_left + cols()) g_left = g_cx - cols() + 1;
}

static void modified(void) {
    if (!g_modified) { g_modified = 1; title(); }
}

static void key(const mos_event* e) {
    char* line = g_lines[g_cy];
    int len = (int)strlen(line);
    if (e->mods & MOS_MOD_CTRL) {
        if (e->key == 's') { save(); title(); }
        else if (e->key == 'q') { mgui_destroy(g_win); exit(0); }
        return;
    }
    switch (e->key) {
    case MOS_KEY_LEFT: if (g_cx > 0) g_cx--; else if (g_cy > 0) { g_cy--; g_cx = (int)strlen(g_lines[g_cy]); } break;
    case MOS_KEY_RIGHT: if (g_cx < len) g_cx++; else if (g_cy < g_n - 1) { g_cy++; g_cx = 0; } break;
    case MOS_KEY_UP: g_cy--; break;
    case MOS_KEY_DOWN: g_cy++; break;
    case MOS_KEY_HOME: g_cx = 0; break;
    case MOS_KEY_END: g_cx = len; break;
    case MOS_KEY_PGUP: g_cy -= rows(); break;
    case MOS_KEY_PGDN: g_cy += rows(); break;
    case MOS_KEY_ENTER:
        insert_line(g_cy + 1, line + g_cx, (size_t)(len - g_cx));
        g_lines[g_cy][g_cx] = 0;
        g_cy++;
        g_cx = 0;
        modified();
        break;
    case MOS_KEY_BACKSPACE:
        if (g_cx > 0) {
            memmove(line + g_cx - 1, line + g_cx, (size_t)(len - g_cx + 1));
            g_cx--;
            modified();
        } else if (g_cy > 0) {
            int plen = (int)strlen(g_lines[g_cy - 1]);
            g_lines[g_cy - 1] = realloc(g_lines[g_cy - 1], (size_t)(plen + len + 1));
            strcat(g_lines[g_cy - 1], line);
            delete_line(g_cy);
            g_cy--;
            g_cx = plen;
            modified();
        }
        break;
    case MOS_KEY_DELETE:
        if (g_cx < len) {
            memmove(line + g_cx, line + g_cx + 1, (size_t)(len - g_cx));
            modified();
        } else if (g_cy < g_n - 1) {
            g_lines[g_cy] = realloc(line, (size_t)(len + strlen(g_lines[g_cy + 1]) + 1));
            strcat(g_lines[g_cy], g_lines[g_cy + 1]);
            delete_line(g_cy + 1);
            modified();
        }
        break;
    default:
        if ((e->ch >= 32 && e->ch < 127) || e->ch == '\t') {
            char ins = e->ch == '\t' ? ' ' : (char)e->ch;
            int n = e->ch == '\t' ? 4 : 1;
            line = g_lines[g_cy] = realloc(line, (size_t)(len + n + 1));
            memmove(line + g_cx + n, line + g_cx, (size_t)(len - g_cx + 1));
            for (int k = 0; k < n; k++) line[g_cx + k] = ins;
            g_cx += n;
            modified();
        }
    }
    clamp();
}

int main(int argc, char** argv) {
    if (argc > 1) strncpy(g_path, argv[1], sizeof g_path - 1);
    g_font = mgui_font_open(MGUI_FONT_MONO, 15);
    if (g_font) {
        g_cw = mgui_text_width(g_font, "M");
        g_ch = mgui_font_height(g_font);
    }
    g_win = mgui_create("Editor", -1, -1, 680, 480, MOS_WIN_DECORATED | MOS_WIN_RESIZABLE);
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
        else if (ev.type == MOS_EV_MOUSE_DOWN) {
            if (ev.y < TOOL_H) {
                if (ev.x >= 4 && ev.x < 68) { save(); title(); }
                else if (ev.x >= 72 && ev.x < 152) { for (int i = g_n - 1; i >= 0; i--) delete_line(i); load(); g_modified = 0; title(); clamp(); }
            } else if (ev.y < g_win->h - STATUS_H) {
                g_cy = g_top + (ev.y - TOOL_H) / g_ch;
                g_cx = g_left + (ev.x - LEFT + g_cw / 2) / g_cw;
                clamp();
            }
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
