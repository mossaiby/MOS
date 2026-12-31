/* MOS compositor and window manager (user space).
 *
 * Owns the framebuffer (SYS_FB_ACQUIRE), the input devices (SYS_INPUT_ATTACH, events
 * arrive as port messages) and the port "compositor" that clients talk to (protocol:
 * mos/compositor.h). Window surfaces are shared-memory objects created by the clients.
 * One thread: every message is handled in order, then all damaged rectangles are
 * composed into a back buffer (decorations, client surfaces, cursor), starting from the
 * topmost window that covers a rectangle completely (nothing below it can show), and only
 * then copied to the framebuffer, all rectangles in one pass. The framebuffer is never read
 * and never shows a partly composed frame. Clients copy finished frames into their surfaces
 * under a lock (mos/compositor.h) that is also held while a surface is read, so a window is
 * never shown half redrawn.
 *
 * Window management: focus follows clicks, Alt+Tab cycles, Alt+F4 closes; title bars
 * drag, minimise/maximise/close buttons, resize grip; desktop windows stay at the bottom,
 * panels on top. A dead client's windows disappear (process-exit notifications).
 *
 * Two monitors (virtio-gpu with two outputs) are one wide screen, each monitor showing its
 * own part (the display driver says which); new windows open on the first one and a window
 * is maximised onto the monitor it is on.
 *
 * Background blur (MOS_WIN_BLUR): before a translucent window with the flag is drawn, what
 * lies below it is blurred (three box-blur passes, close to a Gaussian). The layers below
 * are composed again over the rectangle widened by the blur's reach, so the blur never reads
 * the window's own earlier pixels, and damage near such a window is widened into it. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <mos/mos.h>
#include <mos/mosgui.h>
#include <mos/compositor.h>

#define TITLE MOS_WIN_TITLE_H
#define BORDER MOS_WIN_BORDER
#define MAX_WINDOWS 64
#define MAX_CLIENTS 64
#define MAX_DAMAGE 16

typedef struct { int x0, y0, x1, y1; } rect; /* half-open */

static int rempty(rect r) { return r.x1 <= r.x0 || r.y1 <= r.y0; }
static rect rinter(rect a, rect b) {
    rect r = {a.x0 > b.x0 ? a.x0 : b.x0, a.y0 > b.y0 ? a.y0 : b.y0, a.x1 < b.x1 ? a.x1 : b.x1, a.y1 < b.y1 ? a.y1 : b.y1};
    return r;
}
static rect runite(rect a, rect b) {
    if (rempty(a)) return b;
    if (rempty(b)) return a;
    rect r = {a.x0 < b.x0 ? a.x0 : b.x0, a.y0 < b.y0 ? a.y0 : b.y0, a.x1 > b.x1 ? a.x1 : b.x1, a.y1 > b.y1 ? a.y1 : b.y1};
    return r;
}
static int rcontains(rect r, int x, int y) { return x >= r.x0 && x < r.x1 && y >= r.y0 && y < r.y1; }

typedef struct window_s {
    int wid, pid;
    unsigned flags;
    int x, y, w, h;          /* client area */
    uint32_t* surface;       /* our mapping of the client's shared memory */
    uint32_t* lock;          /* the surface's lock word, or NULL (surface too small for one) */
    int minimized, maximized;
    int rx, ry, rw, rh;      /* geometry before maximising */
    int opacity;             /* 0..255, the whole window */
    char title[64];
} window;

typedef struct { int pid, port; } client;

static window* g_z[MAX_WINDOWS];   /* z-order, 0 = bottom */
static int g_nwin, g_next_wid = 1;
static window* g_focus;
static client g_clients[MAX_CLIENTS];

static uint32_t* g_fb;
static int g_fb_pitch;             /* pixels */
static uint32_t* g_back;
static int g_w, g_h;
static rect g_scr[MOS_MAX_SCREENS];   /* each monitor's part of the screen */
static int g_nscr = 1;
static mgui_font* g_title_font;
static int g_hwcursor;             /* the display draws the pointer */
static int g_cursor_moved;
static int g_needs_flush;          /* the display shows changed pixels only when told */
static rect g_damage[MAX_DAMAGE];
static int g_ndamage;

static int g_mx, g_my;
static uint32_t g_buttons;
enum { DRAG_NONE, DRAG_MOVE, DRAG_RESIZE };
static int g_drag;
static window* g_drag_win;
static int g_drag_dx, g_drag_dy, g_resize_w, g_resize_h;
static window* g_capture;
static uint32_t g_mods;

/* The on-screen keyboard: drawn by the compositor along the bottom of the first monitor, above
 * the task bar, so it also types into the login screen. A touch screen shows it at its first
 * touch, Ctrl+Alt+K shows or hides it on any machine, and a small button brings it back once
 * hidden. A click on a key, or a touch that starts on one, sends that key to the focused
 * window. */
enum { OSK_NONE = -1, OSK_BUTTON = 1000, OSK_GRIP_HIT = 1002 };
static int g_osk_enabled, g_osk_shown, g_osk_sym, g_osk_shift, g_osk_ctrl;
static int g_osk_hot = OSK_NONE;   /* the key being pressed */
static int g_osk_touch;            /* the current touch began on the keyboard */
/* On a wide screen (a phone held sideways) the keyboard floats: narrower than the screen,
 * with taller keys and a grip along its top that moves it. Its place, -1 at the bottom. */
static int g_osk_x = -1, g_osk_y = -1;
static int g_osk_gx, g_osk_gy;     /* where the grip was taken, inside the keyboard */

/* ---------------------------------------------------------------- helpers */
#define BLUR_R 3                   /* box radius; three passes reach 3 * BLUR_R pixels */
#define BLUR_REACH (3 * BLUR_R)
static rect rgrow(rect r, int d) { rect g = {r.x0 - d, r.y0 - d, r.x1 + d, r.y1 + d}; return g; }
static int blurs(const struct window_s* w);
static rect outer_of(const struct window_s* w);
static void add_damage(rect r);

/* Changes near a blurring window show through it blurred: widen the damage into it. */
static void damage(rect r) {
    add_damage(r);
    for (int i = 0; i < g_nwin; i++) {
        const struct window_s* w = (const struct window_s*)g_z[i];
        if (!blurs(w)) continue;
        rect o = outer_of(w);
        if (!rempty(rinter(r, rgrow(o, BLUR_REACH)))) add_damage(rinter(rgrow(r, BLUR_REACH), o));
    }
}

static void add_damage(rect r) {
    rect screen = {0, 0, g_w, g_h};
    r = rinter(r, screen);
    if (rempty(r)) return;
    for (int i = 0; i < g_ndamage; i++) {
        rect u = runite(g_damage[i], r);
        long au = (long)(u.x1 - u.x0) * (u.y1 - u.y0);
        long as = (long)(g_damage[i].x1 - g_damage[i].x0) * (g_damage[i].y1 - g_damage[i].y0) +
                  (long)(r.x1 - r.x0) * (r.y1 - r.y0);
        if (au <= as + as / 4) { g_damage[i] = u; return; }
    }
    if (g_ndamage < MAX_DAMAGE) { g_damage[g_ndamage++] = r; return; }
    for (int i = 1; i < g_ndamage; i++) g_damage[0] = runite(g_damage[0], g_damage[i]);
    g_damage[0] = runite(g_damage[0], r);
    g_ndamage = 1;
}

static rect outer(const window* w) {
    rect r = {w->x, w->y, w->x + w->w, w->y + w->h};
    if (w->flags & MOS_WIN_DECORATED) { r.x0 -= BORDER; r.y0 -= TITLE + BORDER; r.x1 += BORDER; r.y1 += BORDER; }
    return r;
}
static rect client_rect(const window* w) { rect r = {w->x, w->y, w->x + w->w, w->y + w->h}; return r; }

/* Decorated windows cast a soft shadow down and to the right. */
#define SHADOW 10
static int has_shadow(const window* w) { return (w->flags & MOS_WIN_DECORATED) && !w->maximized; }
/* Everything a window paints: its decoration and its shadow. */
static rect extent(const window* w) {
    rect r = outer(w);
    if (has_shadow(w)) {
        rect s = {r.x0 + SHADOW / 2 - SHADOW, r.y0 + SHADOW / 2 - SHADOW, r.x1 + SHADOW / 2 + SHADOW, r.y1 + SHADOW / 2 + SHADOW};
        r = s;   /* contains outer(w) */
    }
    return r;
}
/* Whether the window hides what is below it completely (no blending needed). */
static int opaque(const window* w) { return w->opacity == 255 && !(w->flags & MOS_WIN_ALPHA); }
/* The monitors, from the display driver (one covering the whole screen if it says nothing). */
static void load_screens(void) {
    mos_display_info di;
    g_nscr = 0;
    if (mos_display_get_info(&di) == 0 && (int)di.width == g_w && (int)di.height == g_h)
        for (uint32_t i = 0; i < di.nscreens && i < MOS_MAX_SCREENS; i++) {
            rect s = {di.screens[i].x, di.screens[i].y, di.screens[i].x + (int)di.screens[i].w,
                      di.screens[i].y + (int)di.screens[i].h};
            g_scr[g_nscr++] = s;
        }
    if (!g_nscr) {
        rect s = {0, 0, g_w, g_h};
        g_scr[0] = s;
        g_nscr = 1;
    }
}

static int screen_of(int x, int y) {
    for (int i = 0; i < g_nscr; i++)
        if (x >= g_scr[i].x0 && x < g_scr[i].x1 && y >= g_scr[i].y0 && y < g_scr[i].y1) return i;
    return 0;
}

/* Monitor s without a task bar along its bottom. */
static rect panel_area(int s) {
    rect a = g_scr[s];
    for (int i = 0; i < g_nwin; i++) {
        const window* p = g_z[i];
        if (!(p->flags & MOS_WIN_PANEL) || p->x >= a.x1 || p->x + p->w <= a.x0) continue;
        if (p->minimized || p->w < (g_scr[s].x1 - g_scr[s].x0) / 2) continue;   /* a menu, not a bar */
        if (p->y > (a.y0 + a.y1) / 2 && p->y + p->h >= a.y1 && p->y < a.y1) a.y1 = p->y;
    }
    return a;
}

