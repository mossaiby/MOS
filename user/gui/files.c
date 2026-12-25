/* MOS file manager.
 *
 * - places sidebar (home, root, programs, temporary files and every volume under /mnt)
 * - icon and list views with per-type icons, back/forward/up history
 * - selection by click, Ctrl+click and Shift+click, Ctrl+A
 * - copy, cut and paste through the compositor clipboard (MOS_CLIP_FILES: one path per line),
 *   so files copied here can be pasted in another Files window; pasting text makes a file
 * - drag and drop of the selection onto a folder or a place: move, or copy with Ctrl held
 * - rename (F2), new folder, delete (Delete, asks first) and "open terminal here"
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <mos/mos.h>
#include <mos/mosgui.h>
#define UI mgui_font_ui()

#define NAV_H 36
#define ACT_H 30
#define TOOL_H (NAV_H + ACT_H)
#define STATUS_H 22
#define SIDE_W 140
#define PLACE_H 26
#define ROW_H 22
#define CELL_W 96
#define CELL_H 86
#define BIG_ICON 48
#define MAX_ENT 1024
#define MAX_PLACES 24
#define HIST 16

typedef struct {
    char name[256];
    unsigned char dir, exec, link, sel;
    long long size;
    int icon;
} entry;

typedef struct {
    char label[48];
    char path[128];
    int icon;
} place;

static mgui_window* g_win;
static char g_cwd[512] = "/";
static entry g_ent[MAX_ENT];
static int g_n, g_cur = -1, g_anchor = -1, g_top; /* g_top: first row (list) or first line of cells */
static char g_status[256];
static int g_icons = 1;                                  /* icon view, else list view */
static place g_places[MAX_PLACES];
static int g_np;
static char g_back[HIST][512], g_fwd[HIST][512];
static int g_nback, g_nfwd;
static char* g_cut_text;                                 /* what we put on the clipboard with Cut */
static long g_last_click;
static int g_last_idx = -1;

/* mouse drag */
static int g_press = -1, g_press_x, g_press_y, g_dragging, g_drop = -1, g_drop_place = -1, g_mx, g_my;

/* the status bar doubles as a one-line prompt */
enum { IN_NONE, IN_RENAME, IN_MKDIR, IN_DELETE };
static int g_input;
static char g_text[256];
static int g_tlen;

/* ---------------------------------------------------------------- paths */

static void join_to(char* out, size_t n, const char* dir, const char* name) {
    snprintf(out, n, "%s%s%s", dir, strcmp(dir, "/") ? "/" : "", name);
}
static void join(char* out, size_t n, const char* name) { join_to(out, n, g_cwd, name); }

static const char* base_name(const char* p) {
    const char* s = strrchr(p, '/');
    return s && s[1] ? s + 1 : p;
}

static int exists(const char* p) {
    struct stat st;
    return stat(p, &st) == 0;
}

/* `dir/name`, or `dir/name (2)`, `dir/name (3)`, ... when that exists (keeps the extension) */
static void unique_dest(char* out, size_t n, const char* dir, const char* name) {
    join_to(out, n, dir, name);
    if (!exists(out)) return;
    const char* dot = strrchr(name, '.');
    int stem = dot && dot != name ? (int)(dot - name) : (int)strlen(name);
    for (int k = 2; k < 1000; k++) {
        char nm[300];
        snprintf(nm, sizeof nm, "%.*s (%d)%s", stem, name, k, name + stem);
        join_to(out, n, dir, nm);
        if (!exists(out)) return;
    }
}

/* ---------------------------------------------------------------- file operations */

static int copy_file(const char* src, const char* dst, mode_t mode) {
    int in = open(src, O_RDONLY);
    if (in < 0) return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, mode & 0777);
    if (out < 0) { close(in); return -1; }
    static char buf[65536];
    int rc = 0;
    for (;;) {
        ssize_t r = read(in, buf, sizeof buf);
        if (r < 0) { rc = -1; break; }
        if (r == 0) break;
        for (ssize_t o = 0; o < r;) {
            ssize_t w = write(out, buf + o, (size_t)(r - o));
            if (w <= 0) { rc = -1; break; }
            o += w;
        }
        if (rc) break;
    }
    close(in);
    if (close(out) < 0) rc = -1;
    return rc;
}

static int copy_tree(const char* src, const char* dst, int depth) {
    struct stat st;
    if (stat(src, &st) != 0 || depth > 32) return -1;
    if (!S_ISDIR(st.st_mode)) return copy_file(src, dst, st.st_mode);
    if (mkdir(dst, st.st_mode & 0777) != 0 && errno != EEXIST) return -1;
    DIR* d = opendir(src);
    if (!d) return -1;
    int rc = 0;
    struct dirent* e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char s[768], t[768];
        join_to(s, sizeof s, src, e->d_name);
        join_to(t, sizeof t, dst, e->d_name);
        if (copy_tree(s, t, depth + 1)) rc = -1;
    }
    closedir(d);
    return rc;
}

