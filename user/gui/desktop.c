/* MOS desktop: background, launcher icons, task bar with start menu, window buttons and clock.
 * The layout is read from /etc/desktop.conf (see that file for the syntax), then from the user's
 * ~/.desktop.conf, which overrides it and is re-read when it changes (the image viewer's
 * "Set as background" writes it). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <signal.h>
#include <sys/stat.h>
#include <mos/mos.h>
#include <mos/mosgui.h>
#define UI mgui_font_ui()
#define UIB mgui_font_ui_bold()

#define MAX_LAUNCHERS 24

typedef struct {
    char name[32];
    char path[96];   /* program and arguments */
    int x, y;
    int icon;        /* MGUI_ICON_*, or -1: a letter tile */
} launcher;

static struct {
    int gradient;
    uint32_t bg1, bg2;
    int panel_top;
    int panel_h;
    uint32_t panel_color, panel_text;
    int icon_size;
    uint32_t icon_color, icon_text;
    char wallpaper_text[64];
    char wallpaper[160];   /* background image, or "" */
    int wp_mode;
    launcher l[MAX_LAUNCHERS];
    int nl;
    char autostart[8][96];
    int nauto;
} cfg;

static mgui_window *g_desk, *g_panel, *g_menu;
static int g_sw, g_sh, g_selected = -1;   /* the first monitor's size (task bar, menu, wallpaper) */
static int g_dw, g_dh;                      /* the whole desktop: every monitor */
static int g_nscr = 1;
static struct { int x, y, w, h; } g_scr[4];

/* The monitors (two with a two-output virtio-gpu), side by side; the first at (0, 0). */
static void set_screens(int dw, int dh) {
    mos_screen_info si;
    g_dw = dw;
    g_dh = dh;
    g_nscr = 0;
    if (mgui_screen(&si) == 0 && (int)si.width == dw && (int)si.height == dh)
        for (uint32_t i = 0; i < si.nscreens && i < 4; i++) {
            g_scr[g_nscr].x = si.screens[i].x;
            g_scr[g_nscr].y = si.screens[i].y;
            g_scr[g_nscr].w = (int)si.screens[i].w;
            g_scr[g_nscr].h = (int)si.screens[i].h;
            g_nscr++;
        }
    if (!g_nscr) {
        g_scr[0].x = g_scr[0].y = 0;
        g_scr[0].w = dw;
        g_scr[0].h = dh;
        g_nscr = 1;
    }
    g_sw = g_scr[0].w;
    g_sh = g_scr[0].h;
}
static long g_last_click;
static int g_last_icon = -1;

static uint32_t parse_color(const char* s) {
    if (*s == '#') s++;
    return (uint32_t)strtoul(s, 0, 16);
}

static char* trim(char* s) {
    while (*s == ' ' || *s == '\t') s++;
    char* e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n' || e[-1] == '\r')) *--e = 0;
    return s;
}

enum { WP_FILL, WP_FIT, WP_STRETCH, WP_CENTER, WP_TILE };
static const char* const k_wp_modes[] = {"fill", "fit", "stretch", "center", "tile"};

