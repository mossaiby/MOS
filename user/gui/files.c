/* MOS file manager: browse directories, open files in the editor, run programs,
 * create folders and delete entries. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>
#include <mos/mos.h>
#include <mos/mosgui.h>
#define UI mgui_font_ui()

#define ROW_H 20
#define TOOL_H 32
#define MAX_ENT 512

typedef struct {
    char name[64];
    int dir;
    long size;
} entry;

static mgui_window* g_win;
static char g_cwd[256] = "/";
static entry g_ent[MAX_ENT];
static int g_n, g_sel = -1, g_top;
static char g_status[128];
static long g_last_click;
static int g_last_idx = -1;

static int cmp(const void* a, const void* b) {
    const entry *x = a, *y = b;
    if (x->dir != y->dir) return y->dir - x->dir;
    return strcmp(x->name, y->name);
}

static void join(char* out, size_t n, const char* name) {
    snprintf(out, n, "%s%s%s", g_cwd, strcmp(g_cwd, "/") ? "/" : "", name);
}

static void load(void) {
    g_n = 0;
    g_sel = -1;
    g_top = 0;
    DIR* d = opendir(g_cwd);
    if (!d) {
        snprintf(g_status, sizeof g_status, "cannot open %s", g_cwd);
        return;
    }
    struct dirent* e;
    while ((e = readdir(d)) && g_n < MAX_ENT) {
        if (e->d_name[0] == '.') continue;
        entry* x = &g_ent[g_n++];
        strncpy(x->name, e->d_name, sizeof x->name - 1);
        x->name[sizeof x->name - 1] = 0;
        char p[320];
        join(p, sizeof p, x->name);
        struct stat st;
        x->dir = stat(p, &st) == 0 && S_ISDIR(st.st_mode);
        x->size = x->dir ? 0 : (long)st.st_size;
    }
    closedir(d);
    qsort(g_ent, g_n, sizeof(entry), cmp);
    snprintf(g_status, sizeof g_status, "%d item(s)", g_n);
}

static const char* k_buttons[] = {"Up", "Refresh", "New folder", "Delete", "Terminal"};
#define NBTN 5
static int btn_x(int i) {
    int x = 6;
    for (int k = 0; k < i; k++) x += mgui_text_width(UI, k_buttons[k]) + 24;
    return x;
}

static int visible_rows(void) { return (g_win->h - TOOL_H - 24 - 22) / ROW_H; }

static void draw(void) {
    mgui_canvas c = mgui_canvas_of(g_win);
    mgui_clear(&c, MGUI_BG);
    for (int i = 0; i < NBTN; i++) mgui_button(&c, btn_x(i), 4, mgui_text_width(UI, k_buttons[i]) + 16, 24, k_buttons[i], 0);
    /* path bar */
    mgui_fill_rect(&c, 4, TOOL_H, c.w - 8, 22, 0xFFFFFF);
    mgui_bevel(&c, 4, TOOL_H, c.w - 8, 22, 1);
    mgui_draw_text(&c, mgui_font_ui_bold(), 10, TOOL_H + 3, g_cwd, MGUI_FG);
    int y0 = TOOL_H + 26;
    int rows = visible_rows();
    mgui_fill_rect(&c, 4, y0, c.w - 8, rows * ROW_H, 0xFFFFFF);
    for (int r = 0; r < rows && g_top + r < g_n; r++) {
        int i = g_top + r;
        int y = y0 + r * ROW_H;
        if (i == g_sel) mgui_fill_rect(&c, 4, y, c.w - 8, ROW_H, MGUI_SELECT);
        /* icon */
        if (g_ent[i].dir) {
            mgui_fill_rect(&c, 10, y + 5, 16, 11, 0xE0B040);
            mgui_fill_rect(&c, 10, y + 3, 7, 3, 0xE0B040);
        } else {
            mgui_fill_rect(&c, 12, y + 2, 12, 16, 0xFFFFFF);
            mgui_rect(&c, 12, y + 2, 12, 16, 0x8090A0);
            mgui_fill_rect(&c, 14, y + 7, 8, 1, 0x8090A0);
            mgui_fill_rect(&c, 14, y + 10, 8, 1, 0x8090A0);
        }
        mgui_canvas clip = mgui_canvas_sub(&c, 4, y, c.w - 120, ROW_H);
        mgui_draw_text(&clip, UI, 34, y + 2, g_ent[i].name, MGUI_FG);
        if (!g_ent[i].dir) {
            char sz[32];
            if (g_ent[i].size >= 1024) snprintf(sz, sizeof sz, "%ld KiB", g_ent[i].size / 1024);
            else snprintf(sz, sizeof sz, "%ld B", g_ent[i].size);
            mgui_draw_text(&c, UI, c.w - 12 - mgui_text_width(UI, sz), y + 2, sz, 0x606070);
        }
    }
    mgui_fill_rect(&c, 0, c.h - 20, c.w, 20, 0xD8DAE0);
    mgui_draw_text(&c, UI, 8, c.h - 18, g_status, 0x303040);
    mgui_present(g_win);
}