/* The keyboard: rows of keys as tall as a tenth of the monitor's width allows. */
static int osk_row_h(void) {
    rect a = panel_area(0);
    int w = a.x1 - a.x0, ht = a.y1 - a.y0;
    int h = w / 10, m = ht / (w > ht ? 14 : 16);
    if (h > m) h = m;
    return h < 28 ? 28 : h;
}
#define OSK_ROWS 5
#define OSK_GRIP 22
static int osk_wide(void) {
    rect a = panel_area(0);
    return a.x1 - a.x0 > a.y1 - a.y0;
}
static rect osk_rect(void) {
    rect a = panel_area(0);
    if (!osk_wide()) {
        a.y0 = a.y1 - OSK_ROWS * osk_row_h() - 8;
        return a;
    }
    int w = (a.x1 - a.x0) * 5 / 8, h = OSK_ROWS * osk_row_h() + 8 + OSK_GRIP;
    int x = g_osk_x < 0 ? a.x0 + (a.x1 - a.x0 - w) / 2 : g_osk_x, y = g_osk_y < 0 ? a.y1 - h : g_osk_y;
    if (x > a.x1 - w) x = a.x1 - w;
    if (x < a.x0) x = a.x0;
    if (y > a.y1 - h) y = a.y1 - h;
    if (y < a.y0) y = a.y0;
    rect k = {x, y, x + w, y + h};
    return k;
}
/* The keyboard sits on the bottom edge: maximised windows end above it. */
static int osk_docked(void) { return osk_rect().y1 >= panel_area(0).y1; }
/* A menu (a narrow panel, such as the start menu) open over the keyboard hides it meanwhile:
 * the keyboard is drawn above every window and would cover the menu. */
static int is_menu(const window* p) {
    return (p->flags & MOS_WIN_PANEL) && !p->minimized && p->w < (g_scr[0].x1 - g_scr[0].x0) / 2;
}
/* The lowest menu in the stacking order (g_nwin if none). */
static int first_menu(void) {
    for (int i = 0; i < g_nwin; i++) if (is_menu(g_z[i])) return i;
    return g_nwin;
}
static int in_menu(int x, int y) {
    for (int i = 0; i < g_nwin; i++) {
        const window* p = g_z[i];
        if (is_menu(p) && x >= p->x && x < p->x + p->w && y >= p->y && y < p->y + p->h) return 1;
    }
    return 0;
}
/* A menu over the docked keyboard hides it; a floating one goes under menus instead. */
static int osk_under_menu(void) {
    if (osk_wide()) return 0;
    rect k = osk_rect();
    for (int i = 0; i < g_nwin; i++) {
        const window* p = g_z[i];
        if (!is_menu(p)) continue;
        rect r = {p->x, p->y, p->x + p->w, p->y + p->h};
        if (!rempty(rinter(r, k))) return 1;
    }
    return 0;
}
static rect osk_button_rect(void) {
    rect a = panel_area(0);
    rect b = {a.x1 - 64, a.y1 - 36, a.x1 - 8, a.y1 - 8};
    return b;
}

/* The part of monitor s that a maximised window fills: without the task bar and the keyboard
 * (while a menu hides the keyboard, its room is given back). */
static rect work_area(int s) {
    rect a = panel_area(s);
    if (g_osk_shown && s == 0 && !osk_under_menu() && osk_docked()) a.y1 = osk_rect().y0;
    return a;
}

static int blurs(const window* w) { return (w->flags & MOS_WIN_BLUR) && !opaque(w) && !w->minimized; }
static rect outer_of(const window* w) { return outer(w); }

static window* find_window(int wid) {
    for (int i = 0; i < g_nwin; i++) if (g_z[i]->wid == wid) return g_z[i];
    return 0;
}

static client* find_client(int pid) {
    for (int i = 0; i < MAX_CLIENTS; i++) if (g_clients[i].pid == pid) return &g_clients[i];
    return 0;
}

static void send_to(int pid, mos_smsg* m, size_t len) {
    client* c = find_client(pid);
    if (c) mos_port_send(c->port, m, (unsigned)len); /* a client that does not read loses events */
}

static void push_event(window* w, mos_event e) {
    mos_smsg m;
    m.type = SMSG_EVENT;
    m.seq = 0;
    e.wid = w->wid;
    m.event = e;
    send_to(w->pid, &m, offsetof(mos_smsg, entries));
}

static void notify_panels(void) {
    for (int i = 0; i < g_nwin; i++) {
        if (!(g_z[i]->flags & MOS_WIN_PANEL)) continue;
        mos_event e;
        memset(&e, 0, sizeof e);
        e.type = MOS_EV_WINLIST;
        push_event(g_z[i], e);
    }
}

static int z_index(window* w) {
    for (int i = 0; i < g_nwin; i++) if (g_z[i] == w) return i;
    return -1;
}

static void z_remove(window* w) {
    int i = z_index(w);
    if (i < 0) return;
    memmove(&g_z[i], &g_z[i + 1], sizeof(window*) * (size_t)(g_nwin - i - 1));
    g_nwin--;
}

/* Keep z-order bands: desktop windows at the bottom, panels at the top. */
static void raise_window(window* w) {
    z_remove(w);
    int pos;
    if (w->flags & MOS_WIN_DESKTOP) pos = 0;
    else if (w->flags & MOS_WIN_PANEL) pos = g_nwin;
    else {
        pos = g_nwin;
        for (int i = 0; i < g_nwin; i++) if (g_z[i]->flags & MOS_WIN_PANEL) { pos = i; break; }
    }
    memmove(&g_z[pos + 1], &g_z[pos], sizeof(window*) * (size_t)(g_nwin - pos));
    g_z[pos] = w;
    g_nwin++;
    damage(extent(w));
}

static void set_focus(window* w) {
    if (w == g_focus) return;
    mos_event e;
    memset(&e, 0, sizeof e);
    e.type = MOS_EV_FOCUS;
    if (g_focus) { e.button = 0; push_event(g_focus, e); damage(extent(g_focus)); }
    g_focus = w;
    if (w) { e.button = 1; push_event(w, e); damage(extent(w)); }
    notify_panels();
}

static void focus_top(void) {
    window* best = 0;
    for (int i = 0; i < g_nwin; i++)
        if (!g_z[i]->minimized && !(g_z[i]->flags & (MOS_WIN_PANEL | MOS_WIN_DESKTOP))) best = g_z[i];
    set_focus(best);
}

/* ---------------------------------------------------------------- drawing */
static mgui_canvas back_canvas(rect clip) {
    mgui_canvas c = {g_back, g_w, g_h, g_w, clip.x0, clip.y0, clip.x1, clip.y1};
    return c;
}

typedef uint64_t __attribute__((may_alias)) u64a;

static void fill(rect clip, rect r, uint32_t col) {
    r = rinter(r, clip);
    if (rempty(r)) return;
    uint64_t v = (uint64_t)col << 32 | col;
    for (int y = r.y0; y < r.y1; y++) {
        uint32_t* p = g_back + (long)y * g_w + r.x0;
        int n = r.x1 - r.x0;
        if ((uintptr_t)p & 7) { *p++ = col; n--; }
        u64a* q = (u64a*)p;
        for (int i = 0; i < n >> 1; i++) q[i] = v;
        if (n & 1) p[n - 1] = col;
    }
}

/* dst = src * a + dst * (1 - a), per channel, a in 0..255 (exact division by 255). */
static inline uint32_t div255(uint32_t v) { v += 128; return (v + (v >> 8)) >> 8; }   /* v <= 255*255 */
static inline uint32_t blend(uint32_t dst, uint32_t src, uint32_t a) {
    uint32_t na = 255 - a;
    uint32_t r = div255(((src >> 16) & 0xFF) * a + ((dst >> 16) & 0xFF) * na);
    uint32_t g = div255(((src >> 8) & 0xFF) * a + ((dst >> 8) & 0xFF) * na);
    uint32_t b = div255((src & 0xFF) * a + (dst & 0xFF) * na);
    return r << 16 | g << 8 | b;
}
/* Premultiplied source with its own alpha, then the window's opacity on top. */
static inline uint32_t blend_pre(uint32_t dst, uint32_t src, uint32_t opacity) {
    uint32_t a = src >> 24;
    if (opacity != 255) {
        a = div255(a * opacity);
        src = div255(((src >> 16) & 0xFF) * opacity) << 16 | div255(((src >> 8) & 0xFF) * opacity) << 8 |
              div255((src & 0xFF) * opacity);
    }
    uint32_t na = 255 - a;
    uint32_t r = ((src >> 16) & 0xFF) + div255(((dst >> 16) & 0xFF) * na);
    uint32_t g = ((src >> 8) & 0xFF) + div255(((dst >> 8) & 0xFF) * na);
    uint32_t b = (src & 0xFF) + div255((dst & 0xFF) * na);
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    return r << 16 | g << 8 | b;
}

/* Darken the shadow band of `w`: strongest next to the window, fading out over SHADOW
 * pixels, offset by SHADOW/2 so it falls down and to the right. */