static void parse_config(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char* s = trim(line);
        if (!*s || *s == '#') continue;
        char* eq = strchr(s, '=');
        if (!eq) continue;
        *eq = 0;
        char* key = trim(s);
        char* val = trim(eq + 1);
        if (!strcmp(key, "background")) {
            char a[16] = "", b[16] = "", kind[16] = "";
            sscanf(val, "%15s %15s %15s", kind, a, b);
            cfg.gradient = !strcmp(kind, "gradient");
            cfg.bg1 = parse_color(cfg.gradient ? a : kind[0] == '#' ? kind : a);
            cfg.bg2 = cfg.gradient ? parse_color(b) : cfg.bg1;
        } else if (!strcmp(key, "wallpaper")) {
            /* wallpaper = FILE [fill|fit|stretch|center|tile]; the file name may contain spaces */
            cfg.wp_mode = WP_FILL;
            char* sp = strrchr(val, ' ');
            if (sp)
                for (int m = 0; m < 5; m++)
                    if (!strcmp(sp + 1, k_wp_modes[m])) {
                        cfg.wp_mode = m;
                        *sp = 0;
                        val = trim(val);
                        break;
                    }
            if (!strcmp(val, "none")) val = "";
            strncpy(cfg.wallpaper, val, sizeof cfg.wallpaper - 1);
            cfg.wallpaper[sizeof cfg.wallpaper - 1] = 0;
        } else if (!strcmp(key, "panel.position")) cfg.panel_top = !strcmp(val, "top");
        else if (!strcmp(key, "panel.height")) cfg.panel_h = atoi(val);
        else if (!strcmp(key, "panel.color")) cfg.panel_color = parse_color(val);
        else if (!strcmp(key, "panel.text")) cfg.panel_text = parse_color(val);
        else if (!strcmp(key, "icon.size")) cfg.icon_size = atoi(val);
        else if (!strcmp(key, "icon.color")) cfg.icon_color = parse_color(val);
        else if (!strcmp(key, "icon.text")) cfg.icon_text = parse_color(val);
        else if (!strcmp(key, "wallpaper.text")) {
            strncpy(cfg.wallpaper_text, val, sizeof cfg.wallpaper_text - 1);
            cfg.wallpaper_text[sizeof cfg.wallpaper_text - 1] = 0;
        } else if (!strcmp(key, "launcher") && cfg.nl < MAX_LAUNCHERS) {
            /* launcher = NAME PATH [X Y] [icon:NAME] [arg:ARGUMENT]... */
            launcher* l = &cfg.l[cfg.nl];
            l->x = l->y = -1;
            l->icon = -2;
            char* save;
            char* t = strtok_r(val, " \t", &save);
            if (!t) continue;
            strncpy(l->name, t, sizeof l->name - 1);
            if (!(t = strtok_r(0, " \t", &save))) continue;
            strncpy(l->path, t, sizeof l->path - 1);
            int nums = 0;
            while ((t = strtok_r(0, " \t", &save))) {
                if (!strncmp(t, "icon:", 5)) l->icon = mgui_icon_by_name(t + 5);
                else if (!strncmp(t, "arg:", 4) && strlen(l->path) + strlen(t) < sizeof l->path - 1) {
                    strcat(l->path, " ");
                    strcat(l->path, t + 4);
                } else if (nums < 2) (nums++ ? (l->y = atoi(t)) : (l->x = atoi(t)));
            }
            if (l->icon == -2) l->icon = mgui_icon_by_name(l->path);
            for (char* c = l->name; *c; c++) if (*c == '_') *c = ' ';
            cfg.nl++;
        } else if (!strcmp(key, "autostart") && cfg.nauto < 8) {
            strncpy(cfg.autostart[cfg.nauto++], val, 95);
        }
    }
    fclose(f);
}

static char g_user_conf[160];

static void load_config(void) {
    memset(&cfg, 0, sizeof cfg);
    cfg.gradient = 1;
    cfg.bg1 = 0x1E3C72;
    cfg.bg2 = 0x2A5298;
    cfg.panel_h = 32;
    cfg.panel_color = 0x20242C;
    cfg.panel_text = 0xE8E8E8;
    cfg.icon_size = 56;
    cfg.icon_color = 0x3A72C0;
    cfg.icon_text = 0xFFFFFF;
    strcpy(cfg.wallpaper_text, "MOS");
    parse_config("/etc/desktop.conf");
    const char* home = getenv("HOME");
    if (home && *home) {
        snprintf(g_user_conf, sizeof g_user_conf, "%s/.desktop.conf", home);
        parse_config(g_user_conf);
    }
    /* auto-place icons without coordinates in a column */
    int col_y = 24;
    for (int i = 0; i < cfg.nl; i++) {
        if (cfg.l[i].x < 0 || cfg.l[i].y < 0) {
            cfg.l[i].x = 36;
            cfg.l[i].y = col_y + (cfg.panel_top ? cfg.panel_h : 0);
        }
        col_y = cfg.l[i].y + cfg.icon_size + 36 - (cfg.panel_top ? cfg.panel_h : 0);
    }
}

static int g_children[64], g_nchildren; /* programs started by this session */