static int remove_tree(const char* p, int depth) {
    struct stat st;
    if (stat(p, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) return unlink(p);
    if (depth > 32) return -1;
    DIR* d = opendir(p);
    if (!d) return -1;
    /* collect first: removing while reading would move entries under the cursor */
    char** names = 0;
    int n = 0, cap = 0, rc = 0;
    struct dirent* e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 16;
            char** nn = realloc(names, (size_t)cap * sizeof *names);
            if (!nn) { rc = -1; break; }
            names = nn;
        }
        names[n++] = strdup(e->d_name);
    }
    closedir(d);
    for (int i = 0; i < n; i++) {
        char s[768];
        join_to(s, sizeof s, p, names[i]);
        if (remove_tree(s, depth + 1)) rc = -1;
        free(names[i]);
    }
    free(names);
    if (rmdir(p)) rc = -1;
    return rc;
}

/* refuse to put a folder inside itself */
static int inside(const char* dst_dir, const char* src) {
    size_t n = strlen(src);
    return !strcmp(dst_dir, src) || (!strncmp(dst_dir, src, n) && dst_dir[n] == '/');
}

/* copy or move `src` into folder `dir`; returns 0 on success */
static int transfer(const char* src, const char* dir, int move) {
    char dst[768];
    if (inside(dir, src)) { errno = EINVAL; return -1; }
    char parent[512];
    strncpy(parent, src, sizeof parent - 1);
    parent[sizeof parent - 1] = 0;
    char* s = strrchr(parent, '/');
    if (s) { if (s == parent) s[1] = 0; else *s = 0; }
    if (move && !strcmp(parent, dir)) return 0;  /* already there */
    unique_dest(dst, sizeof dst, dir, base_name(src));
    if (move) {
        if (rename(src, dst) == 0) return 0;
        if (errno != EXDEV) return -1;
        /* another volume: copy, then remove the original */
        if (copy_tree(src, dst, 0)) return -1;
        return remove_tree(src, 0);
    }
    return copy_tree(src, dst, 0);
}

/* ---------------------------------------------------------------- directory and places */

static int cmp(const void* a, const void* b) {
    const entry *x = a, *y = b;
    if (x->dir != y->dir) return y->dir - x->dir;
    return strcasecmp(x->name, y->name);
}

static void load_places(void) {
    g_np = 0;
    const char* home = getenv("HOME");
    struct { const char* l; const char* p; int i; } fixed[] = {
        {"Home", home && *home ? home : "/home", MGUI_ICON_HOME},
        {"Computer", "/", MGUI_ICON_COMPUTER},
        {"Programs", "/bin", MGUI_ICON_EXEC},
        {"Settings", "/etc", MGUI_ICON_SETTINGS},
        {"Temporary", "/tmp", MGUI_ICON_FOLDER},
    };
    for (unsigned i = 0; i < sizeof fixed / sizeof fixed[0]; i++) {
        place* p = &g_places[g_np++];
        snprintf(p->label, sizeof p->label, "%s", fixed[i].l);
        snprintf(p->path, sizeof p->path, "%s", fixed[i].p);
        p->icon = fixed[i].i;
    }
    DIR* d = opendir("/mnt");
    if (!d) return;
    struct dirent* e;
    while ((e = readdir(d)) && g_np < MAX_PLACES) {
        if (e->d_name[0] == '.') continue;
        place* p = &g_places[g_np++];
        snprintf(p->label, sizeof p->label, "%s", e->d_name);
        snprintf(p->path, sizeof p->path, "/mnt/%s", e->d_name);
        p->icon = MGUI_ICON_DISK;
    }
    closedir(d);
}

static void set_title(void) {
    char t[300];
    snprintf(t, sizeof t, "%s - Files", strcmp(g_cwd, "/") ? base_name(g_cwd) : "/");
    mgui_set_title(g_win, t);
}

static void load(void) {
    g_n = 0;
    g_cur = g_anchor = -1;
    g_top = 0;
    DIR* d = opendir(g_cwd);
    if (!d) {
        snprintf(g_status, sizeof g_status, "cannot open %s", g_cwd);
        return;
    }
    struct dirent* e;
    int more = 0;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        if (g_n == MAX_ENT) { more = 1; break; }
        entry* x = &g_ent[g_n++];
        snprintf(x->name, sizeof x->name, "%s", e->d_name);
        char p[768];
        join(p, sizeof p, x->name);
        struct stat st;
        int ok = stat(p, &st) == 0;
        x->dir = ok && S_ISDIR(st.st_mode);
        x->link = e->d_type == DT_LNK;
        x->exec = ok && !x->dir && (st.st_mode & 0111) && (!strncmp(g_cwd, "/bin", 4) || !strchr(x->name, '.'));
        x->size = ok && !x->dir ? (long long)st.st_size : 0;
        x->sel = 0;
        x->icon = x->dir && !strcmp(g_cwd, "/mnt") ? MGUI_ICON_DISK : mgui_icon_for_file(x->name, x->dir, x->exec, x->link);
    }
    closedir(d);
    qsort(g_ent, g_n, sizeof(entry), cmp);
    snprintf(g_status, sizeof g_status, "%d item(s)%s", g_n, more ? " (list truncated)" : "");
    if (g_win) set_title();
}

static void go(const char* path, int record) {
    if (record && strcmp(path, g_cwd)) {
        if (g_nback == HIST) { memmove(g_back[0], g_back[1], (HIST - 1) * sizeof g_back[0]); g_nback--; }
        strcpy(g_back[g_nback++], g_cwd);
        g_nfwd = 0;
    }
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    snprintf(g_cwd, sizeof g_cwd, "%s", tmp);
    load();
}