static void draw_shadow(rect clip, const window* w) {
    rect o = outer(w);
    int off = SHADOW / 2;
    rect s = {o.x0 + off - SHADOW, o.y0 + off - SHADOW, o.x1 + off + SHADOW, o.y1 + off + SHADOW};
    rect r = rinter(clip, s);
    if (rempty(r)) return;
    for (int y = r.y0; y < r.y1; y++) {
        /* distance outside the shadow's core rectangle (o moved by off), 0 inside */
        int dy = y < o.y0 + off ? o.y0 + off - y : y >= o.y1 + off ? y - (o.y1 + off) + 1 : 0;
        uint32_t* row = g_back + (long)y * g_w;
        for (int x = r.x0; x < r.x1; x++) {
            if (rcontains(o, x, y)) { x = o.x1 - 1; continue; }   /* the window covers it */
            int dx = x < o.x0 + off ? o.x0 + off - x : x >= o.x1 + off ? x - (o.x1 + off) + 1 : 0;
            int d = dx > dy ? dx : dy;
            if (d >= SHADOW) continue;
            uint32_t a = (uint32_t)(SHADOW - d) * (SHADOW - d) * 96 / (SHADOW * SHADOW);   /* up to ~38% */
            if (w->opacity != 255) a = div255(a * (uint32_t)w->opacity);
            row[x] = blend(row[x], 0, a);
        }
    }
}

static rect button_rect(const window* w, int idx) { /* 0 close, 1 maximise, 2 minimise, right to left */
    int bx = w->x + w->w - 20 - idx * 22, by = w->y - TITLE + 3;
    rect r = {bx, by, bx + 18, by + 18};
    return r;
}

static void draw_decoration(rect clip, const window* w) {
    int focused = w == g_focus;
    rect o = outer(w);
    uint32_t border = focused ? 0x2F5F9F : 0x5A5A64, bar = focused ? 0x3A72C0 : 0x6E6E78;
    rect e1 = {o.x0, o.y0, o.x1, o.y0 + BORDER}, e2 = {o.x0, o.y1 - BORDER, o.x1, o.y1};
    rect e3 = {o.x0, o.y0, o.x0 + BORDER, o.y1}, e4 = {o.x1 - BORDER, o.y0, o.x1, o.y1};
    fill(clip, e1, border); fill(clip, e2, border); fill(clip, e3, border); fill(clip, e4, border);
    rect tb = {w->x, w->y - TITLE, w->x + w->w, w->y};
    /* title bar: vertical gradient */
    for (int y = tb.y0; y < tb.y1; y++) {
        int k = (y - tb.y0) * 24 / TITLE;
        uint32_t c = bar + (uint32_t)((12 - k) * 0x010101 * (focused ? 1 : 0));
        rect row = {tb.x0, y, tb.x1, y + 1};
        fill(clip, row, c);
    }
    rect hl = {tb.x0, tb.y0, tb.x1, tb.y0 + 1};
    fill(clip, hl, focused ? 0x5A92E0 : 0x8A8A94);
    rect tclip = rinter(clip, (rect){tb.x0, tb.y0, tb.x1 - 70, tb.y1});
    mgui_canvas c = back_canvas(tclip);
    int th = mgui_font_height(g_title_font);
    mgui_draw_text(&c, g_title_font, w->x + 8, w->y - TITLE + (TITLE - th) / 2, w->title, 0xFFFFFF);
    static const uint32_t bcol[3] = {0xC84040, 0x4A8A4A, 0x9A8A3A};
    for (int i = 0; i < 3; i++) {
        if (i == 1 && !(w->flags & MOS_WIN_RESIZABLE)) continue;
        if (i == 2 && (w->flags & MOS_WIN_NOMINIMIZE)) continue;
        rect b = button_rect(w, i);
        fill(clip, b, bcol[i]);
        int cx = b.x0 + 5, cy = b.y0 + 5;
        if (i == 0) {
            for (int k = 0; k < 8; k++) {
                rect p1 = {cx + k, cy + k, cx + k + 1, cy + k + 1}, p2 = {cx + 7 - k, cy + k, cx + 8 - k, cy + k + 1};
                fill(clip, p1, 0xFFFFFF);
                fill(clip, p2, 0xFFFFFF);
            }
        } else if (i == 1) {
            rect s1 = {cx, cy, cx + 8, cy + 2}, s2 = {cx, cy + 7, cx + 8, cy + 8};
            rect s3 = {cx, cy, cx + 1, cy + 8}, s4 = {cx + 7, cy, cx + 8, cy + 8};
            fill(clip, s1, 0xFFFFFF); fill(clip, s2, 0xFFFFFF); fill(clip, s3, 0xFFFFFF); fill(clip, s4, 0xFFFFFF);
        } else {
            rect u = {cx, cy + 6, cx + 8, cy + 8};
            fill(clip, u, 0xFFFFFF);
        }
    }
    if (w->flags & MOS_WIN_RESIZABLE)
        for (int k = 0; k < 3; k++) {
            rect g = {w->x + w->w - 3 - k * 4, w->y + w->h - 3, w->x + w->w - 1 - k * 4, w->y + w->h - 1};
            fill(clip, g, 0x909090);
        }
}

/* A translucent window: whatever it draws over `r` is mixed with what was there before. */
static uint32_t* g_under;          /* saved back-buffer pixels, g_w*g_h */
static void save_under(rect r) {
    for (int y = r.y0; y < r.y1; y++)
        memcpy(g_under + (long)y * g_w + r.x0, g_back + (long)y * g_w + r.x0, (size_t)(r.x1 - r.x0) * 4);
}
static void mix_under(rect r, int opacity) {
    for (int y = r.y0; y < r.y1; y++) {
        uint32_t* d = g_back + (long)y * g_w;
        const uint32_t* u = g_under + (long)y * g_w;
        for (int x = r.x0; x < r.x1; x++) d[x] = blend(u[x], d[x], (uint32_t)opacity);
    }
}

static void draw_client(rect clip, const window* w) {
    rect r = rinter(clip, client_rect(w));
    /* The damage can touch only the decoration (border, title bar): then the intersection is
     * inverted (x1 < x0) and the row width would be negative. */
    if (rempty(r)) return;
    /* Wait for the client to finish copying a frame in; a client that died (or hangs)
     * holding the lock is read anyway after a short while. */
    int locked = 0;
    if (w->lock)
        for (int tries = 0; tries < 200; tries++) {
            if (!__atomic_exchange_n(w->lock, 1, __ATOMIC_ACQUIRE)) { locked = 1; break; }
            if (tries > 16) mos_yield();
        }
    if (w->flags & MOS_WIN_ALPHA) {
        for (int y = r.y0; y < r.y1; y++) {
            uint32_t* d = g_back + (long)y * g_w;
            const uint32_t* s = w->surface + (long)(y - w->y) * w->w - w->x;
            for (int x = r.x0; x < r.x1; x++) d[x] = blend_pre(d[x], s[x], (uint32_t)w->opacity);
        }
    } else if (w->opacity != 255) {
        for (int y = r.y0; y < r.y1; y++) {
            uint32_t* d = g_back + (long)y * g_w;
            const uint32_t* s = w->surface + (long)(y - w->y) * w->w - w->x;
            for (int x = r.x0; x < r.x1; x++) d[x] = blend(d[x], s[x], (uint32_t)w->opacity);
        }
    } else {
        for (int y = r.y0; y < r.y1; y++)
            memcpy(g_back + (long)y * g_w + r.x0, w->surface + (long)(y - w->y) * w->w + (r.x0 - w->x),
                   (size_t)(r.x1 - r.x0) * 4);
    }
    if (locked) __atomic_store_n(w->lock, 0, __ATOMIC_RELEASE);
}

static const char* const k_cursor[19] = {
    "X           ", "XX          ", "X.X         ", "X..X        ", "X...X       ", "X....X      ",
    "X.....X     ", "X......X    ", "X.......X   ", "X........X  ", "X.........X ", "X......XXXXX",
    "X...X..X    ", "X..XX..X    ", "X.X  X..X   ", "XX   X..X   ", "X     X..X  ", "      X..X  ",
    "       XX   "};
static rect cursor_rect(void) {
    rect r = {g_mx, g_my, g_mx + 12, g_my + 19};
    if (g_hwcursor) r.x1 = r.x0;   /* nothing to repaint */
    return r;
}

/* Hand the pointer to the display hardware, if it has a cursor plane. */
static void hwcursor_init(void) {
    static uint32_t img[MOS_CURSOR_SIZE * MOS_CURSOR_SIZE];
    for (int r = 0; r < 19; r++)
        for (int c = 0; c < 12; c++) {
            char ch = k_cursor[r][c];
            img[r * MOS_CURSOR_SIZE + c] = ch == 'X' ? 0xFF000000u : ch == '.' ? 0xFFFFFFFFu : 0;
        }
    g_hwcursor = mos_display_cursor(MOS_CURSOR_SET, (long)(uintptr_t)img, 0, 0) == 0;
    if (g_hwcursor) mos_display_cursor(MOS_CURSOR_MOVE, g_mx, g_my, 0);
}

static void draw_cursor(rect clip) {
    if (g_hwcursor) return;
    for (int r = 0; r < 19; r++)
        for (int c = 0; c < 12; c++) {
            char ch = k_cursor[r][c];
            int x = g_mx + c, y = g_my + r;
            if (ch != ' ' && rcontains(clip, x, y)) g_back[(long)y * g_w + x] = ch == 'X' ? 0x000000 : 0xFFFFFF;
        }
}

static int rcovers(rect outer_r, rect inner) {
    return inner.x0 >= outer_r.x0 && inner.y0 >= outer_r.y0 && inner.x1 <= outer_r.x1 && inner.y1 <= outer_r.y1;
}

/* One box-blur pass over n pixels `step` apart, edges repeated; line is scratch for n pixels. */
static void box_line(uint32_t* p, int n, long step, uint32_t* line) {
    for (int i = 0; i < n; i++) line[i] = p[i * step];
    const int r = BLUR_R, k = 2 * r + 1;
    uint32_t sr = 0, sg = 0, sb = 0;
    for (int j = -r; j <= r; j++) {
        uint32_t v = line[j < 0 ? 0 : j >= n ? n - 1 : j];
        sr += (v >> 16) & 0xFF; sg += (v >> 8) & 0xFF; sb += v & 0xFF;
    }
    for (int i = 0; i < n; i++) {
        p[i * step] = (sr / k) << 16 | (sg / k) << 8 | sb / k;
        uint32_t out = line[i - r < 0 ? 0 : i - r], in = line[i + r + 1 >= n ? n - 1 : i + r + 1];
        sr += ((in >> 16) & 0xFF) - ((out >> 16) & 0xFF);
        sg += ((in >> 8) & 0xFF) - ((out >> 8) & 0xFF);
        sb += (in & 0xFF) - (out & 0xFF);
    }
}

