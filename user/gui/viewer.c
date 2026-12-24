/* MOS image viewer: shows PNG, JPEG, BMP and PPM files scaled to the window, steps through the
 * other images in the same folder, and sets the desktop background.
 *
 *   viewer FILE                        open FILE
 *   viewer --background FILE [MODE]    set the desktop background without opening a window
 *                                      (MODE: fill, fit, stretch, center, tile; none removes it)
 *
 * Keys: Left/Right previous/next image, B set as background, M change the background mode,
 * Esc close. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <unistd.h>
#include <mos/mos.h>
#include <mos/mosgui.h>
#define UI mgui_font_ui()
#define BAR_H 40
#define STATUS_H 24

static mgui_window* g_win;
static char g_path[512];
static uint32_t* g_img;          /* decoded image, or NULL with g_err set */
static int g_iw, g_ih;
static char g_err[128];
static uint32_t* g_view;         /* g_img scaled for the current window */
static int g_vw, g_vh, g_view_for_w = -1, g_view_for_h = -1;
static char g_status[200];
static int g_mode;               /* index into k_modes */
static const char* const k_modes[] = {"fill", "fit", "stretch", "center", "tile"};
static const char* const k_mode_label[] = {"Fill", "Fit", "Stretch", "Center", "Tile"};

enum { B_PREV, B_NEXT, B_SET, B_MODE, B_COUNT };
static const char* k_btn[B_COUNT] = {"< Previous", "Next >", "Set as background", 0};
static int g_bx[B_COUNT], g_bw[B_COUNT];

static const char* base_name(const char* p) {
    const char* s = strrchr(p, '/');
    return s ? s + 1 : p;
}

static void open_image(const char* path) {
    free(g_img);
    free(g_view);
    g_img = g_view = 0;
    g_view_for_w = -1;
    g_err[0] = 0;
    snprintf(g_path, sizeof g_path, "%s", path);
    long t0 = mos_uptime_ms();
    g_img = mgui_image_load(path, &g_iw, &g_ih);
    if (!g_img) snprintf(g_err, sizeof g_err, "Cannot show this file: %s", mgui_image_error());
    else snprintf(g_status, sizeof g_status, "%d x %d pixels, decoded in %ld ms", g_iw, g_ih, mos_uptime_ms() - t0);
    char title[160];
    snprintf(title, sizeof title, "%s - Viewer", base_name(path));
    mgui_set_title(g_win, title);
}

/* the image files of the current folder, sorted; returns the count (names malloc'd) */
static int folder_images(char*** out, char* dir, size_t dirn) {
    snprintf(dir, dirn, "%s", g_path);
    char* slash = strrchr(dir, '/');
    if (slash == dir) slash[1] = 0;
    else if (slash) *slash = 0;
    else snprintf(dir, dirn, ".");
    DIR* d = opendir(dir);
    char** names = 0;
    int n = 0, cap = 0;
    struct dirent* e;
    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.' || mgui_icon_for_file(e->d_name, 0, 0, 0) != MGUI_ICON_IMAGE) continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 32;
            char** t = realloc(names, (size_t)cap * sizeof *names);
            if (!t) break;
            names = t;
        }
        names[n++] = strdup(e->d_name);
    }
    if (d) closedir(d);
    for (int i = 1; i < n; i++)   /* insertion sort: folders are small */
        for (int k = i; k > 0 && strcmp(names[k - 1], names[k]) > 0; k--) {
            char* t = names[k];
            names[k] = names[k - 1];
            names[k - 1] = t;
        }
    *out = names;
    return n;
}

static void step(int dir_step) {
    char dir[512];
    char** names;
    int n = folder_images(&names, dir, sizeof dir);
    const char* me = base_name(g_path);
    int cur = -1;
    for (int i = 0; i < n; i++)
        if (!strcmp(names[i], me)) cur = i;
    if (n > 1 || (n == 1 && cur < 0)) {
        int next = cur < 0 ? 0 : (cur + dir_step + n) % n;
        char p[768];
        snprintf(p, sizeof p, "%s%s%s", dir, dir[strlen(dir) - 1] == '/' ? "" : "/", names[next]);
        open_image(p);
    } else snprintf(g_status, sizeof g_status, "no other images in this folder");
    for (int i = 0; i < n; i++) free(names[i]);
    free(names);
}