static void go_up(void) {
    char p[512];
    strcpy(p, g_cwd);
    char* s = strrchr(p, '/');
    if (s && s != p) *s = 0;
    else strcpy(p, "/");
    char from[256];
    snprintf(from, sizeof from, "%s", base_name(g_cwd));
    go(p, 1);
    for (int i = 0; i < g_n; i++)  /* select the folder we came out of */
        if (!strcmp(g_ent[i].name, from)) { g_ent[i].sel = 1; g_cur = g_anchor = i; }
}

static void go_back(void) {
    if (!g_nback) return;
    if (g_nfwd < HIST) strcpy(g_fwd[g_nfwd++], g_cwd);
    char p[512];
    strcpy(p, g_back[--g_nback]);
    go(p, 0);
}

static void go_forward(void) {
    if (!g_nfwd) return;
    if (g_nback < HIST) strcpy(g_back[g_nback++], g_cwd);
    char p[512];
    strcpy(p, g_fwd[--g_nfwd]);
    go(p, 0);
}

static int nsel(void) {
    int n = 0;
    for (int i = 0; i < g_n; i++) n += g_ent[i].sel;
    return n;
}

static void select_only(int i) {
    for (int k = 0; k < g_n; k++) g_ent[k].sel = 0;
    if (i >= 0 && i < g_n) g_ent[i].sel = 1;
    g_cur = g_anchor = i;
}

/* ---------------------------------------------------------------- layout */

static int main_x(void) { return SIDE_W + 4; }
static int main_y(void) { return TOOL_H + 2; }
static int main_w(void) { return g_win->w - main_x() - 4; }
static int main_h(void) { return g_win->h - main_y() - STATUS_H - 2; }
static int cols(void) { int c = (main_w() - 8) / CELL_W; return c < 1 ? 1 : c; }
static int page_lines(void) {
    int n = g_icons ? main_h() / CELL_H : main_h() / ROW_H;
    return n < 1 ? 1 : n;
}
static int total_lines(void) { return g_icons ? (g_n + cols() - 1) / cols() : g_n; }

static void clamp_top(void) {
    if (g_top > total_lines() - page_lines()) g_top = total_lines() - page_lines();
    if (g_top < 0) g_top = 0;
}

static void ensure_visible(int i) {
    if (i < 0) return;
    int line = g_icons ? i / cols() : i;
    if (line < g_top) g_top = line;
    if (line >= g_top + page_lines()) g_top = line - page_lines() + 1;
    clamp_top();
}

/* item rectangle in window coordinates; returns 0 when scrolled out of view */
static int item_rect(int i, int* x, int* y, int* w, int* h) {
    if (g_icons) {
        int line = i / cols() - g_top;
        if (line < 0 || line >= page_lines() + 1) return 0;
        *x = main_x() + 4 + (i % cols()) * CELL_W;
        *y = main_y() + 4 + line * CELL_H;
        *w = CELL_W;
        *h = CELL_H;
    } else {
        int r = i - g_top;
        if (r < 0 || r > page_lines()) return 0;
        *x = main_x();
        *y = main_y() + 20 + r * ROW_H;
        *w = main_w();
        *h = ROW_H;
    }
    return 1;
}

static int item_at(int mx, int my) {
    if (mx < main_x() || mx >= main_x() + main_w() || my < main_y() || my >= main_y() + main_h()) return -1;
    if (g_icons) {
        int c = (mx - main_x() - 4) / CELL_W, l = (my - main_y() - 4) / CELL_H;
        if (mx < main_x() + 4 || c >= cols()) return -1;
        int i = (g_top + l) * cols() + c;
        return i < g_n ? i : -1;
    }
    if (my < main_y() + 20) return -1;
    int i = g_top + (my - main_y() - 20) / ROW_H;
    return i < g_n ? i : -1;
}

static int place_at(int mx, int my) {
    if (mx >= SIDE_W || my < TOOL_H + 26) return -1;
    int i = (my - TOOL_H - 26) / PLACE_H;
    return i < g_np ? i : -1;
}

/* toolbar */
enum { NB_BACK, NB_FWD, NB_UP, NB_HOME, NB_COUNT };
static const int k_nav_icon[NB_COUNT] = {MGUI_ICON_BACK, MGUI_ICON_FORWARD, MGUI_ICON_UP, MGUI_ICON_HOME};
enum { AB_NEW, AB_RENAME, AB_COPY, AB_CUT, AB_PASTE, AB_DELETE, AB_TERM, AB_VIEW, AB_COUNT };
static const char* k_act[AB_COUNT] = {"New folder", "Rename", "Copy", "Cut", "Paste", "Delete", "Terminal", "List view"};
static int nav_x(int i) { return 6 + i * 34; }
static int act_x(int i) {
    int x = 6;
    for (int k = 0; k < i; k++) x += mgui_text_width(UI, k_act[k]) + 22;
    return x;
}
static int act_w(int i) { return mgui_text_width(UI, k_act[i]) + 16; }

/* ---------------------------------------------------------------- drawing */

/* draw `s` centred in a box of width w, cut short with "..." when too wide */
static void label_centered(mgui_canvas* c, int x, int y, int w, const char* s, uint32_t color) {
    char buf[260];
    snprintf(buf, sizeof buf, "%s", s);
    int tw = mgui_text_width(UI, buf);
    if (tw > w) {
        size_t n = strlen(buf);
        while (n > 1) {
            n--;
            while (n > 1 && (buf[n] & 0xC0) == 0x80) n--;  /* keep UTF-8 sequences whole */
            memcpy(buf + n, "...", 4);
            if ((tw = mgui_text_width(UI, buf)) <= w) break;
        }
    }
    mgui_draw_text(c, UI, x + (w - tw) / 2, y, buf, color);
}