static void compose_layers(rect r, int top);
static void draw_layers(rect r, int first, int top, int covered);

/* Blur what layers 0..top-1 show in b (part of the damage being composed, below window
 * `top`). The rectangle widened by the blur's reach is composed again from the bottom, so
 * its margin holds what is below too, blurred into b, and then put back as it was. */
static void blur_below(rect b, int top) {
    rect screen = {0, 0, g_w, g_h};
    rect bx = rinter(rgrow(b, BLUR_REACH), screen);
    int bw = bx.x1 - bx.x0, bh = bx.y1 - bx.y0;
    uint32_t* save = (uint32_t*)malloc((size_t)bw * bh * 4);
    uint32_t* line = (uint32_t*)malloc((size_t)(bw > bh ? bw : bh) * 4);
    if (!save || !line) { free(save); free(line); return; }
    for (int y = 0; y < bh; y++) memcpy(save + (long)y * bw, g_back + (long)(bx.y0 + y) * g_w + bx.x0, (size_t)bw * 4);
    compose_layers(bx, top);
    uint32_t* base = g_back + (long)bx.y0 * g_w + bx.x0;
    for (int pass = 0; pass < 3; pass++) {
        for (int y = 0; y < bh; y++) box_line(base + (long)y * g_w, bw, 1, line);
        for (int x = 0; x < bw; x++) box_line(base + x, bh, g_w, line);
    }
    /* the margin outside b back to what it was */
    for (int y = 0; y < bh; y++) {
        int sy = bx.y0 + y;
        uint32_t* d = g_back + (long)sy * g_w + bx.x0;
        const uint32_t* s = save + (long)y * bw;
        if (sy < b.y0 || sy >= b.y1) { memcpy(d, s, (size_t)bw * 4); continue; }
        memcpy(d, s, (size_t)(b.x0 - bx.x0) * 4);
        memcpy(d + (b.x1 - bx.x0), s + (b.x1 - bx.x0), (size_t)(bx.x1 - b.x1) * 4);
    }
    free(save);
    free(line);
}

/* Keys: a printable character, a MOS_KEY_* code, or one of the keyboard's own. */
enum { OSK_SHIFT = 0x200, OSK_CTRL, OSK_SYM, OSK_HIDE };
typedef struct { uint16_t code; uint8_t w; } oskey;   /* w: width in half keys */
static const oskey k_osk_abc[] = {
    {'1', 2}, {'2', 2}, {'3', 2}, {'4', 2}, {'5', 2}, {'6', 2}, {'7', 2}, {'8', 2}, {'9', 2}, {'0', 2}, {0, 0},
    {'q', 2}, {'w', 2}, {'e', 2}, {'r', 2}, {'t', 2}, {'y', 2}, {'u', 2}, {'i', 2}, {'o', 2}, {'p', 2},
    {MOS_KEY_BACKSPACE, 3}, {0, 0},
    {'a', 2}, {'s', 2}, {'d', 2}, {'f', 2}, {'g', 2}, {'h', 2}, {'j', 2}, {'k', 2}, {'l', 2},
    {MOS_KEY_ENTER, 4}, {0, 0},
    {OSK_SHIFT, 3}, {'z', 2}, {'x', 2}, {'c', 2}, {'v', 2}, {'b', 2}, {'n', 2}, {'m', 2}, {',', 2}, {'.', 2},
    {'/', 2}, {0, 0},
    {OSK_CTRL, 3}, {OSK_SYM, 3}, {' ', 8}, {MOS_KEY_LEFT, 2}, {MOS_KEY_DOWN, 2}, {MOS_KEY_UP, 2},
    {MOS_KEY_RIGHT, 2}, {OSK_HIDE, 3}, {0, 0},
};
static const oskey k_osk_sym[] = {
    {'!', 2}, {'@', 2}, {'#', 2}, {'$', 2}, {'%', 2}, {'^', 2}, {'&', 2}, {'*', 2}, {'(', 2}, {')', 2}, {0, 0},
    {'-', 2}, {'_', 2}, {'=', 2}, {'+', 2}, {'[', 2}, {']', 2}, {'{', 2}, {'}', 2}, {'\\', 2}, {'|', 2},
    {MOS_KEY_BACKSPACE, 3}, {0, 0},
    {';', 2}, {':', 2}, {'\'', 2}, {'"', 2}, {'`', 2}, {'~', 2}, {'<', 2}, {'>', 2}, {'?', 2},
    {MOS_KEY_ENTER, 4}, {0, 0},
    {MOS_KEY_TAB, 3}, {MOS_KEY_ESC, 3}, {MOS_KEY_HOME, 3}, {MOS_KEY_END, 3}, {MOS_KEY_PGUP, 3},
    {MOS_KEY_PGDN, 3}, {MOS_KEY_DELETE, 3}, {0, 0},
    {OSK_CTRL, 3}, {OSK_SYM, 3}, {' ', 8}, {MOS_KEY_LEFT, 2}, {MOS_KEY_DOWN, 2}, {MOS_KEY_UP, 2},
    {MOS_KEY_RIGHT, 2}, {OSK_HIDE, 3}, {0, 0},
};
static const oskey* osk_keys(int* n) {
    *n = g_osk_sym ? (int)(sizeof k_osk_sym / sizeof *k_osk_sym) : (int)(sizeof k_osk_abc / sizeof *k_osk_abc);
    return g_osk_sym ? k_osk_sym : k_osk_abc;
}

/* Where key i is (false for a row end). Each row is spread over the whole width. */
static int osk_key_rect(int i, rect* out) {
    int n;
    const oskey* k = osk_keys(&n);
    if (i < 0 || i >= n || !k[i].w) return 0;
    rect a = osk_rect();
    if (osk_wide()) a.y0 += OSK_GRIP;
    int rh = osk_row_h(), row = 0, start = 0;
    for (int j = 0; j < i; j++) if (!k[j].w) { row++; start = j + 1; }
    int total = 0, before = 0;
    for (int j = start; j < n && k[j].w; j++) { if (j < i) before += k[j].w; total += k[j].w; }
    int width = a.x1 - a.x0 - 8;
    out->x0 = a.x0 + 4 + width * before / total + 2;
    out->x1 = a.x0 + 4 + width * (before + k[i].w) / total - 2;
    out->y0 = a.y0 + 4 + row * rh + 2;
    out->y1 = out->y0 + rh - 4;
    return 1;
}

static int osk_hit(int x, int y) {
    if (!g_osk_enabled) return OSK_NONE;
    if (!g_osk_shown) return rcontains(osk_button_rect(), x, y) ? OSK_BUTTON : OSK_NONE;
    rect a = osk_rect();
    if (!rcontains(a, x, y) || osk_under_menu() || in_menu(x, y)) return OSK_NONE;
    if (osk_wide() && y < a.y0 + OSK_GRIP) return OSK_GRIP_HIT;
    int n;
    osk_keys(&n);
    rect r;
    for (int i = 0; i < n; i++)
        if (osk_key_rect(i, &r) && rcontains(rgrow(r, 2), x, y)) return i;
    return OSK_BUTTON + 1;   /* between keys: taken, but nothing pressed */
}

static const char k_osk_plain[] = "`1234567890-=[]\\;',./";
static const char k_osk_shifted[] = "~!@#$%^&*()_+{}|:\"<>?";
static int osk_char(int c) {   /* what a character key types now */
    if (!g_osk_shift) return c;
    if (c >= 'a' && c <= 'z') return c - 32;
    const char* p = strchr(k_osk_plain, c);
    return p && c ? k_osk_shifted[p - k_osk_plain] : c;
}

static mgui_font* osk_font(void) {
    static mgui_font* f;
    static int px;
    int want = osk_row_h() * 2 / 5;
    if (want != px) {
        px = want;
        f = mgui_font_open(MGUI_FONT_SANS, px);
    }
    return f ? f : mgui_font_ui();
}

static void osk_label(int code, char* buf) {
    const char* s = 0;
    switch (code) {
    case MOS_KEY_BACKSPACE: s = "\u232B"; break;
    case MOS_KEY_ENTER: s = "\u23CE"; break;
    case MOS_KEY_TAB: s = "Tab"; break;
    case MOS_KEY_ESC: s = "Esc"; break;
    case MOS_KEY_LEFT: s = "\u2190"; break;
    case MOS_KEY_RIGHT: s = "\u2192"; break;
    case MOS_KEY_UP: s = "\u2191"; break;
    case MOS_KEY_DOWN: s = "\u2193"; break;
    case MOS_KEY_HOME: s = "Home"; break;
    case MOS_KEY_END: s = "End"; break;
    case MOS_KEY_PGUP: s = "PgUp"; break;
    case MOS_KEY_PGDN: s = "PgDn"; break;
    case MOS_KEY_DELETE: s = "Del"; break;
    case OSK_SHIFT: s = "\u21E7"; break;
    case OSK_CTRL: s = "Ctrl"; break;
    case OSK_SYM: s = g_osk_sym ? "abc" : "?123"; break;
    case OSK_HIDE: s = "\u25BC"; break;
    case ' ': s = ""; break;
    }
    if (s) { strcpy(buf, s); return; }
    buf[0] = (char)osk_char(code);
    buf[1] = 0;
}