static void set_background(void) {
    if (!g_img) return;
    char abs_path[768];
    if (g_path[0] == '/') snprintf(abs_path, sizeof abs_path, "%s", g_path);
    else {
        char cwd[256];
        if (!getcwd(cwd, sizeof cwd)) strcpy(cwd, "/");
        snprintf(abs_path, sizeof abs_path, "%s/%s", cwd, g_path);
    }
    if (mgui_set_wallpaper(abs_path, k_modes[g_mode]) == 0)
        snprintf(g_status, sizeof g_status, "desktop background set (%s)", k_modes[g_mode]);
    else snprintf(g_status, sizeof g_status, "could not write ~/.desktop.conf");
}

static void draw(int pressed) {
    mgui_canvas c = mgui_canvas_of(g_win);
    mgui_clear(&c, MGUI_BG);
    /* toolbar */
    char mode_label[40];
    snprintf(mode_label, sizeof mode_label, "Mode: %s", k_mode_label[g_mode]);
    k_btn[B_MODE] = mode_label;
    int x = 8;
    for (int i = 0; i < B_COUNT; i++) {
        g_bw[i] = mgui_text_width(UI, k_btn[i]) + 24;
        g_bx[i] = x;
        mgui_button(&c, x, 7, g_bw[i], BAR_H - 14, k_btn[i], pressed == i);
        x += g_bw[i] + (i == B_NEXT ? 18 : 6);
    }
    mgui_fill_rect(&c, 0, BAR_H - 1, c.w, 1, 0xB8BCC8);
    /* image area: a checkerboard shows through transparent pixels */
    int ax = 0, ay = BAR_H, aw = c.w, ah = c.h - BAR_H - STATUS_H;
    mgui_fill_rect(&c, ax, ay, aw, ah, 0x2B2D33);
    if (g_img && aw > 0 && ah > 0) {
        if (g_view_for_w != aw || g_view_for_h != ah) {
            /* fit inside the area, never enlarged */
            int dw = g_iw, dh = g_ih;
            if (dw > aw || dh > ah) {
                if ((long)aw * g_ih <= (long)ah * g_iw) {
                    dw = aw;
                    dh = (int)((long)g_ih * aw / g_iw);
                } else {
                    dh = ah;
                    dw = (int)((long)g_iw * ah / g_ih);
                }
                if (dw < 1) dw = 1;
                if (dh < 1) dh = 1;
            }
            free(g_view);
            g_view = dw == g_iw && dh == g_ih ? 0 : mgui_image_scale(g_img, g_iw, g_ih, dw, dh);
            g_vw = dw;
            g_vh = dh;
            g_view_for_w = aw;
            g_view_for_h = ah;
        }
        const uint32_t* src = g_view ? g_view : g_img;
        int ox = ax + (aw - g_vw) / 2, oy = ay + (ah - g_vh) / 2;
        for (int y = 0; y < g_vh; y++) {
            int dy = oy + y;
            if (dy < c.cy0 || dy >= c.cy1) continue;
            uint32_t* d = c.px + (size_t)dy * c.stride;
            const uint32_t* s = src + (size_t)y * g_vw;
            for (int xx = 0; xx < g_vw; xx++) {
                int dx = ox + xx;
                if (dx < c.cx0 || dx >= c.cx1) continue;
                uint32_t p = s[xx], a = p >> 24;
                if (a == 255) {
                    d[dx] = p & 0xFFFFFF;
                    continue;
                }
                uint32_t q = ((xx >> 3) ^ (y >> 3)) & 1 ? 0xC8C8C8 : 0xF0F0F0, na = 255 - a;
                uint32_t rb = ((p & 0xFF00FF) * a + (q & 0xFF00FF) * na + 0x800080) >> 8 & 0xFF00FF;
                uint32_t g = ((p & 0xFF00) * a + (q & 0xFF00) * na + 0x8000) >> 8 & 0xFF00;
                d[dx] = rb | g;
            }
        }
    } else if (g_err[0]) {
        int tw = mgui_text_width(UI, g_err);
        mgui_draw_text(&c, UI, ax + (aw - tw) / 2, ay + ah / 2 - 8, g_err, 0xF0C0C0);
    }
    /* status line */
    int sy = c.h - STATUS_H;
    mgui_fill_rect(&c, 0, sy, c.w, STATUS_H, 0xE4E6EC);
    mgui_fill_rect(&c, 0, sy, c.w, 1, 0xB8BCC8);
    char line[300];
    snprintf(line, sizeof line, "%s   %s", base_name(g_path), g_status);
    mgui_draw_text(&c, UI, 8, sy + 4, line, MGUI_FG);
    mgui_present(g_win);
}