static void fmt_size(char* out, size_t n, long long s) {
    if (s >= (1ll << 30)) snprintf(out, n, "%lld.%lld GiB", s >> 30, ((s >> 20) & 1023) * 10 / 1024);
    else if (s >= (1 << 20)) snprintf(out, n, "%lld.%lld MiB", s >> 20, ((s >> 10) & 1023) * 10 / 1024);
    else if (s >= 1024) snprintf(out, n, "%lld KiB", s >> 10);
    else snprintf(out, n, "%lld B", s);
}

static void draw(void) {
    mgui_canvas c = mgui_canvas_of(g_win);
    mgui_clear(&c, MGUI_BG);
    int fh = mgui_font_height(UI);

    /* navigation row: icon buttons and the path */
    for (int i = 0; i < NB_COUNT; i++) {
        int dis = (i == NB_BACK && !g_nback) || (i == NB_FWD && !g_nfwd) || (i == NB_UP && !strcmp(g_cwd, "/"));
        mgui_button(&c, nav_x(i), 4, 30, 28, "", 0);
        mgui_icon(&c, nav_x(i) + 5, 8, 20, k_nav_icon[i]);
        if (dis) {  /* grey it out */
            mgui_canvas s = mgui_canvas_sub(&c, nav_x(i) + 2, 6, 26, 24);
            for (int y = s.cy0; y < s.cy1; y++)
                for (int x = s.cx0; x < s.cx1; x++) {
                    uint32_t p = c.px[y * c.stride + x];
                    c.px[y * c.stride + x] = ((p >> 1) & 0x7F7F7F) + 0x707070;
                }
        }
    }
    int px = nav_x(NB_COUNT) + 4;
    mgui_fill_rect(&c, px, 6, c.w - px - 6, 24, 0xFFFFFF);
    mgui_bevel(&c, px, 6, c.w - px - 6, 24, 1);
    mgui_canvas pc = mgui_canvas_sub(&c, px + 2, 6, c.w - px - 10, 24);
    mgui_icon(&pc, px + 5, 9, 18, MGUI_ICON_FOLDER_OPEN);
    mgui_draw_text(&pc, UI, px + 28, 6 + (24 - fh) / 2, g_cwd, MGUI_FG);

    /* action row */
    for (int i = 0; i < AB_COUNT; i++) {
        const char* l = i == AB_VIEW ? (g_icons ? "List view" : "Icon view") : k_act[i];
        mgui_button(&c, act_x(i), NAV_H, act_w(i), 24, l, 0);
    }

    /* places */
    mgui_fill_rect(&c, 0, TOOL_H, SIDE_W, c.h - TOOL_H - STATUS_H, 0xE2E5EC);
    mgui_draw_text(&c, mgui_font_ui_bold(), 10, TOOL_H + 5, "Places", 0x505868);
    for (int i = 0; i < g_np; i++) {
        int y = TOOL_H + 26 + i * PLACE_H;
        int here = !strcmp(g_places[i].path, g_cwd);
        if (i == g_drop_place) mgui_fill_rect(&c, 2, y, SIDE_W - 4, PLACE_H, 0x9CC0EC);
        else if (here) mgui_fill_rect(&c, 2, y, SIDE_W - 4, PLACE_H, MGUI_SELECT);
        mgui_icon(&c, 8, y + 3, 20, g_places[i].icon);
        mgui_canvas s = mgui_canvas_sub(&c, 0, y, SIDE_W - 4, PLACE_H);
        mgui_draw_text(&s, UI, 34, y + (PLACE_H - fh) / 2, g_places[i].label, MGUI_FG);
    }

    /* items */
    int mx = main_x(), my = main_y(), mw = main_w(), mh = main_h();
    mgui_fill_rect(&c, mx, my, mw, mh, 0xFFFFFF);
    mgui_bevel(&c, mx - 1, my - 1, mw + 2, mh + 2, 1);
    mgui_canvas area = mgui_canvas_sub(&c, mx, my, mw, mh);
    if (!g_icons) {
        mgui_fill_rect(&area, mx, my, mw, 20, 0xEEF0F4);
        mgui_draw_text(&area, mgui_font_ui_bold(), mx + 34, my + (20 - fh) / 2, "Name", 0x404858);
        mgui_draw_text(&area, mgui_font_ui_bold(), mx + mw - 90, my + (20 - fh) / 2, "Size", 0x404858);
    }
    for (int i = 0; i < g_n; i++) {
        int x, y, w, h;
        if (!item_rect(i, &x, &y, &w, &h)) continue;
        entry* e = &g_ent[i];
        uint32_t bg = i == g_drop ? 0x9CC0EC : e->sel ? MGUI_SELECT : 0;
        if (g_icons) {
            if (bg) mgui_fill_rect(&area, x + 4, y + 2, w - 8, h - 4, bg);
            mgui_icon(&area, x + (w - BIG_ICON) / 2, y + 6, BIG_ICON, e->icon);
            label_centered(&area, x + 4, y + 10 + BIG_ICON, w - 8, e->name, MGUI_FG);
        } else {
            if (bg) mgui_fill_rect(&area, x, y, w, h, bg);
            mgui_icon(&area, x + 8, y + 2, 18, e->icon);
            mgui_canvas s = mgui_canvas_sub(&area, x, y, w - 100, h);
            mgui_draw_text(&s, UI, x + 34, y + (h - fh) / 2, e->name, MGUI_FG);
            char sz[32];
            if (e->dir) snprintf(sz, sizeof sz, "folder");
            else fmt_size(sz, sizeof sz, e->size);
            mgui_draw_text(&area, UI, x + w - 90, y + (h - fh) / 2, sz, 0x606070);
        }
        if (i == g_cur && !g_icons) mgui_rect(&area, x, y, w, h, 0x7090C0);
    }
    if (!g_n) label_centered(&area, mx, my + mh / 2 - 8, mw, "This folder is empty", 0x909098);

    /* scroll bar */
    if (total_lines() > page_lines()) {
        int bh = mh * page_lines() / total_lines();
        if (bh < 16) bh = 16;
        int by = my + (mh - bh) * g_top / (total_lines() - page_lines());
        mgui_fill_rect(&c, mx + mw - 6, by, 4, bh, 0xA0A8B8);
    }

    /* the dragged items follow the pointer */
    if (g_dragging) {
        char t[64];
        int n = nsel();
        if (n == 1) for (int i = 0; i < g_n; i++) { if (g_ent[i].sel) snprintf(t, sizeof t, "%s", g_ent[i].name); }
        else snprintf(t, sizeof t, "%d items", n);
        int tw = mgui_text_width(UI, t);
        mgui_fill_rect(&c, g_mx + 12, g_my + 8, tw + 34, 24, 0xFFF8D0);
        mgui_rect(&c, g_mx + 12, g_my + 8, tw + 34, 24, 0xA09060);
        mgui_icon(&c, g_mx + 15, g_my + 11, 18, n == 1 && g_press >= 0 ? g_ent[g_press].icon : MGUI_ICON_FILES);
        mgui_draw_text(&c, UI, g_mx + 40, g_my + 8 + (24 - fh) / 2, t, MGUI_FG);
    }

    /* status bar or prompt */
    int sy = c.h - STATUS_H;
    mgui_fill_rect(&c, 0, sy, c.w, STATUS_H, 0xD8DAE0);
    if (g_input) {
        const char* q = g_input == IN_RENAME ? "Rename to:" : g_input == IN_MKDIR ? "New folder name:" : g_text;
        int qx = 8 + mgui_draw_text(&c, mgui_font_ui_bold(), 8, sy + (STATUS_H - fh) / 2, q, 0x203050);
        if (g_input != IN_DELETE) {
            int bx = qx + 8;
            mgui_fill_rect(&c, bx, sy + 1, c.w - bx - 6, STATUS_H - 2, 0xFFFFFF);
            int tw = mgui_draw_text(&c, UI, bx + 4, sy + (STATUS_H - fh) / 2, g_text, MGUI_FG);
            mgui_fill_rect(&c, bx + 4 + tw, sy + 3, 1, STATUS_H - 6, MGUI_FG);
        }
    } else {
        mgui_draw_text(&c, UI, 8, sy + (STATUS_H - fh) / 2, g_status, 0x303040);
    }
    mgui_present(g_win);
}