static void launch(const char* cmdline) {
    char buf[96];
    strncpy(buf, cmdline, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    char* argv[8];
    int argc = 0;
    char* save;
    for (char* t = strtok_r(buf, " ", &save); t && argc < 7; t = strtok_r(0, " ", &save)) argv[argc++] = t;
    argv[argc] = 0;
    int pid = argc ? mos_spawn(argv[0], argv, environ, 0, MOS_SPAWN_DETACH) : -1;
    if (argc && pid < 0) fprintf(stderr, "desktop: cannot start %s\n", argv[0]);
    if (pid > 0) {
        for (int i = 0; i < g_nchildren; i++) /* reuse slots of programs that have exited */
            if (kill(g_children[i], 0)) { g_children[i] = pid; return; }
        if (g_nchildren < 64) g_children[g_nchildren++] = pid;
    }
}

/* Log out: end the session's programs; init then shows the login screen again. The
 * compositor (and its clipboard) outlives the session, so empty the clipboard: the next
 * user must not read what this one copied. */
static void logout(void) {
    for (int i = 0; i < g_nchildren; i++) kill(g_children[i], SIGTERM);
    mgui_clipboard_set("", 0, MOS_CLIP_TEXT);
    exit(0);
}

/* ---------------------------------------------------------------- desktop window */
static void draw_icon_glyph(mgui_canvas* c, int x, int y, int s, const launcher* l) {
    if (l->icon >= 0) mgui_icon(c, x, y, s, l->icon);
    else mgui_icon_letter(c, x, y, s, l->name, cfg.icon_color);
}

/* the program a window belongs to, guessed from its title ("notes.txt - Editor" -> editor) */
static int icon_for_title(const char* title) {
    const char* dash = strstr(title, " - ");
    const char* w = dash ? dash + 3 : title;
    char low[32];
    int n = 0;
    for (; *w && *w != ' ' && n < 31; w++) low[n++] = (char)(*w >= 'A' && *w <= 'Z' ? *w + 32 : *w);
    low[n] = 0;
    if (!strcmp(low, "system")) return MGUI_ICON_INFO;
    int i = mgui_icon_by_name(low);
    return i >= 0 ? i : MGUI_ICON_EXEC;
}

/* ---------------------------------------------------------------- background image */
static uint32_t* g_wp;          /* the image, already scaled for its mode */
static int g_wp_w, g_wp_h;
static char g_wp_loaded[160];   /* file and mode g_wp was made from */
static int g_wp_loaded_mode = -1;

static void load_wallpaper(void) {
    if (!strcmp(g_wp_loaded, cfg.wallpaper) && g_wp_loaded_mode == cfg.wp_mode) return;
    free(g_wp);
    g_wp = 0;
    strcpy(g_wp_loaded, cfg.wallpaper);
    g_wp_loaded_mode = cfg.wp_mode;
    if (!*cfg.wallpaper) return;
    long t0 = mos_uptime_ms();
    int iw, ih;
    uint32_t* img = mgui_image_load(cfg.wallpaper, &iw, &ih);
    if (!img) {
        fprintf(stderr, "desktop: wallpaper %s: %s\n", cfg.wallpaper, mgui_image_error());
        return;
    }
    int dw = iw, dh = ih;
    if (cfg.wp_mode == WP_STRETCH) {
        dw = g_sw;
        dh = g_sh;
    } else if (cfg.wp_mode == WP_FILL || cfg.wp_mode == WP_FIT) {
        /* scale = sw/iw or sh/ih, whichever covers the screen (fill) or fits inside it (fit) */
        int by_w = (long)g_sw * ih <= (long)g_sh * iw;   /* sw/iw <= sh/ih: the width ratio is smaller */
        if (by_w == (cfg.wp_mode == WP_FIT)) {
            dw = g_sw;
            dh = (int)(((long)ih * g_sw + iw / 2) / iw);
        } else {
            dh = g_sh;
            dw = (int)(((long)iw * g_sh + ih / 2) / ih);
        }
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
    }
    if (dw != iw || dh != ih) {
        uint32_t* s = mgui_image_scale(img, iw, ih, dw, dh);
        free(img);
        img = s;
        if (!img) {
            fprintf(stderr, "desktop: wallpaper %s: out of memory\n", cfg.wallpaper);
            return;
        }
    }
    g_wp = img;
    g_wp_w = dw;
    g_wp_h = dh;
    fprintf(stderr, "desktop: wallpaper %s (%dx%d -> %dx%d %s) in %ld ms\n", cfg.wallpaper, iw, ih, dw, dh,
            k_wp_modes[cfg.wp_mode], mos_uptime_ms() - t0);
}

/* draw the image at (x0, y0), blending its alpha over what is there */
static void blit_wallpaper(mgui_canvas* c, int x0, int y0) {
    for (int y = y0 < 0 ? -y0 : 0; y < g_wp_h && y0 + y < c->h; y++) {
        const uint32_t* s = g_wp + (size_t)y * g_wp_w;
        uint32_t* d = c->px + (size_t)(y0 + y) * c->stride;
        for (int x = x0 < 0 ? -x0 : 0; x < g_wp_w && x0 + x < c->w; x++) {
            uint32_t p = s[x], a = p >> 24;
            if (a == 255) d[x0 + x] = p & 0xFFFFFF;
            else if (a) {
                uint32_t q = d[x0 + x], na = 255 - a;
                uint32_t rb = ((p & 0xFF00FF) * a + (q & 0xFF00FF) * na + 0x800080) >> 8 & 0xFF00FF;
                uint32_t g = ((p & 0xFF00) * a + (q & 0xFF00) * na + 0x8000) >> 8 & 0xFF00;
                d[x0 + x] = rb | g;
            }
        }
    }
}

/* The width an icon's highlight and click area take: the icon, or its label when that is wider */
static int icon_hit_w(const launcher* l) {
    int w = cfg.icon_size + 12, tw = mgui_text_width(UI, l->name) + 8;
    return tw > w ? tw : w;
}

static void draw_desktop(void) {
    mgui_canvas c = mgui_canvas_of(g_desk);
    for (int i = 0; i < g_nscr; i++) {   /* background and wallpaper on each monitor */
        mgui_canvas s = c;
        if (g_scr[i].x < 0 || g_scr[i].y < 0 || g_scr[i].x + g_scr[i].w > c.w || g_scr[i].y + g_scr[i].h > c.h) continue;
        s.px = c.px + (size_t)g_scr[i].y * c.stride + g_scr[i].x;
        s.w = s.cx1 = g_scr[i].w;
        s.h = s.cy1 = g_scr[i].h;
        s.cx0 = s.cy0 = 0;
        if (cfg.gradient) mgui_gradient(&s, 0, 0, s.w, s.h, cfg.bg1, cfg.bg2);
        else mgui_clear(&s, cfg.bg1);
        if (!g_wp) continue;
        if (cfg.wp_mode == WP_TILE)
            for (int y = 0; y < s.h; y += g_wp_h)
                for (int x = 0; x < s.w; x += g_wp_w) blit_wallpaper(&s, x, y);
        else blit_wallpaper(&s, (s.w - g_wp_w) / 2, (s.h - g_wp_h) / 2);   /* fill crops evenly */
    }
    /* wallpaper text: a large, smooth watermark in the first monitor's lower right corner (not
     * over an image) */
    static mgui_font* big;
    if (!big) big = mgui_font_open(MGUI_FONT_SANS_BOLD, g_sh >= 900 ? 140 : 96);
    const char* wt = cfg.wallpaper_text;
    if (*wt && !g_wp) {
        int tw = mgui_text_width(big, wt), th = mgui_font_ascent(big);
        int ox = g_sw - tw - 64, oy = g_sh - th - 72 - (cfg.panel_top ? 0 : cfg.panel_h);
        mgui_draw_text_alpha(&c, big, ox + 2, oy + 3, wt, 0x000000, 40);   /* soft shadow */
        mgui_draw_text_alpha(&c, big, ox, oy, wt, 0xFFFFFF, 56);
        mgui_fill_rect(&c, ox + 4, oy + th + 18, tw - 8, 3, 0x6FA0D8);     /* accent rule */
    }
    for (int i = 0; i < cfg.nl; i++) {
        launcher* l = &cfg.l[i];
        int s = cfg.icon_size;
        if (i == g_selected) {
            int hw = icon_hit_w(l);   /* wide enough for the label too */
            mgui_canvas sel = mgui_canvas_sub(&c, l->x + s / 2 - hw / 2 - 4, l->y - 6, hw + 8, s + 32);
            for (int yy = sel.cy0; yy < sel.cy1; yy++)   /* translucent highlight */
                for (int xx = sel.cx0; xx < sel.cx1; xx++) {
                    uint32_t p = c.px[yy * c.stride + xx];
                    c.px[yy * c.stride + xx] = ((p >> 1) & 0x7F7F7F) + 0x304060;
                }
        }
        draw_icon_glyph(&c, l->x, l->y, s, l);
        int tw2 = mgui_text_width(UI, l->name);
        mgui_draw_text(&c, UI, l->x + s / 2 - tw2 / 2 + 1, l->y + s + 5, l->name, 0x000000);
        mgui_draw_text(&c, UI, l->x + s / 2 - tw2 / 2, l->y + s + 4, l->name, cfg.icon_text);
    }
    mgui_present(g_desk);
}

static int icon_at(int x, int y) {
    for (int i = 0; i < cfg.nl; i++) {
        launcher* l = &cfg.l[i];
        int hw = icon_hit_w(l), x0 = l->x + cfg.icon_size / 2 - hw / 2;
        if (x >= x0 && x < x0 + hw && y >= l->y - 4 && y < l->y + cfg.icon_size + 24) return i;
    }
    return -1;
}

/* ---------------------------------------------------------------- panel */
#define START_W 84
static mos_win_entry g_wins[32];
static int g_nwins;
static int g_btn_x[32], g_btn_w;

/* The brightness button beside the clock, where the display has a backlight control: a tap
   steps down through the levels, from the lowest back to full. */
static int g_bright = -1, g_bright_x0, g_bright_x1;
static const int g_levels[] = {100, 80, 60, 40, 25, 10};

static void next_brightness(void) {
    int n = (int)(sizeof g_levels / sizeof g_levels[0]), next = g_levels[0];
    for (int i = 0; i < n; i++)
        if (g_levels[i] < g_bright) { next = g_levels[i]; break; }
    int r = mos_display_brightness(next);
    if (r > 0) g_bright = r;
}

static void draw_sun(mgui_canvas* c, int cx, int cy, int r, uint32_t col) {
    for (int y = -r; y <= r; y++)
        for (int x = -r; x <= r; x++)
            if (x * x + y * y <= r * r) mgui_fill_rect(c, cx + x, cy + y, 1, 1, col);
    static const int d[8][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {1, -1}, {-1, 1}, {-1, -1}};
    for (int k = 0; k < 8; k++)
        for (int t = r + 3; t <= r + (k < 4 ? 6 : 5); t++) mgui_fill_rect(c, cx + d[k][0] * t, cy + d[k][1] * t, 2, 2, col);
}

static void draw_panel(void) {
    mgui_canvas c = mgui_canvas_of(g_panel);
    mgui_clear(&c, cfg.panel_color);
    mgui_fill_rect(&c, 0, cfg.panel_top ? c.h - 1 : 0, c.w, 1, 0x505868);
    mgui_fill_rect(&c, 4, 4, START_W, c.h - 8, g_menu ? 0x2F5F9F : 0x3A72C0);
    int is = c.h - 12;
    int sx = 4 + (START_W - is - 6 - mgui_text_width(UIB, "MOS")) / 2;
    mgui_icon(&c, sx, 6, is, MGUI_ICON_MOS);
    mgui_draw_text(&c, UIB, sx + is + 6, (c.h - mgui_font_height(UIB)) / 2, "MOS", 0xFFFFFF);
    /* window buttons */
    int n = mgui_window_list(g_wins, 32);
    g_nwins = 0;
    int x = START_W + 12;
    g_btn_w = 160;
    for (int i = 0; i < n; i++) {
        if (g_wins[i].flags & (MOS_WIN_DESKTOP | MOS_WIN_PANEL)) continue;
        g_wins[g_nwins] = g_wins[i];
        g_btn_x[g_nwins] = x;
        int focused = g_wins[i].state & MOS_WINLIST_FOCUSED, mini = g_wins[i].state & MOS_WINLIST_MINIMIZED;
        mgui_fill_rect(&c, x, 4, g_btn_w - 4, c.h - 8, focused ? 0x4A5468 : 0x30343E);
        mgui_rect(&c, x, 4, g_btn_w - 4, c.h - 8, 0x5A6478);
        char t[19];
        strncpy(t, g_wins[i].title, 18);
        t[18] = 0;
        mgui_canvas clip = mgui_canvas_sub(&c, x, 4, g_btn_w - 8, c.h - 8);
        int ws = c.h - 14;
        mgui_icon(&clip, x + 6, 7, ws, icon_for_title(g_wins[i].title));
        mgui_draw_text(&clip, UI, x + 10 + ws, (c.h - mgui_font_height(UI)) / 2, t, mini ? 0x909090 : cfg.panel_text);
        x += g_btn_w;
        g_nwins++;
    }
    char clock[32];
    time_t now = time(0);
    strftime(clock, sizeof clock, "%a %d %b  %H:%M", localtime(&now));
    int cx = c.w - mgui_text_width(UI, clock) - 12;
    mgui_draw_text(&c, UI, cx, (c.h - mgui_font_height(UI)) / 2, clock, cfg.panel_text);
    if (g_bright > 0) {
        char pct[8];
        snprintf(pct, sizeof pct, "%d%%", g_bright);
        int tw = mgui_text_width(UI, pct), r = c.h / 7;
        g_bright_x1 = cx - 10;
        g_bright_x0 = g_bright_x1 - tw - 2 * r - 34;
        mgui_fill_rect(&c, g_bright_x0, 4, g_bright_x1 - g_bright_x0, c.h - 8, 0x30343E);
        mgui_rect(&c, g_bright_x0, 4, g_bright_x1 - g_bright_x0, c.h - 8, 0x5A6478);
        draw_sun(&c, g_bright_x0 + 10 + r, c.h / 2, r, 0xFFD060);
        mgui_draw_text(&c, UI, g_bright_x1 - tw - 6, (c.h - mgui_font_height(UI)) / 2, pct, cfg.panel_text);
    }
    mgui_present(g_panel);
}

/* ---------------------------------------------------------------- start menu */
#define MENU_ITEM_H 30
static void close_menu(void) {
    if (g_menu) {
        mgui_destroy(g_menu);
        g_menu = 0;
    }
}

static void draw_menu(int hover) {
    mgui_canvas c = mgui_canvas_of(g_menu);
    mgui_clear(&c, 0x2A2E38);
    mgui_rect(&c, 0, 0, c.w, c.h, 0x5A6478);
    for (int i = 0; i < cfg.nl; i++) {
        if (i == hover) mgui_fill_rect(&c, 2, 2 + i * MENU_ITEM_H, c.w - 4, MENU_ITEM_H, 0x3A72C0);
        if (cfg.l[i].icon >= 0) mgui_icon(&c, 8, 2 + i * MENU_ITEM_H + 3, MENU_ITEM_H - 6, cfg.l[i].icon);
        else mgui_icon_letter(&c, 8, 2 + i * MENU_ITEM_H + 3, MENU_ITEM_H - 6, cfg.l[i].name, cfg.icon_color);
        mgui_draw_text(&c, UI, 14 + MENU_ITEM_H, 2 + i * MENU_ITEM_H + (MENU_ITEM_H - mgui_font_height(UI)) / 2, cfg.l[i].name, 0xFFFFFF);
    }
    int y = 2 + cfg.nl * MENU_ITEM_H;
    mgui_fill_rect(&c, 8, y + 3, c.w - 16, 1, 0x5A6478);
    static const char* const extra[2] = {"Log out", "Shut down"};
    for (int k = 0; k < 2; k++) {
        int iy = y + 6 + k * MENU_ITEM_H;
        if (hover == cfg.nl + k) mgui_fill_rect(&c, 2, iy, c.w - 4, MENU_ITEM_H, 0x3A72C0);
        mgui_icon(&c, 8, iy + 3, MENU_ITEM_H - 6, k ? MGUI_ICON_POWER : MGUI_ICON_LOGOUT);
        mgui_draw_text(&c, UI, 14 + MENU_ITEM_H, iy + (MENU_ITEM_H - mgui_font_height(UI)) / 2, extra[k], k ? 0xFFB0B0 : 0xFFFFFF);
    }
    mgui_present(g_menu);
}

static void open_menu(void) {
    int h = cfg.nl * MENU_ITEM_H + 2 * MENU_ITEM_H + 12, w = 220;
    int y = cfg.panel_top ? cfg.panel_h : g_sh - cfg.panel_h - h;
    g_menu = mgui_create("menu", 4, y, w, h, MOS_WIN_PANEL | MOS_WIN_BLUR);
    if (g_menu) { mgui_set_opacity(g_menu, 235); draw_menu(-1); }
}

static int menu_item(int y) {
    int i = (y - 2) / MENU_ITEM_H;
    if (i < cfg.nl) return i;
    int base = 2 + cfg.nl * MENU_ITEM_H + 6;
    if (y < base) return -1;
    int k = (y - base) / MENU_ITEM_H;
    return k < 2 ? cfg.nl + k : -1;
}

int main(void) {
    load_config();
    mos_screen_info si;
    if (mgui_screen(&si) < 0) {
        fprintf(stderr, "desktop: no window system\n");
        return 1;
    }
    set_screens((int)si.width, (int)si.height);
    g_desk = mgui_create("desktop", 0, 0, g_dw, g_dh, MOS_WIN_DESKTOP);
    g_panel = mgui_create("panel", 0, cfg.panel_top ? 0 : g_sh - cfg.panel_h, g_sw, cfg.panel_h, MOS_WIN_PANEL | MOS_WIN_BLUR);
    if (g_panel) mgui_set_opacity(g_panel, 210);   /* the wallpaper shows through, blurred */
    if (!g_desk || !g_panel) return 1;
    load_wallpaper();
    g_bright = mos_display_brightness(-1);
    draw_desktop();
    draw_panel();
    for (int i = 0; i < cfg.nauto; i++) launch(cfg.autostart[i]);

    long last_clock = 0, last_conf_check = 0;
    struct stat ust;
    int have_ust = g_user_conf[0] && stat(g_user_conf, &ust) == 0;
    for (;;) {
        mos_event ev;
        int r = mgui_next_event(0, &ev, 1000);
        long now = mos_uptime_ms();
        if (g_user_conf[0] && now - last_conf_check >= 1000) {
            /* ~/.desktop.conf changed (or appeared, or went away): apply it */
            last_conf_check = now;
            struct stat st;
            int have = stat(g_user_conf, &st) == 0;
            if (have != have_ust || (have && (st.st_mtime != ust.st_mtime || st.st_size != ust.st_size || st.st_ino != ust.st_ino))) {
                have_ust = have;
                ust = st;
                load_config();
                load_wallpaper();
                g_selected = -1;
                draw_desktop();
                draw_panel();
            }
        }
        if (now - last_clock > 15000 || r == 0) {
            draw_panel();
            last_clock = now;
        }
        if (r <= 0) continue;
        if (ev.type == MOS_EV_RESIZE && (ev.wid == g_desk->wid || ev.wid == g_panel->wid)) {
            /* the screen changed size */
            close_menu();
            if (ev.wid == g_desk->wid) {
                set_screens((int)ev.w, (int)ev.h);
                if (mgui_resize(g_desk, g_dw, g_dh) == 0) {
                    g_wp_loaded[0] = 0;   /* scale it again */
                    load_wallpaper();
                    draw_desktop();
                }
            } else if (mgui_resize(g_panel, (int)ev.w, (int)ev.h) == 0) {
                draw_panel();
            }
            continue;
        }
        if (ev.wid == g_desk->wid && ev.type == MOS_EV_MOUSE_DOWN) {
            close_menu();
            int i = icon_at(ev.x, ev.y);
            if (i >= 0 && i == g_last_icon && now - g_last_click < 500) {
                launch(cfg.l[i].path);
                g_last_icon = -1;
            } else {
                g_last_icon = i;
                g_last_click = now;
            }
            if (i != g_selected) {
                g_selected = i;
                draw_desktop();
            }
        } else if (ev.wid == g_panel->wid) {
            if (ev.type == MOS_EV_WINLIST) {
                draw_panel();
            } else if (ev.type == MOS_EV_MOUSE_DOWN) {
                if (g_bright > 0 && ev.x >= g_bright_x0 && ev.x < g_bright_x1) {
                    close_menu();
                    next_brightness();
                    draw_panel();
                } else if (ev.x < START_W + 8) {
                    if (g_menu) close_menu();
                    else open_menu();
                    draw_panel();
                } else {
                    close_menu();
                    for (int i = 0; i < g_nwins; i++)
                        if (ev.x >= g_btn_x[i] && ev.x < g_btn_x[i] + g_btn_w - 4) mgui_activate(g_wins[i].wid, MOS_ACT_TOGGLE);
                }
            }
        } else if (g_menu && ev.wid == g_menu->wid) {
            if (ev.type == MOS_EV_MOUSE_MOVE) draw_menu(menu_item(ev.y));
            else if (ev.type == MOS_EV_MOUSE_DOWN) {
                int i = menu_item(ev.y);
                close_menu();
                draw_panel();
                if (i >= 0 && i < cfg.nl) launch(cfg.l[i].path);
                else if (i == cfg.nl) logout();
                else if (i == cfg.nl + 1 && mos_poweroff(0) < 0) perror("desktop: shut down");
            }
        }
    }
}