static void draw_osk(rect clip) {
    if (!g_osk_enabled || (g_osk_shown && osk_under_menu())) return;
    mgui_font* f = osk_font();
    if (!g_osk_shown) {
        rect b = osk_button_rect();
        if (rempty(rinter(b, clip))) return;
        fill(clip, b, g_osk_hot == OSK_BUTTON ? 0x5A92E0 : 0x34404E);
        rect t = {b.x0, b.y0, b.x1, b.y0 + 1};
        fill(clip, t, 0x56647A);
        mgui_canvas c = back_canvas(rinter(clip, b));   /* a small keyboard: three rows of dots */
        (void)c;
        for (int r = 0; r < 3; r++)
            for (int k = 0; k < 6 - (r == 2) * 2; k++) {
                int x = b.x0 + 9 + k * 7 + (r == 2) * 7, y = b.y0 + 6 + r * 6;
                rect d = {x, y, x + 4, y + 4};
                if (r == 2) { d.x1 = b.x1 - 16; k = 9; }
                fill(clip, d, 0xD8DCE4);
            }
        return;
    }
    rect a = osk_rect();
    if (rempty(rinter(a, clip))) return;
    fill(clip, a, 0x1A222C);
    rect t = {a.x0, a.y0, a.x1, a.y0 + 1};
    fill(clip, t, 0x3A72C0);
    if (osk_wide()) {   /* the grip: a bar to take hold of */
        int cx = (a.x0 + a.x1) / 2;
        rect g = {cx - 40, a.y0 + 8, cx + 40, a.y0 + 13};
        fill(clip, g, g_osk_hot == OSK_GRIP_HIT ? 0x8AB8F0 : 0x56647A);
    }
    int n;
    const oskey* k = osk_keys(&n);
    mgui_canvas c = back_canvas(rinter(clip, a));
    int fh = f ? mgui_font_height(f) : 0;
    for (int i = 0; i < n; i++) {
        rect r;
        if (!osk_key_rect(i, &r) || rempty(rinter(r, clip))) continue;
        int code = k[i].code, special = !(code >= 0x20 && code < 0x7F);
        int on = (code == OSK_SHIFT && g_osk_shift) || (code == OSK_CTRL && g_osk_ctrl);
        uint32_t col = i == g_osk_hot ? 0x5A92E0 : on ? 0x3A72C0 : special ? 0x2A3442 : 0x3C4858;
        fill(clip, r, col);
        rect hl = {r.x0, r.y0, r.x1, r.y0 + 1};
        fill(clip, hl, i == g_osk_hot ? 0x8AB8F0 : 0x56647A);
        char lab[8];
        osk_label(code, lab);
        if (!lab[0] || !f) continue;
        int tw = mgui_text_width(f, lab);
        mgui_draw_text(&c, f, (r.x0 + r.x1 - tw) / 2, (r.y0 + r.y1 - fh) / 2, lab, special ? 0xB8C4D4 : 0xFFFFFF);
    }
}

/* Compose one rectangle into the back buffer, bottom to top. Drawing starts at the topmost
 * opaque window whose client area covers the whole rectangle; translucent windows, shadows
 * and per-pixel alpha blend with what is below them. */
static void compose(rect r) {
    int m = osk_wide() && g_osk_shown ? first_menu() : g_nwin;
    compose_layers(r, m);
    if (m < g_nwin) {   /* the floating keyboard goes under menus */
        draw_osk(r);
        draw_layers(r, m, g_nwin, 0);
    }
    if (g_drag == DRAG_RESIZE && g_drag_win) {
        window* w = g_drag_win;
        rect o = {w->x, w->y, w->x + g_resize_w, w->y + g_resize_h};
        rect a = {o.x0, o.y0, o.x1, o.y0 + 1}, b = {o.x0, o.y1 - 1, o.x1, o.y1};
        rect c = {o.x0, o.y0, o.x0 + 1, o.y1}, d = {o.x1 - 1, o.y0, o.x1, o.y1};
        fill(r, a, 0xFFFFFF); fill(r, b, 0xFFFFFF); fill(r, c, 0xFFFFFF); fill(r, d, 0xFFFFFF);
    }
    if (m == g_nwin) draw_osk(r);
    draw_cursor(r);
}

/* Windows 0..top-1 over r. */
static void compose_layers(rect r, int top) {
    int first = 0, covered = 0;
    for (int i = top - 1; i >= 0; i--)
        if (!g_z[i]->minimized && opaque(g_z[i]) && rcovers(client_rect(g_z[i]), r)) { first = i; covered = 1; break; }
    if (!covered) fill(r, r, 0x1E2A3A);
    draw_layers(r, first, top, covered);
}

/* Windows from..top-1 over what is in the back buffer; with base, window from fills r. */
static void draw_layers(rect r, int first, int top, int covered) {
    for (int i = first; i < top; i++) {
        window* w = g_z[i];
        if (w->minimized || rempty(rinter(extent(w), r))) continue;
        int base = covered && i == first;
        if (blurs(w) && !base) {
            rect b = rinter(r, outer(w));
            if (!rempty(b)) blur_below(b, i);
        }
        if (has_shadow(w) && !base) draw_shadow(r, w);
        if ((w->flags & MOS_WIN_DECORATED) && !base) {
            rect d = rinter(r, outer(w));
            if (w->opacity != 255 && g_under && !rempty(d)) {
                save_under(d);
                draw_decoration(r, w);
                mix_under(d, w->opacity);
            } else {
                draw_decoration(r, w);
            }
        }
        draw_client(r, w);
    }
}

static void present(rect r) {
    for (int y = r.y0; y < r.y1; y++)
        memcpy(g_fb + (long)y * g_fb_pitch + r.x0, g_back + (long)y * g_w + r.x0, (size_t)(r.x1 - r.x0) * 4);
}

/* ---------------------------------------------------------------- window management */
enum { HIT_NONE, HIT_CLIENT, HIT_TITLE, HIT_CLOSE, HIT_MAX, HIT_MIN, HIT_RESIZE };

static window* window_at(int x, int y, int* hit) {
    for (int i = g_nwin - 1; i >= 0; i--) {
        window* w = g_z[i];
        if (w->minimized) continue;
        rect o = outer(w), c = client_rect(w);
        if (!rcontains(o, x, y)) continue;
        if ((w->flags & MOS_WIN_RESIZABLE) && x >= c.x1 - 12 && y >= c.y1 - 12) *hit = HIT_RESIZE;
        else if (rcontains(c, x, y)) *hit = HIT_CLIENT;
        else if (rcontains(button_rect(w, 0), x, y)) *hit = HIT_CLOSE;
        else if ((w->flags & MOS_WIN_RESIZABLE) && rcontains(button_rect(w, 1), x, y)) *hit = HIT_MAX;
        else if (!(w->flags & MOS_WIN_NOMINIMIZE) && rcontains(button_rect(w, 2), x, y)) *hit = HIT_MIN;
        else if (y < c.y0) *hit = HIT_TITLE;
        else *hit = HIT_NONE;
        return w;
    }
    *hit = HIT_NONE;
    return 0;
}

static void send_simple(window* w, uint32_t type) {
    mos_event e;
    memset(&e, 0, sizeof e);
    e.type = type;
    push_event(w, e);
}

static void send_resize(window* w, int nw, int nh) {
    mos_event e;
    memset(&e, 0, sizeof e);
    e.type = MOS_EV_RESIZE;
    e.w = (uint32_t)nw;
    e.h = (uint32_t)nh;
    push_event(w, e);
}

static void toggle_maximize(window* w) {
    if (!(w->flags & MOS_WIN_RESIZABLE)) return;
    damage(extent(w));
    if (!w->maximized) {
        w->rx = w->x; w->ry = w->y; w->rw = w->w; w->rh = w->h;
        rect a = work_area(screen_of(w->x + w->w / 2, w->y + w->h / 2));
        w->x = a.x0 + BORDER;
        w->y = a.y0 + TITLE + BORDER;
        w->maximized = 1;
        send_resize(w, a.x1 - a.x0 - 2 * BORDER, a.y1 - a.y0 - TITLE - 2 * BORDER);
    } else {
        w->x = w->rx;
        w->y = w->ry;
        w->maximized = 0;
        send_resize(w, w->rw, w->rh);
    }
    damage(extent(w));
}

static void minimize(window* w) {
    if (w->flags & MOS_WIN_NOMINIMIZE) return;
    w->minimized = 1;
    damage(extent(w));
    if (g_focus == w) focus_top();
    notify_panels();
}

static void mouse_event_to(window* w, uint32_t type, int wheel) {
    mos_event e;
    memset(&e, 0, sizeof e);
    e.type = type;
    e.x = g_mx - w->x;
    e.y = g_my - w->y;
    e.button = g_buttons;
    e.wheel = wheel;
    e.mods = g_mods;
    push_event(w, e);
}

static void handle_key(const mos_kmsg_key* in);

static void osk_damage(void) { damage(g_osk_shown ? osk_rect() : osk_button_rect()); }

/* Maximised windows on the first monitor fill its work area (after the keyboard comes or goes). */
static void fit_maximized(void) {
    for (int i = 0; i < g_nwin; i++) {
        window* w = g_z[i];
        if (!w->maximized || (w->flags & (MOS_WIN_DESKTOP | MOS_WIN_PANEL))) continue;
        if (screen_of(w->x + w->w / 2, w->y + w->h / 2) != 0) continue;
        rect a = work_area(0);
        damage(extent(w));
        send_resize(w, a.x1 - a.x0 - 2 * BORDER, a.y1 - a.y0 - TITLE - 2 * BORDER);
    }
}

/* Show or hide the keyboard; maximised windows on the first monitor make room for it. */
static void osk_show(int on) {
    g_osk_enabled = 1;
    osk_damage();
    rect old = osk_rect();
    g_osk_shown = on;
    g_osk_hot = OSK_NONE;
    damage(old);
    osk_damage();
    fit_maximized();
}

static void osk_send(uint32_t key, uint32_t ch, uint32_t mods) {
    mos_kmsg_key k = {MOS_KMSG_KEY, key, ch, mods, 1};
    handle_key(&k);
    k.pressed = 0;
    handle_key(&k);
}