/* ---------------------------------------------------------------- actions */

static void spawn(const char* path, const char* arg) {
    char* argv[3] = {(char*)path, (char*)arg, 0};
    if (mos_spawn(path, argv, environ, 0, MOS_SPAWN_DETACH) < 0) snprintf(g_status, sizeof g_status, "cannot start %s", path);
}

static void open_entry(int i) {
    char p[768];
    join(p, sizeof p, g_ent[i].name);
    if (g_ent[i].dir) {
        go(p, 1);
    } else if (g_ent[i].exec) {
        spawn(p, 0);
        snprintf(g_status, sizeof g_status, "started %s", g_ent[i].name);
    } else if (mgui_icon_for_file(g_ent[i].name, 0, 0, 0) == MGUI_ICON_IMAGE) {
        spawn("/bin/viewer", p);
        snprintf(g_status, sizeof g_status, "opened %s in the viewer", g_ent[i].name);
    } else {
        spawn("/bin/editor", p);
        snprintf(g_status, sizeof g_status, "opened %s in the editor", g_ent[i].name);
    }
}

/* selected paths, one per line (malloc'd) */
static char* selection_text(void) {
    size_t cap = 1, n = 0;
    for (int i = 0; i < g_n; i++) if (g_ent[i].sel) cap += strlen(g_cwd) + strlen(g_ent[i].name) + 3;
    char* s = malloc(cap);
    if (!s) return 0;
    s[0] = 0;
    for (int i = 0; i < g_n; i++) {
        if (!g_ent[i].sel) continue;
        char p[768];
        join(p, sizeof p, g_ent[i].name);
        n += (size_t)snprintf(s + n, cap - n, "%s\n", p);
    }
    return s;
}

