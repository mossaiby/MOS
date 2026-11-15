/* MOS desktop: background, launcher icons, task bar with start menu, window buttons and clock.
 * The layout is read from /etc/desktop.conf (see that file for the syntax). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <signal.h>
#include <mos/mos.h>
#include <mos/mosgui.h>
#define UI mgui_font_ui()
#define UIB mgui_font_ui_bold()

#define MAX_LAUNCHERS 24

typedef struct {
    char name[32];
    char path[96];
    int x, y;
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
    launcher l[MAX_LAUNCHERS];
    int nl;
    char autostart[8][96];
    int nauto;
} cfg;

static mgui_window *g_desk, *g_panel, *g_menu;
static int g_sw, g_sh, g_selected = -1;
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

static void load_config(void) {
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
    FILE* f = fopen("/etc/desktop.conf", "r");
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
        } else if (!strcmp(key, "panel.position")) cfg.panel_top = !strcmp(val, "top");
        else if (!strcmp(key, "panel.height")) cfg.panel_h = atoi(val);
        else if (!strcmp(key, "panel.color")) cfg.panel_color = parse_color(val);
        else if (!strcmp(key, "panel.text")) cfg.panel_text = parse_color(val);
        else if (!strcmp(key, "icon.size")) cfg.icon_size = atoi(val);
        else if (!strcmp(key, "icon.color")) cfg.icon_color = parse_color(val);
        else if (!strcmp(key, "icon.text")) cfg.icon_text = parse_color(val);
        else if (!strcmp(key, "wallpaper.text")) strncpy(cfg.wallpaper_text, val, sizeof cfg.wallpaper_text - 1);
        else if (!strcmp(key, "launcher") && cfg.nl < MAX_LAUNCHERS) {
            /* launcher = NAME PATH X Y */
            launcher* l = &cfg.l[cfg.nl];
            l->x = l->y = -1;
            if (sscanf(val, "%31s %95s %d %d", l->name, l->path, &l->x, &l->y) >= 2) {
                for (char* c = l->name; *c; c++) if (*c == '_') *c = ' ';
                cfg.nl++;
            }
        } else if (!strcmp(key, "autostart") && cfg.nauto < 8) {
            strncpy(cfg.autostart[cfg.nauto++], val, 95);
        }
    }
    fclose(f);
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

/* Log out: end the session's programs; init then shows the login screen again. */
static void logout(void) {
    for (int i = 0; i < g_nchildren; i++) kill(g_children[i], SIGTERM);
    exit(0);
}

/* ---------------------------------------------------------------- desktop window */
static void draw_icon_glyph(mgui_canvas* c, int x, int y, int s, const char* name) {
    /* a stylised glyph per application type, derived from the first letter */
    mgui_fill_rect(c, x + 4, y + 4, s - 8, s - 8, cfg.icon_color);
    mgui_bevel(c, x + 4, y + 4, s - 8, s - 8, 0);
    char letter[2] = {name[0], 0};
    mgui_fill_rect(c, x + 10, y + 10, s - 20, 6, 0xFFFFFF);
    mgui_text(c, x + s / 2 - 4, y + s / 2 - 4, letter, 0xFFFFFF);
}

static void draw_desktop(void) {
    mgui_canvas c = mgui_canvas_of(g_desk);
    if (cfg.gradient) mgui_gradient(&c, 0, 0, c.w, c.h, cfg.bg1, cfg.bg2);
    else mgui_clear(&c, cfg.bg1);
    /* large wallpaper text, drawn 4x scaled */
    const char* wt = cfg.wallpaper_text;
    int scale = 6, tw = (int)strlen(wt) * 8 * scale;
    int ox = c.w - tw - 48, oy = c.h - 16 * scale - 64 - (cfg.panel_top ? 0 : cfg.panel_h);
    mgui_canvas tmp = c;
    static uint32_t glyph[16 * 8];
    for (const char* p = wt; *p; p++, ox += 8 * scale) {
        mgui_canvas g = {glyph, 8, 16, 8, 0, 0, 8, 16};
        for (int i = 0; i < 128; i++) glyph[i] = 0;
        mgui_char(&g, 0, 0, (unsigned char)*p, 1, 0, 1);
        for (int yy = 0; yy < 16; yy++)
            for (int xx = 0; xx < 8; xx++)
                if (glyph[yy * 8 + xx]) mgui_fill_rect(&tmp, ox + xx * scale, oy + yy * scale, scale, scale, 0xFFFFFF ^ 0x303030);
    }
    for (int i = 0; i < cfg.nl; i++) {
        launcher* l = &cfg.l[i];
        int s = cfg.icon_size;
        if (i == g_selected) mgui_fill_rect(&c, l->x - 6, l->y - 4, s + 12, s + 28, 0x5080C0);
        draw_icon_glyph(&c, l->x, l->y, s, l->name);
        int tw2 = mgui_text_width(UI, l->name);
        mgui_draw_text(&c, UI, l->x + s / 2 - tw2 / 2 + 1, l->y + s + 5, l->name, 0x000000);
        mgui_draw_text(&c, UI, l->x + s / 2 - tw2 / 2, l->y + s + 4, l->name, cfg.icon_text);
    }
    mgui_present(g_desk);
}