static void osk_press(int i) {
    if (i == OSK_BUTTON) { osk_show(1); return; }
    int n;
    const oskey* k = osk_keys(&n);
    if (i < 0 || i >= n || !k[i].w) return;
    int code = k[i].code;
    osk_damage();
    switch (code) {
    case OSK_SHIFT: g_osk_shift = !g_osk_shift; return;
    case OSK_CTRL: g_osk_ctrl = !g_osk_ctrl; return;
    case OSK_SYM: g_osk_sym = !g_osk_sym; g_osk_shift = 0; return;
    case OSK_HIDE: osk_show(0); return;
    }
    uint32_t mods = (g_osk_shift ? MOS_MOD_SHIFT : 0) | (g_osk_ctrl ? MOS_MOD_CTRL : 0);
    if (code >= 0x20 && code < 0x7F) {
        int c = osk_char(code);
        uint32_t key = (uint32_t)(c >= 'A' && c <= 'Z' ? c + 32 : c), ch = (uint32_t)c;
        if (g_osk_ctrl && (c | 32) >= 'a' && (c | 32) <= 'z') ch = (uint32_t)((c | 32) - 'a' + 1);
        osk_send(key, ch, mods);
    } else {
        uint32_t ch = code == MOS_KEY_ENTER ? '\n' : code < 0x20 ? (uint32_t)code : 0;
        osk_send((uint32_t)code, ch, mods);
    }
    g_osk_shift = g_osk_ctrl = 0;   /* one key each */
}

static void osk_set_hot(int i) {
    if (i == g_osk_hot) return;
    osk_damage();
    g_osk_hot = i;
}

/* A touch that starts on the keyboard presses the key under the finger when it lifts and
 * leaves the pointer alone. Returns 1 if the report was the keyboard's. */
static int osk_touch(const mos_kmsg_mouse* in) {
    int x = (int)((uint64_t)in->ax * (uint64_t)g_w / 65536), y = (int)((uint64_t)in->ay * (uint64_t)g_h / 65536);
    if (in->absolute & MOS_MOUSE_TOUCH_START) {
        if (!g_osk_enabled) { osk_show(1); g_osk_touch = 1; return 1; }   /* the first touch shows it */
        int k = osk_hit(x, y);
        g_osk_touch = k != OSK_NONE;
        if (g_osk_touch) osk_set_hot(k);
        if (k == OSK_GRIP_HIT) {
            rect a = osk_rect();
            g_osk_gx = x - a.x0;
            g_osk_gy = y - a.y0;
        }
    }
    if (!g_osk_touch) return 0;
    if (g_osk_hot == OSK_GRIP_HIT && !(in->absolute & MOS_MOUSE_TOUCH_START)) {   /* moving it */
        rect old = osk_rect();
        g_osk_x = x - g_osk_gx;
        g_osk_y = y - g_osk_gy;
        rect now = osk_rect();
        g_osk_x = now.x0;   /* where it stopped at an edge */
        g_osk_y = now.y0;
        damage(old);
        damage(now);
    }
    if (in->absolute & MOS_MOUSE_TOUCH_END) {
        int k = g_osk_hot;
        osk_set_hot(OSK_NONE);
        g_osk_touch = 0;
        if (k == OSK_GRIP_HIT) fit_maximized();   /* docked or not */
        else osk_press(k);
    }
    return 1;
}

static void handle_mouse(const mos_kmsg_mouse* in) {
    if ((in->absolute & MOS_MOUSE_TOUCH) && osk_touch(in)) return;
    int ox = g_mx, oy = g_my;
    rect old_cursor = cursor_rect();
    if (in->absolute & MOS_MOUSE_ABSOLUTE) {
        g_mx = (int)((uint64_t)in->ax * (uint64_t)g_w / 65536);
        g_my = (int)((uint64_t)in->ay * (uint64_t)g_h / 65536);
    } else {
        g_mx += in->dx;
        g_my += in->dy;
    }
    if (g_mx < 0) g_mx = 0;
    if (g_my < 0) g_my = 0;
    if (g_mx >= g_w) g_mx = g_w - 1;
    if (g_my >= g_h) g_my = g_h - 1;
    g_mods = in->mods;
    int moved = g_mx != ox || g_my != oy;
    if (moved) { damage(old_cursor); damage(cursor_rect()); g_cursor_moved = 1; }
    uint32_t pressed = in->buttons & ~g_buttons, released = g_buttons & ~in->buttons;
    g_buttons = in->buttons;
    static int osk_down;   /* a button went down on the keyboard: it has the release too */
    if (pressed && !osk_down && g_drag == DRAG_NONE && !g_capture) {
        int k = osk_hit(g_mx, g_my);
        if (k != OSK_NONE) { osk_down = 1; osk_set_hot(k); pressed = 0; }
    }
    if (osk_down) {
        if (!g_buttons) {
            int k = g_osk_hot;
            osk_down = 0;
            osk_set_hot(OSK_NONE);
            osk_press(k);
        }
        pressed = released = 0;
    }
    int hit;
    if (moved) {
        if (g_drag == DRAG_MOVE && g_drag_win) {
            damage(extent(g_drag_win));
            g_drag_win->x = g_mx - g_drag_dx;
            g_drag_win->y = g_my - g_drag_dy;
            if (g_drag_win->y < TITLE + BORDER) g_drag_win->y = TITLE + BORDER;
            damage(extent(g_drag_win));
        } else if (g_drag == DRAG_RESIZE && g_drag_win) {
            window* w = g_drag_win;
            rect a = {w->x, w->y, w->x + g_resize_w + 1, w->y + g_resize_h + 1};
            damage(a);
            g_resize_w = g_mx - w->x + 1;
            g_resize_h = g_my - w->y + 1;
            if (g_resize_w < 80) g_resize_w = 80;
            if (g_resize_h < 40) g_resize_h = 40;
            rect b = {w->x, w->y, w->x + g_resize_w + 1, w->y + g_resize_h + 1};
            damage(b);
        } else {
            window* w = g_capture ? g_capture : window_at(g_mx, g_my, &hit);
            if (w && (g_capture || hit == HIT_CLIENT)) mouse_event_to(w, MOS_EV_MOUSE_MOVE, 0);
        }
    }
    if (pressed) {
        window* w = window_at(g_mx, g_my, &hit);
        if (w) {
            if (!(w->flags & MOS_WIN_PANEL)) {
                if (!(w->flags & MOS_WIN_DESKTOP)) raise_window(w);
                set_focus(w);
            }
            switch (hit) {
            case HIT_CLIENT: g_capture = w; mouse_event_to(w, MOS_EV_MOUSE_DOWN, 0); break;
            case HIT_TITLE:
                if (!w->maximized) {
                    g_drag = DRAG_MOVE;
                    g_drag_win = w;
                    g_drag_dx = g_mx - w->x;
                    g_drag_dy = g_my - w->y;
                }
                break;
            case HIT_RESIZE:
                g_drag = DRAG_RESIZE;
                g_drag_win = w;
                g_resize_w = w->w;
                g_resize_h = w->h;
                break;
            case HIT_CLOSE: send_simple(w, MOS_EV_CLOSE); break;
            case HIT_MAX: toggle_maximize(w); break;
            case HIT_MIN: minimize(w); break;
            default: break;
            }
        }
    }
    if (released) {
        if (g_drag == DRAG_RESIZE && g_drag_win) {
            rect a = {g_drag_win->x, g_drag_win->y, g_drag_win->x + g_resize_w + 1, g_drag_win->y + g_resize_h + 1};
            damage(a);
            send_resize(g_drag_win, g_resize_w, g_resize_h);
        }
        if (g_drag != DRAG_NONE) {
            g_drag = DRAG_NONE;
            g_drag_win = 0;
        } else if (g_capture) {
            mouse_event_to(g_capture, MOS_EV_MOUSE_UP, 0);
        }
        if (!g_buttons) g_capture = 0;
    }
    if (in->wheel) {
        window* w = window_at(g_mx, g_my, &hit);
        if (w && hit == HIT_CLIENT) mouse_event_to(w, MOS_EV_MOUSE_WHEEL, in->wheel);
    }
}

static void cycle_focus(void) { /* Alt+Tab: bring the bottom-most normal window to the top */
    for (int i = 0; i < g_nwin; i++) {
        window* w = g_z[i];
        if (w->flags & (MOS_WIN_DESKTOP | MOS_WIN_PANEL)) continue;
        if (w == g_focus && g_nwin > 1) continue;
        w->minimized = 0;
        raise_window(w);
        set_focus(w);
        notify_panels();
        return;
    }
}

static void handle_key(const mos_kmsg_key* in) {
    g_mods = in->mods;
    if (in->pressed && (in->mods & MOS_MOD_ALT) && in->key == MOS_KEY_TAB) { cycle_focus(); return; }
    if (in->pressed && (in->mods & (MOS_MOD_ALT | MOS_MOD_CTRL)) == (MOS_MOD_ALT | MOS_MOD_CTRL) && in->key == 'k') {
        osk_show(!g_osk_shown);
        return;
    }
    if (in->pressed && (in->mods & MOS_MOD_ALT) && in->key == MOS_KEY_F1 + 3 && g_focus) {
        send_simple(g_focus, MOS_EV_CLOSE);
        return;
    }
    if (!g_focus) return;
    mos_event e;
    memset(&e, 0, sizeof e);
    e.type = in->pressed ? MOS_EV_KEY_DOWN : MOS_EV_KEY_UP;
    e.key = in->key;
    e.ch = in->ch;
    e.mods = in->mods;
    push_event(g_focus, e);
}

/* ---------------------------------------------------------------- client requests */
static void destroy_window(window* w) {
    damage(extent(w));
    z_remove(w);
    if (g_capture == w) g_capture = 0;
    if (g_drag_win == w) { g_drag_win = 0; g_drag = DRAG_NONE; }
    int was_focus = g_focus == w;
    if (was_focus) g_focus = 0;
    mos_shm_unmap(w->surface);
    free(w);
    if (was_focus) focus_top();
    notify_panels();
}