static void copy_selection(int cut) {
    int n = nsel();
    if (!n) { snprintf(g_status, sizeof g_status, "select something first"); return; }
    char* s = selection_text();
    if (!s) return;
    if (mgui_clipboard_set(s, strlen(s), MOS_CLIP_FILES) < 0) {
        snprintf(g_status, sizeof g_status, "the clipboard is not available");
        free(s);
        return;
    }
    free(g_cut_text);
    g_cut_text = cut ? s : 0;
    if (!cut) free(s);
    snprintf(g_status, sizeof g_status, "%s %d item(s): paste them in another folder", cut ? "cut" : "copied", n);
}

/* run over each path of a newline-separated list */
static int transfer_list(const char* list, const char* dir, int move, int* fails) {
    int done = 0;
    *fails = 0;
    const char* p = list;
    while (*p) {
        const char* nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len && len < 512) {
            char src[512];
            memcpy(src, p, len);
            src[len] = 0;
            if (transfer(src, dir, move) == 0) done++;
            else (*fails)++;
        }
        p += len + (nl ? 1 : 0);
    }
    return done;
}

static void paste(void) {
    size_t len = 0;
    int kind = 0;
    char* data = mgui_clipboard_get(&len, &kind);
    if (!data) { snprintf(g_status, sizeof g_status, "the clipboard is not available"); return; }
    if (!len) { snprintf(g_status, sizeof g_status, "the clipboard is empty"); free(data); return; }
    if (kind == MOS_CLIP_TEXT) {  /* text becomes a new file */
        char p[768];
        unique_dest(p, sizeof p, g_cwd, "Pasted text.txt");
        int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        int ok = fd >= 0 && write(fd, data, len) == (ssize_t)len;
        if (fd >= 0 && close(fd) < 0) ok = 0;
        free(data);
        load();
        snprintf(g_status, sizeof g_status, ok ? "pasted the text as %s" : "cannot write %s", base_name(p));
        return;
    }
    int move = g_cut_text && !strcmp(g_cut_text, data);
    int fails;
    int done = transfer_list(data, g_cwd, move, &fails);
    if (move) {
        free(g_cut_text);
        g_cut_text = 0;
        mgui_clipboard_set("", 0, MOS_CLIP_TEXT);  /* the originals are gone */
    }
    free(data);
    load();
    if (fails) snprintf(g_status, sizeof g_status, "%s %d item(s), %d failed", move ? "moved" : "copied", done, fails);
    else snprintf(g_status, sizeof g_status, "%s %d item(s)", move ? "moved" : "copied", done);
}

static void drop_on(const char* dir, int copy) {
    char* s = selection_text();
    if (!s) return;
    int fails;
    int done = transfer_list(s, dir, !copy, &fails);
    free(s);
    load();
    snprintf(g_status, sizeof g_status, "%s %d item(s) to %s%s", copy ? "copied" : "moved", done, dir, fails ? " (some failed)" : "");
}

static void start_input(int kind, const char* initial) {
    g_input = kind;
    snprintf(g_text, sizeof g_text, "%s", initial);
    g_tlen = (int)strlen(g_text);
}

static void finish_input(void) {
    int kind = g_input;
    g_input = IN_NONE;
    if (kind == IN_DELETE) {
        int done = 0, fails = 0;
        for (int i = 0; i < g_n; i++) {
            if (!g_ent[i].sel) continue;
            char p[768];
            join(p, sizeof p, g_ent[i].name);
            if (remove_tree(p, 0) == 0) done++;
            else fails++;
        }
        load();
        snprintf(g_status, sizeof g_status, "deleted %d item(s)%s", done, fails ? ", some could not be deleted" : "");
        return;
    }
    if (!g_tlen || strchr(g_text, '/') || !strcmp(g_text, ".") || !strcmp(g_text, "..")) {
        snprintf(g_status, sizeof g_status, "not a valid name");
        return;
    }
    char p[768];
    join(p, sizeof p, g_text);
    if (kind == IN_MKDIR) {
        if (mkdir(p, 0755) == 0) snprintf(g_status, sizeof g_status, "created %s", g_text);
        else snprintf(g_status, sizeof g_status, "cannot create %s: %s", g_text, strerror(errno));
    } else if (kind == IN_RENAME && g_cur >= 0) {
        char old[768];
        join(old, sizeof old, g_ent[g_cur].name);
        if (strcmp(old, p) && exists(p)) snprintf(g_status, sizeof g_status, "%s already exists", g_text);
        else if (rename(old, p) == 0) snprintf(g_status, sizeof g_status, "renamed to %s", g_text);
        else snprintf(g_status, sizeof g_status, "cannot rename: %s", strerror(errno));
    }
    char keep[256];
    snprintf(keep, sizeof keep, "%s", g_text);
    char st[256];
    snprintf(st, sizeof st, "%s", g_status);
    load();
    snprintf(g_status, sizeof g_status, "%s", st);
    for (int i = 0; i < g_n; i++)
        if (!strcmp(g_ent[i].name, keep)) { select_only(i); ensure_visible(i); }
}