static int icon_at(int x, int y) {
    for (int i = 0; i < cfg.nl; i++) {
        launcher* l = &cfg.l[i];
        if (x >= l->x - 6 && x < l->x + cfg.icon_size + 6 && y >= l->y - 4 && y < l->y + cfg.icon_size + 24) return i;
    }
    return -1;
}

/* ---------------------------------------------------------------- panel */
#define START_W 64
static mos_win_entry g_wins[32];
static int g_nwins;
static int g_btn_x[32], g_btn_w;

static void draw_panel(void) {
    mgui_canvas c = mgui_canvas_of(g_panel);
    mgui_clear(&c, cfg.panel_color);
    mgui_fill_rect(&c, 0, cfg.panel_top ? c.h - 1 : 0, c.w, 1, 0x505868);
    mgui_fill_rect(&c, 4, 4, START_W, c.h - 8, g_menu ? 0x2F5F9F : 0x3A72C0);
    mgui_draw_text(&c, UIB, 4 + (START_W - mgui_text_width(UIB, "MOS")) / 2, (c.h - mgui_font_height(UIB)) / 2, "MOS", 0xFFFFFF);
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
        mgui_draw_text(&clip, UI, x + 8, (c.h - mgui_font_height(UI)) / 2, t, mini ? 0x909090 : cfg.panel_text);
        x += g_btn_w;
        g_nwins++;
    }
    char clock[32];
    time_t now = time(0);
    strftime(clock, sizeof clock, "%a %H:%M", gmtime(&now));
    mgui_draw_text(&c, UI, c.w - mgui_text_width(UI, clock) - 12, (c.h - mgui_font_height(UI)) / 2, clock, cfg.panel_text);
    mgui_present(g_panel);
}

/* ---------------------------------------------------------------- start menu */
#define MENU_ITEM_H 26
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
        mgui_draw_text(&c, UI, 14, 2 + i * MENU_ITEM_H + (MENU_ITEM_H - mgui_font_height(UI)) / 2, cfg.l[i].name, 0xFFFFFF);
    }
    int y = 2 + cfg.nl * MENU_ITEM_H;
    mgui_fill_rect(&c, 8, y + 3, c.w - 16, 1, 0x5A6478);
    static const char* const extra[2] = {"Log out", "Shut down"};
    for (int k = 0; k < 2; k++) {
        int iy = y + 6 + k * MENU_ITEM_H;
        if (hover == cfg.nl + k) mgui_fill_rect(&c, 2, iy, c.w - 4, MENU_ITEM_H, 0x3A72C0);
        mgui_draw_text(&c, UI, 14, iy + (MENU_ITEM_H - mgui_font_height(UI)) / 2, extra[k], k ? 0xFFB0B0 : 0xFFFFFF);
    }
    mgui_present(g_menu);
}

static void open_menu(void) {
    int h = cfg.nl * MENU_ITEM_H + 2 * MENU_ITEM_H + 12, w = 200;
    int y = cfg.panel_top ? cfg.panel_h : g_sh - cfg.panel_h - h;
    g_menu = mgui_create("menu", 4, y, w, h, MOS_WIN_PANEL);
    if (g_menu) draw_menu(-1);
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
    g_sw = (int)si.width;
    g_sh = (int)si.height;
    g_desk = mgui_create("desktop", 0, 0, g_sw, g_sh, MOS_WIN_DESKTOP);
    g_panel = mgui_create("panel", 0, cfg.panel_top ? 0 : g_sh - cfg.panel_h, g_sw, cfg.panel_h, MOS_WIN_PANEL);
    if (!g_desk || !g_panel) return 1;
    draw_desktop();
    draw_panel();
    for (int i = 0; i < cfg.nauto; i++) launch(cfg.autostart[i]);

    long last_clock = 0;
    for (;;) {
        mos_event ev;
        int r = mgui_next_event(0, &ev, 1000);
        long now = mos_uptime_ms();
        if (now - last_clock > 15000 || r == 0) {
            draw_panel();
            last_clock = now;
        }
        if (r <= 0) continue;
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
                if (ev.x < START_W + 8) {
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