static uint32_t* surface_lock_word(uint32_t* surface, uint64_t size, int w, int h) {
    return size >= MOS_SURFACE_SIZE(w, h) ? (uint32_t*)((char*)surface + MOS_SURFACE_LOCK_OFFSET(w, h)) : 0;
}

static void reply(int pid, mos_smsg* m) { send_to(pid, m, offsetof(mos_smsg, entries)); }

static void req_create(int pid, const mos_cmsg* m) {
    mos_smsg r;
    memset(&r, 0, sizeof r);
    r.type = SMSG_CREATED;
    r.seq = m->seq;
    int w = (int)m->w, h = (int)m->h;
    unsigned flags = m->params.flags;
    uint32_t* surface = 0;
    uint64_t surface_size = 0;
    if (g_nwin >= MAX_WINDOWS || w <= 0 || h <= 0 || w > g_w || h > g_h) r.result = -MOS_EINVAL;
    else {
        mos_map_info info;
        surface = (uint32_t*)mos_shm_map(m->shm, &info);
        if (!surface) r.result = -MOS_EACCES;
        else if (info.size < (uint64_t)w * h * 4) { mos_shm_unmap(surface); surface = 0; r.result = -MOS_EINVAL; }
        else surface_size = info.size;
    }
    if (!surface) { reply(pid, &r); return; }
    window* win = (window*)calloc(1, sizeof *win);
    win->wid = g_next_wid++;
    win->pid = pid;
    win->flags = flags;
    win->opacity = 255;
    win->w = w;
    win->h = h;
    win->surface = surface;
    win->lock = surface_lock_word(surface, surface_size, w, h);
    strncpy(win->title, m->params.title, sizeof win->title - 1);
    static int cascade;
    if (flags & MOS_WIN_DESKTOP) {
        win->x = win->y = 0;
    } else if (m->params.x < 0 || m->params.y < 0) {
        win->x = 150 + (cascade % 8) * 32;
        win->y = 60 + (cascade % 8) * 28;
        cascade++;
        int sw = g_scr[0].x1, sh = g_scr[0].y1;   /* on the first monitor */
        if (win->x + w > sw) win->x = sw > w ? (sw - w) / 2 : 0;
        if (win->y + h > sh) win->y = sh > h ? (sh - h) / 2 : TITLE + BORDER;
    } else {
        win->x = m->params.x;
        win->y = m->params.y;
    }
    win->minimized = (flags & MOS_WIN_HIDDEN) != 0;
    g_z[g_nwin++] = win;
    raise_window(win);
    r.result = win->wid;
    r.x = win->x;
    r.y = win->y;
    r.w = (uint32_t)w;
    r.h = (uint32_t)h;
    reply(pid, &r);
    if (!(flags & (MOS_WIN_PANEL | MOS_WIN_DESKTOP)) && !win->minimized) set_focus(win);
    else notify_panels();
}

static void req_attach(int pid, const mos_cmsg* m) {
    mos_smsg r;
    memset(&r, 0, sizeof r);
    r.type = SMSG_ATTACHED;
    r.seq = m->seq;
    window* w = find_window(m->wid);
    int nw = (int)m->w, nh = (int)m->h;
    if (!w || w->pid != pid || nw <= 0 || nh <= 0 || nw > g_w || nh > g_h) {
        r.result = -MOS_EINVAL;
    } else {
        mos_map_info info;
        uint32_t* s = (uint32_t*)mos_shm_map(m->shm, &info);
        if (!s || info.size < (uint64_t)nw * nh * 4) {
            if (s) mos_shm_unmap(s);
            r.result = -MOS_EACCES;
        } else {
            damage(extent(w));
            mos_shm_unmap(w->surface);
            w->surface = s;
            w->lock = surface_lock_word(s, info.size, nw, nh);
            w->w = nw;
            w->h = nh;
            damage(extent(w));
        }
    }
    reply(pid, &r);
}

static void req_list(int pid, const mos_cmsg* m) {
    mos_smsg r;
    memset(&r, 0, sizeof r);
    r.type = SMSG_LIST;
    r.seq = m->seq;
    int i = 0;
    do {
        r.count = 0;
        for (; i < g_nwin && r.count < MOS_SMSG_LIST_MAX; i++) {
            window* w = g_z[i];
            mos_win_entry* e = &r.entries[r.count++];
            e->wid = w->wid;
            e->pid = w->pid;
            e->flags = w->flags;
            e->state = (w->minimized ? MOS_WINLIST_MINIMIZED : 0) | (w == g_focus ? MOS_WINLIST_FOCUSED : 0);
            strncpy(e->title, w->title, sizeof e->title);
        }
        r.more = i < g_nwin;
        send_to(pid, &r, offsetof(mos_smsg, entries) + r.count * sizeof(mos_win_entry));
    } while (r.more);
}

static int client_has_panel(int pid) {
    for (int i = 0; i < g_nwin; i++)
        if (g_z[i]->pid == pid && (g_z[i]->flags & MOS_WIN_PANEL)) return 1;
    return 0;
}

static void req_activate(const mos_cmsg* m) {
    window* w = find_window(m->wid);
    if (!w) return;
    int action = m->action;
    if (action == MOS_ACT_TOGGLE) action = (w == g_focus && !w->minimized) ? MOS_ACT_MINIMIZE : MOS_ACT_RAISE;
    if (action == MOS_ACT_MINIMIZE) {
        minimize(w);
    } else {
        w->minimized = 0;
        raise_window(w);
        set_focus(w);
        notify_panels();
    }
}

static void req_clip_set(int pid, const mos_cmsg* m);
static void req_clip_get(int pid, const mos_cmsg* m);

static void handle_client(int pid, const mos_cmsg* m) {
    window* w = find_window(m->wid);
    int own = w && w->pid == pid;
    switch (m->type) {
    case CMSG_HELLO: {
        client* c = find_client(pid);
        if (!c) c = find_client(0);
        if (!c) return;
        c->pid = pid;
        c->port = m->port;
        mos_smsg r;
        memset(&r, 0, sizeof r);
        r.type = SMSG_WELCOME;
        r.w = (uint32_t)g_w;
        r.h = (uint32_t)g_h;
        reply(pid, &r);
        break;
    }
    case CMSG_CREATE: req_create(pid, m); break;
    case CMSG_DESTROY: if (own) destroy_window(w); break;
    case CMSG_PRESENT:
        if (own && !w->minimized) {
            rect r = client_rect(w);
            if (m->w && m->h) {
                rect s = {w->x + m->x, w->y + m->y, w->x + m->x + (int)m->w, w->y + m->y + (int)m->h};
                r = rinter(r, s);
            }
            damage(r);
        }
        break;
    case CMSG_TITLE:
        if (own) {
            strncpy(w->title, m->title, sizeof w->title - 1);
            w->title[sizeof w->title - 1] = 0;
            damage(extent(w));
            notify_panels();
        }
        break;
    case CMSG_MOVE:
        if (own) {
            damage(extent(w));
            w->x = m->x;
            w->y = m->y;
            damage(extent(w));
        }
        break;
    case CMSG_OPACITY:
        if (own) {
            int a = m->action < 0 ? 0 : m->action > 255 ? 255 : m->action;
            if (a != w->opacity) { w->opacity = a; damage(extent(w)); }
        }
        break;
    case CMSG_ATTACH: req_attach(pid, m); break;
    case CMSG_CLIP_SET: req_clip_set(pid, m); break;
    case CMSG_CLIP_GET: req_clip_get(pid, m); break;
    case CMSG_LIST: req_list(pid, m); break;
    case CMSG_ACTIVATE:
        /* a client may raise or minimise its own windows; only a panel (the task bar) may
         * switch to another client's window, so no app can steal focus or hide others */
        if (own || client_has_panel(pid)) req_activate(m);
        break;
    case CMSG_SCREEN: {
        mos_smsg r;
        memset(&r, 0, sizeof r);
        r.type = SMSG_SCREEN;
        r.seq = m->seq;
        r.screen.width = (uint32_t)g_w;
        r.screen.height = (uint32_t)g_h;
        r.screen.bpp = 32;
        r.screen.windows = (uint32_t)g_nwin;
        r.screen.nscreens = (uint32_t)g_nscr;
        for (int i = 0; i < g_nscr && i < 4; i++) {
            r.screen.screens[i].x = g_scr[i].x0;
            r.screen.screens[i].y = g_scr[i].y0;
            r.screen.screens[i].w = (uint32_t)(g_scr[i].x1 - g_scr[i].x0);
            r.screen.screens[i].h = (uint32_t)(g_scr[i].y1 - g_scr[i].y0);
        }
        reply(pid, &r);
        break;
    }
    }
}

/* ---------------------------------------------------------------- clipboard
 * The text lives here; a reader gets a fresh shared-memory copy granted to it. The last few
 * copies stay alive (a reader maps its copy as soon as the reply arrives) and are released
 * in turn. */
static char* g_clip;
static uint32_t g_clip_len;
static int g_clip_kind;
static int g_clip_out[4], g_clip_next;

static void clip_reply(int pid, uint32_t seq, int result, uint32_t len, int kind) {
    mos_smsg r;
    memset(&r, 0, sizeof r);
    r.type = SMSG_CLIP;
    r.seq = seq;
    r.result = result;
    r.w = len;
    r.x = kind;
    reply(pid, &r);
}

static void req_clip_set(int pid, const mos_cmsg* m) {
    if (m->w > MOS_CLIP_MAX) { clip_reply(pid, m->seq, -MOS_E2BIG, 0, 0); return; }
    char* copy = malloc(m->w + 1);
    mos_map_info info;
    const char* src = m->w ? (const char*)mos_shm_map(m->shm, &info) : 0;
    if (!copy || (m->w && (!src || info.size < m->w))) {
        if (src) mos_shm_unmap((void*)src);
        free(copy);
        clip_reply(pid, m->seq, -MOS_EINVAL, 0, 0);
        return;
    }
    if (m->w) memcpy(copy, src, m->w);
    copy[m->w] = 0;
    if (src) mos_shm_unmap((void*)src);
    free(g_clip);
    g_clip = copy;
    g_clip_len = m->w;
    g_clip_kind = m->action;
    clip_reply(pid, m->seq, 0, m->w, m->action);
}