static void action(int i) {
    switch (i) {
    case AB_NEW: {
        char p[768];
        unique_dest(p, sizeof p, g_cwd, "New folder");
        start_input(IN_MKDIR, base_name(p));
        break;
    }
    case AB_RENAME:
        if (g_cur < 0 || !g_ent[g_cur].sel) { snprintf(g_status, sizeof g_status, "select an item first"); break; }
        start_input(IN_RENAME, g_ent[g_cur].name);
        break;
    case AB_COPY: copy_selection(0); break;
    case AB_CUT: copy_selection(1); break;
    case AB_PASTE: paste(); break;
    case AB_DELETE: {
        int n = nsel();
        if (!n) { snprintf(g_status, sizeof g_status, "select something first"); break; }
        char q[256];
        if (n == 1) {
            for (int k = 0; k < g_n; k++)
                if (g_ent[k].sel) snprintf(q, sizeof q, "Delete \"%.180s\"%s? Enter deletes, Esc keeps it.", g_ent[k].name, g_ent[k].dir ? " and everything in it" : "");
        } else {
            snprintf(q, sizeof q, "Delete %d items? Enter deletes, Esc keeps them.", n);
        }
        start_input(IN_DELETE, q);
        break;
    }
    case AB_TERM: chdir(g_cwd); spawn("/bin/terminal", 0); break;
    case AB_VIEW: g_icons = !g_icons; ensure_visible(g_cur); clamp_top(); break;
    }
}

static void input_key(const mos_event* ev) {
    if (ev->key == MOS_KEY_ESC) { g_input = IN_NONE; snprintf(g_status, sizeof g_status, "cancelled"); return; }
    if (ev->key == MOS_KEY_ENTER) { finish_input(); return; }
    if (g_input == IN_DELETE) return;
    if (((ev->mods & MOS_MOD_CTRL) && (ev->key | 32) == 'v') || ((ev->mods & MOS_MOD_SHIFT) && ev->key == MOS_KEY_INSERT)) {
        g_tlen += mgui_clipboard_paste_line(g_text, sizeof g_text);
        return;
    }
    if (ev->key == MOS_KEY_BACKSPACE) {
        while (g_tlen > 0 && (g_text[g_tlen - 1] & 0xC0) == 0x80) g_tlen--;
        if (g_tlen > 0) g_tlen--;
        g_text[g_tlen] = 0;
        return;
    }
    uint32_t ch = ev->ch;
    if (ch < 32 || ch == 127) return;
    char u[4];
    int n = 0;  /* encode as UTF-8 */
    if (ch < 0x80) u[n++] = (char)ch;
    else if (ch < 0x800) { u[n++] = (char)(0xC0 | ch >> 6); u[n++] = (char)(0x80 | (ch & 63)); }
    else if (ch < 0x10000) { u[n++] = (char)(0xE0 | ch >> 12); u[n++] = (char)(0x80 | ((ch >> 6) & 63)); u[n++] = (char)(0x80 | (ch & 63)); }
    if (g_tlen + n < (int)sizeof g_text - 1) {
        memcpy(g_text + g_tlen, u, (size_t)n);
        g_tlen += n;
        g_text[g_tlen] = 0;
    }
}

static void move_cursor(int to, int shift) {
    if (!g_n) return;
    if (to < 0) to = 0;
    if (to >= g_n) to = g_n - 1;
    if (shift && g_anchor >= 0) {
        for (int k = 0; k < g_n; k++) g_ent[k].sel = (k >= g_anchor && k <= to) || (k <= g_anchor && k >= to);
        g_cur = to;
    } else {
        select_only(to);
    }
    ensure_visible(to);
}

static void key(const mos_event* ev) {
    int ctrl = ev->mods & MOS_MOD_CTRL, shift = ev->mods & MOS_MOD_SHIFT, alt = ev->mods & MOS_MOD_ALT;
    if (ctrl) {
        switch (ev->key) {
        case 'a': for (int i = 0; i < g_n; i++) g_ent[i].sel = 1; break;
        case 'c': action(AB_COPY); break;
        case 'x': action(AB_CUT); break;
        case 'v': action(AB_PASTE); break;
        case 'n': action(AB_NEW); break;
        case 't': action(AB_TERM); break;
        case 'r': load(); load_places(); break;
        case 'q': case 'w': mgui_destroy(g_win); exit(0);
        }
        return;
    }
    if (alt) {
        if (ev->key == MOS_KEY_LEFT) go_back();
        else if (ev->key == MOS_KEY_RIGHT) go_forward();
        else if (ev->key == MOS_KEY_UP) go_up();
        return;
    }
    int step = g_icons ? cols() : 1;
    int cur = g_cur < 0 ? -1 : g_cur;
    switch (ev->key) {
    case MOS_KEY_DOWN: move_cursor(cur < 0 ? 0 : cur + step, shift); break;
    case MOS_KEY_UP: move_cursor(cur < 0 ? 0 : cur - step, shift); break;
    case MOS_KEY_RIGHT: if (g_icons) move_cursor(cur + 1, shift); break;
    case MOS_KEY_LEFT: if (g_icons) move_cursor(cur < 1 ? 0 : cur - 1, shift); break;
    case MOS_KEY_HOME: move_cursor(0, shift); break;
    case MOS_KEY_END: move_cursor(g_n - 1, shift); break;
    case MOS_KEY_PGDN: move_cursor(cur + step * page_lines(), shift); break;
    case MOS_KEY_PGUP: move_cursor(cur - step * page_lines(), shift); break;
    case MOS_KEY_ENTER: if (g_cur >= 0) open_entry(g_cur); break;
    case MOS_KEY_BACKSPACE: go_up(); break;
    case MOS_KEY_DELETE: action(AB_DELETE); break;
    case MOS_KEY_F1 + 1: action(AB_RENAME); break;             /* F2 */
    case MOS_KEY_F1 + 4: load(); load_places(); break;         /* F5 */
    default:
        /* type-to-find: jump to the next name starting with the letter */
        if (ev->ch > 32 && ev->ch < 127 && g_n) {
            for (int k = 1; k <= g_n; k++) {
                int i = (cur + k) % g_n;
                if (i < 0) i += g_n;
                char a = g_ent[i].name[0], b = (char)ev->ch;
                if ((a | 32) == (b | 32)) { move_cursor(i, 0); break; }
            }
        }
    }
}