static void spawn(const char* path, const char* arg) {
    char* argv[3] = {(char*)path, (char*)arg, 0};
    if (mos_spawn(path, argv, environ, 0, MOS_SPAWN_DETACH) < 0) snprintf(g_status, sizeof g_status, "cannot start %s", path);
}

static void open_entry(int i) {
    char p[320];
    join(p, sizeof p, g_ent[i].name);
    if (g_ent[i].dir) {
        strncpy(g_cwd, p, sizeof g_cwd - 1);
        load();
    } else if (!strncmp(g_cwd, "/bin", 4)) {
        spawn(p, 0);
        snprintf(g_status, sizeof g_status, "started %s", g_ent[i].name);
    } else {
        spawn("/bin/editor", p);
        snprintf(g_status, sizeof g_status, "opened %s in the editor", g_ent[i].name);
    }
}

static void button(int i) {
    char p[320];
    switch (i) {
    case 0: {
        char* s = strrchr(g_cwd, '/');
        if (s && s != g_cwd) *s = 0;
        else strcpy(g_cwd, "/");
        load();
        break;
    }
    case 1: load(); break;
    case 2:
        for (int k = 1; k < 100; k++) {
            char name[32];
            snprintf(name, sizeof name, "folder%d", k);
            join(p, sizeof p, name);
            struct stat st;
            if (stat(p, &st) != 0) {
                if (mkdir(p, 0755) == 0) { load(); snprintf(g_status, sizeof g_status, "created %s", name); }
                else snprintf(g_status, sizeof g_status, "cannot create folder");
                break;
            }
        }
        break;
    case 3:
        if (g_sel < 0) { snprintf(g_status, sizeof g_status, "select an entry first"); break; }
        join(p, sizeof p, g_ent[g_sel].name);
        if ((g_ent[g_sel].dir ? rmdir(p) : unlink(p)) == 0) { load(); snprintf(g_status, sizeof g_status, "deleted"); }
        else snprintf(g_status, sizeof g_status, "delete failed (directory not empty?)");
        break;
    case 4: chdir(g_cwd); spawn("/bin/terminal", 0); break;
    }
}

int main(int argc, char** argv) {
    if (argc > 1) strncpy(g_cwd, argv[1], sizeof g_cwd - 1);
    g_win = mgui_create("Files", -1, -1, 520, 420, MOS_WIN_DECORATED | MOS_WIN_RESIZABLE);
    if (!g_win) return 1;
    load();
    draw();
    for (;;) {
        mos_event ev;
        if (mgui_next_event(g_win, &ev, 0) <= 0) continue;
        int redraw = 1;
        if (ev.type == MOS_EV_CLOSE) break;
        if (ev.type == MOS_EV_RESIZE) {
            mgui_resize(g_win, (int)ev.w, (int)ev.h);
        } else if (ev.type == MOS_EV_MOUSE_DOWN) {
            if (ev.y < TOOL_H) {
                for (int i = 0; i < NBTN; i++)
                    if (ev.x >= btn_x(i) && ev.x < btn_x(i) + mgui_text_width(UI, k_buttons[i]) + 16) button(i);
            } else if (ev.y >= TOOL_H + 26) {
                int i = g_top + (ev.y - TOOL_H - 26) / ROW_H;
                long now = mos_uptime_ms();
                if (i < g_n) {
                    if (i == g_last_idx && now - g_last_click < 500) open_entry(i);
                    else g_sel = i;
                    g_last_idx = i;
                    g_last_click = now;
                }
            }
        } else if (ev.type == MOS_EV_MOUSE_WHEEL) {
            g_top -= ev.wheel * 3;
            if (g_top > g_n - visible_rows()) g_top = g_n - visible_rows();
            if (g_top < 0) g_top = 0;
        } else if (ev.type == MOS_EV_KEY_DOWN) {
            if (ev.key == MOS_KEY_DOWN && g_sel < g_n - 1) g_sel++;
            else if (ev.key == MOS_KEY_UP && g_sel > 0) g_sel--;
            else if (ev.key == MOS_KEY_ENTER && g_sel >= 0) open_entry(g_sel);
            else if (ev.key == MOS_KEY_BACKSPACE) button(0);
            if (g_sel >= 0 && g_sel < g_top) g_top = g_sel;
            if (g_sel >= g_top + visible_rows()) g_top = g_sel - visible_rows() + 1;
        } else {
            redraw = 0;
        }
        if (redraw) draw();
    }
    mgui_destroy(g_win);
    return 0;
}