static int button_at(int x, int y) {
    if (y < 7 || y >= BAR_H - 7) return -1;
    for (int i = 0; i < B_COUNT; i++)
        if (x >= g_bx[i] && x < g_bx[i] + g_bw[i]) return i;
    return -1;
}

static void do_button(int b) {
    if (b == B_PREV) step(-1);
    else if (b == B_NEXT) step(1);
    else if (b == B_SET) set_background();
    else if (b == B_MODE) {
        g_mode = (g_mode + 1) % 5;
        snprintf(g_status, sizeof g_status, "background mode: %s (press Set as background to apply)", k_modes[g_mode]);
    }
}

int main(int argc, char** argv) {
    if (argc >= 3 && !strcmp(argv[1], "--background")) {
        const char* mode = argc > 3 ? argv[3] : "fill";
        if (strcmp(argv[2], "none")) {
            int w, h;
            uint32_t* px = mgui_image_load(argv[2], &w, &h);
            if (!px) {
                fprintf(stderr, "viewer: %s: %s\n", argv[2], mgui_image_error());
                return 1;
            }
            free(px);
        } else mode = "none";
        if (mgui_set_wallpaper(argv[2], mode) < 0) {
            fprintf(stderr, "viewer: cannot set the background (bad mode, or ~/.desktop.conf not writable)\n");
            return 1;
        }
        return 0;
    }
    if (argc < 2) {
        fprintf(stderr, "usage: viewer FILE\n       viewer --background FILE|none [fill|fit|stretch|center|tile]\n");
        return 2;
    }
    g_win = mgui_create("Viewer", -1, -1, 800, 600, MOS_WIN_DECORATED | MOS_WIN_RESIZABLE);
    if (!g_win) return 1;
    open_image(argv[1]);
    draw(-1);
    for (;;) {
        mos_event ev;
        if (mgui_next_event(g_win, &ev, 0) <= 0) continue;
        if (ev.type == MOS_EV_CLOSE) break;
        if (ev.type == MOS_EV_RESIZE) {
            mgui_resize(g_win, (int)ev.w, (int)ev.h);
            draw(-1);
        } else if (ev.type == MOS_EV_MOUSE_DOWN) {
            int b = button_at(ev.x, ev.y);
            if (b >= 0) {
                draw(b);
                do_button(b);
                draw(-1);
            }
        } else if (ev.type == MOS_EV_KEY_DOWN) {
            if (ev.key == MOS_KEY_ESC) break;
            if (ev.key == MOS_KEY_LEFT) do_button(B_PREV);
            else if (ev.key == MOS_KEY_RIGHT || ev.ch == ' ') do_button(B_NEXT);
            else if (ev.ch == 'b' || ev.ch == 'B') do_button(B_SET);
            else if (ev.ch == 'm' || ev.ch == 'M') do_button(B_MODE);
            else continue;
            draw(-1);
        }
    }
    mgui_destroy(g_win);
    return 0;
}