static void mouse_down(const mos_event* ev) {
    g_press = -1;
    g_mx = ev->x;
    g_my = ev->y;
    if (ev->y < NAV_H) {
        for (int i = 0; i < NB_COUNT; i++)
            if (ev->x >= nav_x(i) && ev->x < nav_x(i) + 30) {
                if (i == NB_BACK) go_back();
                else if (i == NB_FWD) go_forward();
                else if (i == NB_UP) go_up();
                else go(g_places[0].path, 1);
            }
        return;
    }
    if (ev->y < TOOL_H) {
        for (int i = 0; i < AB_COUNT; i++)
            if (ev->x >= act_x(i) && ev->x < act_x(i) + act_w(i)) action(i);
        return;
    }
    if (g_input) g_input = IN_NONE;  /* clicking elsewhere cancels a prompt */
    int p = place_at(ev->x, ev->y);
    if (p >= 0) { go(g_places[p].path, 1); return; }
    int i = item_at(ev->x, ev->y);
    long now = mos_uptime_ms();
    if (i < 0) {
        if (!(ev->mods & MOS_MOD_CTRL)) select_only(-1);
        g_last_idx = -1;
        return;
    }
    if (i == g_last_idx && now - g_last_click < 500 && !(ev->mods & (MOS_MOD_CTRL | MOS_MOD_SHIFT))) {
        g_last_idx = -1;
        open_entry(i);
        return;
    }
    g_last_idx = i;
    g_last_click = now;
    if (ev->mods & MOS_MOD_CTRL) {
        g_ent[i].sel = !g_ent[i].sel;
        g_cur = g_anchor = i;
    } else if (ev->mods & MOS_MOD_SHIFT) {
        move_cursor(i, 1);
    } else if (!g_ent[i].sel) {
        select_only(i);
    } else {
        g_cur = i;  /* keep a multiple selection so it can be dragged */
    }
    g_press = i;
    g_press_x = ev->x;
    g_press_y = ev->y;
    g_dragging = 0;
}

static void mouse_move(const mos_event* ev) {
    g_mx = ev->x;
    g_my = ev->y;
    if (g_press < 0 || !(ev->button & 1)) return;
    if (!g_dragging) {
        int dx = ev->x - g_press_x, dy = ev->y - g_press_y;
        if (dx * dx + dy * dy < 36) return;
        g_dragging = 1;
        if (!g_ent[g_press].sel) select_only(g_press);
    }
    g_drop = item_at(ev->x, ev->y);
    if (g_drop >= 0 && (!g_ent[g_drop].dir || g_ent[g_drop].sel)) g_drop = -1;
    g_drop_place = place_at(ev->x, ev->y);
}

static void mouse_up(const mos_event* ev) {
    if (g_dragging) {
        int copy = (ev->mods & MOS_MOD_CTRL) != 0;
        if (g_drop >= 0) {
            char p[768];
            join(p, sizeof p, g_ent[g_drop].name);
            drop_on(p, copy);
        } else if (g_drop_place >= 0) {
            drop_on(g_places[g_drop_place].path, copy);
        }
    } else if (g_press >= 0 && !(ev->mods & (MOS_MOD_CTRL | MOS_MOD_SHIFT)) && g_press < g_n) {
        select_only(g_press);  /* a plain click on a multiple selection keeps only that item */
    }
    g_press = -1;
    g_dragging = 0;
    g_drop = g_drop_place = -1;
}

int main(int argc, char** argv) {
    if (argc > 1) snprintf(g_cwd, sizeof g_cwd, "%s", argv[1]);
    g_win = mgui_create("Files", -1, -1, 720, 480, MOS_WIN_DECORATED | MOS_WIN_RESIZABLE);
    if (!g_win) return 1;
    load_places();
    load();
    draw();
    for (;;) {
        mos_event ev;
        if (mgui_next_event(g_win, &ev, 0) <= 0) continue;
        int redraw = 1;
        switch (ev.type) {
        case MOS_EV_CLOSE: mgui_destroy(g_win); return 0;
        case MOS_EV_RESIZE: mgui_resize(g_win, (int)ev.w, (int)ev.h); clamp_top(); break;
        case MOS_EV_MOUSE_DOWN: if (ev.button & 1) mouse_down(&ev); break;
        case MOS_EV_MOUSE_MOVE:
            mouse_move(&ev);
            redraw = g_dragging;
            break;
        case MOS_EV_MOUSE_UP: mouse_up(&ev); break;
        case MOS_EV_MOUSE_WHEEL: g_top -= ev.wheel * (g_icons ? 1 : 3); clamp_top(); break;
        case MOS_EV_KEY_DOWN:
            if (g_input) input_key(&ev);
            else key(&ev);
            break;
        case MOS_EV_FOCUS: if (ev.button) load_places(); break;  /* volumes may have come or gone */
        default: redraw = 0;
        }
        if (redraw) draw();
    }
}