static void req_clip_get(int pid, const mos_cmsg* m) {
    if (!g_clip_len) { clip_reply(pid, m->seq, 0, 0, g_clip_kind); return; }
    int shm = mos_shm_create(g_clip_len);
    char* dst = shm < 0 ? 0 : (char*)mos_shm_map(shm, 0);
    if (!dst || mos_shm_grant(shm, pid)) {
        if (dst) mos_shm_unmap(dst);
        if (shm >= 0) mos_shm_release(shm);
        clip_reply(pid, m->seq, -MOS_ENOMEM, 0, 0);
        return;
    }
    memcpy(dst, g_clip, g_clip_len);
    mos_shm_unmap(dst);
    if (g_clip_out[g_clip_next] > 0) mos_shm_release(g_clip_out[g_clip_next]);
    g_clip_out[g_clip_next] = shm;
    g_clip_next = (g_clip_next + 1) % 4;
    clip_reply(pid, m->seq, shm, g_clip_len, g_clip_kind);
}

static void client_exited(int pid) {
    for (int i = g_nwin - 1; i >= 0; i--)
        if (i < g_nwin && g_z[i]->pid == pid) destroy_window(g_z[i]);
    client* c = find_client(pid);
    if (c) c->pid = c->port = 0;
}

/* A new screen size (the `display` tool, or the host window was resized). Windows keep
 * their places where they still fit; maximised ones, the desktop and the panels follow. */
static void change_mode(uint32_t nw, uint32_t nh) {
    mos_map_info fb;
    memset(&fb, 0, sizeof fb);
    int r = mos_display_set_mode(nw, nh, &fb);
    if (fb.addr) {   /* the old mapping is gone either way */
        g_fb = (uint32_t*)(uintptr_t)fb.addr;
        g_fb_pitch = (int)(fb.pitch / 4);
    }
    if (r < 0 || !fb.addr || ((int)fb.width == g_w && (int)fb.height == g_h)) {
        rect all = {0, 0, g_w, g_h};
        damage(all);
        return;
    }
    uint32_t* back = (uint32_t*)malloc((size_t)fb.width * fb.height * 4);
    uint32_t* under = (uint32_t*)malloc((size_t)fb.width * fb.height * 4);
    if (!back || !under) { free(back); free(under); perror("compositor: back buffer"); return; }
    free(g_back);
    free(g_under);
    g_back = back;
    g_under = under;
    int ow = g_w, oh = g_h, old_s0w = g_scr[0].x1 - g_scr[0].x0;
    g_w = (int)fb.width;
    g_h = (int)fb.height;
    g_osk_x = g_osk_y = -1;   /* the keyboard back on the bottom edge */
    load_screens();
    for (int i = 0; i < g_nwin; i++) {
        window* w = g_z[i];
        if (w->flags & MOS_WIN_DESKTOP) {
            w->x = w->y = 0;
            send_resize(w, g_w, g_h);
        } else if ((w->flags & MOS_WIN_PANEL) && w->w >= old_s0w / 2) {   /* the task bar: first monitor
             * (perhaps not grown to the last size yet: the screen can turn twice quickly) */
            w->x = g_scr[0].x0;
            if (w->y > oh / 2) w->y = g_scr[0].y1 - w->h;
            send_resize(w, g_scr[0].x1 - g_scr[0].x0, w->h);
        }
    }
    int panel_h = g_h - work_area(0).y1;
    for (int i = 0; i < g_nwin; i++) {
        window* w = g_z[i];
        if (w->flags & (MOS_WIN_DESKTOP | MOS_WIN_PANEL)) continue;
        if (w->maximized) {
            int s = screen_of(w->x * g_w / ow, w->y * g_h / oh);
            rect a = work_area(s);
            w->x = a.x0 + BORDER;
            w->y = a.y0 + TITLE + BORDER;
            send_resize(w, a.x1 - a.x0 - 2 * BORDER, a.y1 - a.y0 - TITLE - 2 * BORDER);
            continue;
        }
        if (w->x + 40 > g_w) w->x = g_w - 40 > BORDER ? g_w - 40 : BORDER;
        if (w->y + 8 > g_h - panel_h) w->y = g_h - panel_h - 8 > TITLE + BORDER ? g_h - panel_h - 8 : TITLE + BORDER;
        if (w->w > g_w || w->h > g_h) {
            int cw = w->w > g_w - 2 * BORDER ? g_w - 2 * BORDER : w->w;
            int ch = w->h > g_h - panel_h - TITLE - 2 * BORDER ? g_h - panel_h - TITLE - 2 * BORDER : w->h;
            w->x = BORDER;
            w->y = TITLE + BORDER;
            send_resize(w, cw, ch);
        }
    }
    g_mx = g_mx * g_w / ow;
    g_my = g_my * g_h / oh;
    g_cursor_moved = 1;
    rect all = {0, 0, g_w, g_h};
    g_ndamage = 0;
    damage(all);
    printf("compositor: %dx%d\n", g_w, g_h);
}

static void handle_message(const void* buf, int len, int sender) {
    if (sender == 0) { /* kernel: input and process exits */
        uint32_t type = *(const uint32_t*)buf;
        if (type == MOS_KMSG_KEY && len >= (int)sizeof(mos_kmsg_key)) handle_key((const mos_kmsg_key*)buf);
        else if (type == MOS_KMSG_MOUSE && len >= (int)sizeof(mos_kmsg_mouse)) handle_mouse((const mos_kmsg_mouse*)buf);
        else if (type == MOS_KMSG_PROC_EXIT) client_exited(((const mos_kmsg_exit*)buf)->pid);
        else if (type == MOS_KMSG_DISPLAY && len >= (int)sizeof(mos_kmsg_display)) {
            const mos_kmsg_display* d = (const mos_kmsg_display*)buf;
            change_mode(d->width, d->height);
        }
        return;
    }
    if (len >= (int)offsetof(mos_cmsg, params)) {
        mos_cmsg m;
        memset(&m, 0, sizeof m);
        memcpy(&m, buf, (size_t)len < sizeof m ? (size_t)len : sizeof m);
        m.params.title[sizeof m.params.title - 1] = 0;
        handle_client(sender, &m);
    }
}

int main(void) {
    mos_map_info fb;
    if (mos_fb_acquire(&fb)) {
        perror("compositor: framebuffer");
        return 1;
    }
    if (fb.bpp != 32) { fprintf(stderr, "compositor: need a 32 bpp framebuffer\n"); return 1; }
    g_fb = (uint32_t*)(uintptr_t)fb.addr;
    g_fb_pitch = (int)(fb.pitch / 4);
    g_w = (int)fb.width;
    g_h = (int)fb.height;
    g_back = (uint32_t*)malloc((size_t)g_w * g_h * 4);
    g_under = (uint32_t*)malloc((size_t)g_w * g_h * 4);   /* NULL: translucent decorations drawn opaque */
    int port = mos_port_create(MOS_COMPOSITOR_PORT, 512 * 1024);
    if (!g_back || port < 0 || mos_input_attach(port) || mos_proc_watch(port)) {
        perror("compositor: setup");
        return 1;
    }
    g_title_font = mgui_font_ui_bold();
    g_mx = g_w / 2;
    g_my = g_h / 2;
    mos_display_info di;
    if (mos_display_get_info(&di) == 0) {
        g_needs_flush = (di.flags & MOS_DISPLAY_FLUSH) != 0;
        if (di.flags & MOS_DISPLAY_HW_CURSOR) hwcursor_init();
        if (di.flags & MOS_DISPLAY_TOUCH) g_osk_enabled = g_osk_shown = 1;   /* a phone */
    }
    load_screens();
    rect all = {0, 0, g_w, g_h};
    damage(all);
    printf("compositor: %dx%d, port %d, %s titles%s", g_w, g_h, port, g_title_font ? "TrueType" : "bitmap",
           g_hwcursor ? ", hardware cursor" : "");
    if (g_nscr > 1) printf(", %d screens", g_nscr);
    printf("\n");
    static uint8_t buf[MOS_PORT_MSG_MAX];
    for (;;) {
        static int menu_was;
        int menu = g_osk_shown && osk_under_menu();
        if (menu != menu_was) {
            menu_was = menu;
            damage(osk_rect());
            fit_maximized();   /* the keyboard's room goes to them while the menu is open */
        }
        for (int i = 0; i < g_ndamage; i++) compose(g_damage[i]);
        for (int i = 0; i < g_ndamage; i++) present(g_damage[i]);
        if (g_needs_flush && g_ndamage) {
            mos_rect fr[MAX_DAMAGE];
            for (int i = 0; i < g_ndamage; i++) {
                fr[i].x = g_damage[i].x0;
                fr[i].y = g_damage[i].y0;
                fr[i].w = (uint32_t)(g_damage[i].x1 - g_damage[i].x0);
                fr[i].h = (uint32_t)(g_damage[i].y1 - g_damage[i].y0);
            }
            mos_display_flush(fr, g_ndamage);
        }
        g_ndamage = 0;
        if (g_hwcursor && g_cursor_moved) mos_display_cursor(MOS_CURSOR_MOVE, g_mx, g_my, 0);
        g_cursor_moved = 0;
        mos_port_msg_info info;
        int n = mos_port_recv(port, buf, sizeof buf, 0, &info); /* wait for work */
        while (n >= 0) {
            handle_message(buf, n, info.sender_pid);
            n = mos_port_recv(port, buf, sizeof buf, MOS_PORT_NOWAIT, &info); /* drain before drawing */
        }
    }
}
