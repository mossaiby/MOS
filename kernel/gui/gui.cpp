// MOS compositor and window manager.
//
// Threads: input drivers (IRQ context) only append raw input to g_input and wake the
// compositor thread. All window-manager logic (focus, dragging, decorations, event
// routing) and all compositing run in that thread under g_lock. System calls take
// g_lock briefly to create/destroy windows, queue damage or read events.
//
// Rendering: windows are composed bottom-to-top into a back buffer for each damaged
// rectangle, the mouse cursor is drawn last, then the rectangle is copied to the
// linear framebuffer.
#include "gui/gui.h"
#include "gui/fbcon.h"
#include "drivers/input.h"
#include "proc/process.h"
#include "sched/sync.h"
#include "core/kernel.h"
#include "core/log.h"
#include "core/list.h"
#include "core/spinlock.h"
#include "core/new.h"
#include "core/time.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace gui {

static constexpr int TITLE = MOS_WIN_TITLE_H, BORDER = MOS_WIN_BORDER;
static constexpr int QUEUE = 256;
static constexpr int MAX_DAMAGE = 16;
static constexpr uint64_t SURFACE_VA_BASE = 0xFFFFDA0000000000ull;

struct Rect {
    int x0, y0, x1, y1; // half-open
    bool empty() const { return x1 <= x0 || y1 <= y0; }
};
static Rect intersect(Rect a, Rect b) {
    return {a.x0 > b.x0 ? a.x0 : b.x0, a.y0 > b.y0 ? a.y0 : b.y0, a.x1 < b.x1 ? a.x1 : b.x1, a.y1 < b.y1 ? a.y1 : b.y1};
}
static Rect unite(Rect a, Rect b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    return {a.x0 < b.x0 ? a.x0 : b.x0, a.y0 < b.y0 ? a.y0 : b.y0, a.x1 > b.x1 ? a.x1 : b.x1, a.y1 > b.y1 ? a.y1 : b.y1};
}
static bool contains(Rect r, int x, int y) { return x >= r.x0 && x < r.x1 && y >= r.y0 && y < r.y1; }

struct Window {
    int wid;
    proc::Process* owner;
    int pid;
    uint32_t flags;
    int x, y;            // client origin (screen)
    uint32_t w, h;
    uint32_t* surface;   // kernel mapping
    uint64_t* frames;
    size_t npages;
    uint64_t user_va;
    bool minimized, maximized;
    int rx, ry;
    uint32_t rw, rh;
    char title[64];
    mos_event q[QUEUE];
    int qhead, qcount;
    sched::WaitQueue waiters;
    ListNode z;          // z-order list, front = bottom
};

static sched::Mutex g_lock;
static List g_windows;
static int g_next_wid = 1;
static Window* g_focus;
static sched::WaitQueue g_any_event;   // waiters for "any of my windows"
static uint64_t g_event_gen;           // bumped (under the scheduler lock) for every queued event

static uint32_t* g_fb;
static uint32_t* g_back;
static int g_w, g_h, g_pitch;          // pitch in pixels
static bool g_started;
static uint64_t g_surface_va = SURFACE_VA_BASE;
static kern::Spinlock g_va_lock;

static Rect g_damage[MAX_DAMAGE];
static int g_ndamage;

// mouse / interaction state (compositor thread only)
static int g_mx, g_my;
static uint32_t g_buttons;
enum class Drag { None, Move, Resize };
static Drag g_drag;
static Window* g_drag_win;
static int g_drag_dx, g_drag_dy;
static int g_resize_w, g_resize_h;
static Window* g_capture;

// raw input from drivers
struct RawInput {
    uint8_t kind; // 0 key, 1 mouse
    bool pressed, absolute;
    uint32_t key, ch, mods, buttons;
    int dx, dy, wheel;
    uint32_t ax, ay;
};
static RawInput g_input[256];
static int g_in_head, g_in_count;
static kern::IrqSpinlock g_input_lock;
static sched::Semaphore g_wake(0);
static volatile bool g_wake_pending;
static volatile bool g_busy;

// ---------------------------------------------------------------- helpers
static void wake() {
    if (!__atomic_exchange_n(&g_wake_pending, true, __ATOMIC_ACQ_REL)) g_wake.up();
}

static void damage(Rect r) {
    r = intersect(r, Rect{0, 0, g_w, g_h});
    if (r.empty()) return;
    for (int i = 0; i < g_ndamage; i++) {
        Rect u = unite(g_damage[i], r);
        int area_u = (u.x1 - u.x0) * (u.y1 - u.y0);
        int area_s = (g_damage[i].x1 - g_damage[i].x0) * (g_damage[i].y1 - g_damage[i].y0) + (r.x1 - r.x0) * (r.y1 - r.y0);
        if (area_u <= area_s + area_s / 4) { // merge when it does not waste much
            g_damage[i] = u;
            return;
        }
    }
    if (g_ndamage < MAX_DAMAGE) {
        g_damage[g_ndamage++] = r;
    } else {
        for (int i = 1; i < g_ndamage; i++) g_damage[0] = unite(g_damage[0], g_damage[i]);
        g_damage[0] = unite(g_damage[0], r);
        g_ndamage = 1;
    }
}

static Rect outer(const Window* w) {
    if (!(w->flags & MOS_WIN_DECORATED)) return {w->x, w->y, w->x + (int)w->w, w->y + (int)w->h};
    return {w->x - BORDER, w->y - TITLE - BORDER, w->x + (int)w->w + BORDER, w->y + (int)w->h + BORDER};
}
static Rect client(const Window* w) { return {w->x, w->y, w->x + (int)w->w, w->y + (int)w->h}; }

static Window* win_of(ListNode* n) { return container_of(n, Window, z); }

static Window* find(int wid) {
    list_for_each(n, g_windows) {
        Window* w = win_of(n);
        if (w->wid == wid) return w;
    }
    return nullptr;
}

static void push_event(Window* w, mos_event e) {
    e.wid = w->wid;
    uint64_t f = sched::lock();
    if (w->qcount && e.type == MOS_EV_MOUSE_MOVE) {
        mos_event& last = w->q[(w->qhead + w->qcount - 1) % QUEUE];
        if (last.type == MOS_EV_MOUSE_MOVE) { last = e; sched::unlock(f); return; } // coalesce
    }
    if (w->qcount == QUEUE) { w->qhead = (w->qhead + 1) % QUEUE; w->qcount--; }
    w->q[(w->qhead + w->qcount) % QUEUE] = e;
    w->qcount++;
    g_event_gen++;
    sched::wake_all_locked(&w->waiters);
    sched::wake_all_locked(&g_any_event);
    sched::unlock(f);
}

static void notify_panels() {
    list_for_each(n, g_windows) {
        Window* w = win_of(n);
        if (w->flags & MOS_WIN_PANEL) {
            mos_event e{};
            e.type = MOS_EV_WINLIST;
            push_event(w, e);
        }
    }
}

// Keep z-order bands: desktop windows at the bottom, panels at the top.
static void raise(Window* w) {
    g_windows.remove(&w->z);
    if (w->flags & MOS_WIN_DESKTOP) {
        g_windows.push_front(&w->z);
    } else if (w->flags & MOS_WIN_PANEL) {
        g_windows.push_back(&w->z);
    } else {
        ListNode* pos = g_windows.end();
        for (ListNode* n = g_windows.begin(); n != g_windows.end(); n = n->next)
            if (win_of(n)->flags & MOS_WIN_PANEL) { pos = n; break; }
        g_windows.insert_before(pos, &w->z);
    }
    damage(outer(w));
}

static void set_focus(Window* w) {
    if (w == g_focus) return;
    if (g_focus) {
        mos_event e{};
        e.type = MOS_EV_FOCUS;
        e.button = 0;
        push_event(g_focus, e);
        damage(outer(g_focus));
    }
    g_focus = w;
    if (w) {
        mos_event e{};
        e.type = MOS_EV_FOCUS;
        e.button = 1;
        push_event(w, e);
        damage(outer(w));
    }
    notify_panels();
}

static void focus_top() {
    Window* best = nullptr;
    list_for_each(n, g_windows) {
        Window* w = win_of(n);
        if (!w->minimized && !(w->flags & (MOS_WIN_PANEL | MOS_WIN_DESKTOP))) best = w;
    }
    set_focus(best);
}

// ---------------------------------------------------------------- drawing
static inline void fill(Rect clip, Rect r, uint32_t c) {
    r = intersect(r, clip);
    for (int y = r.y0; y < r.y1; y++) {
        uint32_t* p = g_back + y * g_w;
        for (int x = r.x0; x < r.x1; x++) p[x] = c;
    }
}

static void text(Rect clip, int x, int y, const char* s, uint32_t c) {
    for (; *s; s++, x += 8) {
        if (x >= clip.x1) break;
        const uint8_t* g = &kern::g_font[(unsigned char)*s * 16];
        for (int row = 0; row < 16; row++) {
            int py = y + row;
            if (py < clip.y0 || py >= clip.y1) continue;
            uint8_t bits = g[row];
            for (int col = 0; col < 8; col++) {
                int px = x + col;
                if ((bits & (0x80 >> col)) && px >= clip.x0 && px < clip.x1) g_back[py * g_w + px] = c;
            }
        }
    }
}

enum Hit { HIT_NONE, HIT_CLIENT, HIT_TITLE, HIT_CLOSE, HIT_MAX, HIT_MIN, HIT_RESIZE };

static Rect button_rect(const Window* w, int idx) { // 0 close, 1 max, 2 min (right to left)
    int bx = w->x + (int)w->w - 20 - idx * 22;
    int by = w->y - TITLE + 3;
    return {bx, by, bx + 18, by + 18};
}

static void draw_decoration(Rect clip, const Window* w) {
    bool focused = w == g_focus;
    Rect o = outer(w);
    uint32_t border = focused ? 0x2F5F9F : 0x5A5A64;
    uint32_t bar = focused ? 0x3A72C0 : 0x6E6E78;
    fill(clip, {o.x0, o.y0, o.x1, o.y0 + BORDER}, border);
    fill(clip, {o.x0, o.y1 - BORDER, o.x1, o.y1}, border);
    fill(clip, {o.x0, o.y0, o.x0 + BORDER, o.y1}, border);
    fill(clip, {o.x1 - BORDER, o.y0, o.x1, o.y1}, border);
    Rect tb = {w->x, w->y - TITLE, w->x + (int)w->w, w->y};
    fill(clip, tb, bar);
    fill(clip, {tb.x0, tb.y0, tb.x1, tb.y0 + 1}, focused ? 0x5A92E0 : 0x8A8A94);
    Rect tclip = intersect(clip, {tb.x0, tb.y0, tb.x1 - 70, tb.y1});
    text(tclip, w->x + 8, w->y - TITLE + 4, w->title, 0xFFFFFF);
    static const uint32_t bcol[3] = {0xC84040, 0x4A8A4A, 0x9A8A3A};
    for (int i = 0; i < 3; i++) {
        if (i == 1 && !(w->flags & MOS_WIN_RESIZABLE)) continue;
        Rect b = button_rect(w, i);
        fill(clip, b, bcol[i]);
        int cx = b.x0 + 5, cy = b.y0 + 5;
        if (i == 0) { // X
            for (int k = 0; k < 8; k++) {
                fill(clip, {cx + k, cy + k, cx + k + 1, cy + k + 1}, 0xFFFFFF);
                fill(clip, {cx + 7 - k, cy + k, cx + 8 - k, cy + k + 1}, 0xFFFFFF);
            }
        } else if (i == 1) { // square
            fill(clip, {cx, cy, cx + 8, cy + 2}, 0xFFFFFF);
            fill(clip, {cx, cy + 7, cx + 8, cy + 8}, 0xFFFFFF);
            fill(clip, {cx, cy, cx + 1, cy + 8}, 0xFFFFFF);
            fill(clip, {cx + 7, cy, cx + 8, cy + 8}, 0xFFFFFF);
        } else { // underscore
            fill(clip, {cx, cy + 6, cx + 8, cy + 8}, 0xFFFFFF);
        }
    }
    if (w->flags & MOS_WIN_RESIZABLE) { // grip
        for (int k = 0; k < 3; k++)
            fill(clip, {w->x + (int)w->w - 3 - k * 4, w->y + (int)w->h - 3, w->x + (int)w->w - 1 - k * 4, w->y + (int)w->h - 1}, 0x909090);
    }
}

static void draw_client(Rect clip, const Window* w) {
    Rect r = intersect(clip, client(w));
    for (int y = r.y0; y < r.y1; y++) {
        const uint32_t* src = w->surface + (size_t)(y - w->y) * w->w + (r.x0 - w->x);
        memcpy(g_back + y * g_w + r.x0, src, (size_t)(r.x1 - r.x0) * 4);
    }
}

static const char* const k_cursor[19] = {
    "X           ", "XX          ", "X.X         ", "X..X        ", "X...X       ", "X....X      ",
    "X.....X     ", "X......X    ", "X.......X   ", "X........X  ", "X.........X ", "X......XXXXX",
    "X...X..X    ", "X..XX..X    ", "X.X  X..X   ", "XX   X..X   ", "X     X..X  ", "      X..X  ",
    "       XX   "};
static Rect cursor_rect() { return {g_mx, g_my, g_mx + 12, g_my + 19}; }

static void draw_cursor(Rect clip) {
    for (int r = 0; r < 19; r++)
        for (int c = 0; c < 12; c++) {
            char ch = k_cursor[r][c];
            if (ch == ' ') continue;
            int x = g_mx + c, y = g_my + r;
            if (contains(clip, x, y)) g_back[y * g_w + x] = ch == 'X' ? 0x000000 : 0xFFFFFF;
        }
}

static void compose(Rect r) {
    fill(r, r, 0x1E2A3A); // background when no desktop window covers it
    list_for_each(n, g_windows) {
        Window* w = win_of(n);
        if (w->minimized) continue;
        Rect o = outer(w);
        if (intersect(o, r).empty()) continue;
        if (w->flags & MOS_WIN_DECORATED) draw_decoration(r, w);
        draw_client(r, w);
    }
    if (g_drag == Drag::Resize && g_drag_win) { // resize outline
        Window* w = g_drag_win;
        Rect o = {w->x, w->y, w->x + g_resize_w, w->y + g_resize_h};
        fill(r, {o.x0, o.y0, o.x1, o.y0 + 1}, 0xFFFFFF);
        fill(r, {o.x0, o.y1 - 1, o.x1, o.y1}, 0xFFFFFF);
        fill(r, {o.x0, o.y0, o.x0 + 1, o.y1}, 0xFFFFFF);
        fill(r, {o.x1 - 1, o.y0, o.x1, o.y1}, 0xFFFFFF);
    }
    draw_cursor(r);
    for (int y = r.y0; y < r.y1; y++)
        memcpy(g_fb + y * g_pitch + r.x0, g_back + y * g_w + r.x0, (size_t)(r.x1 - r.x0) * 4);
}

// ---------------------------------------------------------------- window manager input
static Window* window_at(int x, int y, Hit* hit) {
    for (ListNode* n = g_windows.head.prev; n != &g_windows.head; n = n->prev) { // top first
        Window* w = win_of(n);
        if (w->minimized) continue;
        Rect o = outer(w);
        if (!contains(o, x, y)) continue;
        Rect c = client(w);
        if ((w->flags & MOS_WIN_RESIZABLE) && x >= c.x1 - 12 && y >= c.y1 - 12 && x < o.x1 && y < o.y1) *hit = HIT_RESIZE;
        else if (contains(c, x, y)) *hit = HIT_CLIENT;
        else if (contains(button_rect(w, 0), x, y)) *hit = HIT_CLOSE;
        else if ((w->flags & MOS_WIN_RESIZABLE) && contains(button_rect(w, 1), x, y)) *hit = HIT_MAX;
        else if (contains(button_rect(w, 2), x, y)) *hit = HIT_MIN;
        else if (y < c.y0) *hit = HIT_TITLE;
        else *hit = HIT_NONE; // border
        return w;
    }
    *hit = HIT_NONE;
    return nullptr;
}

static void send_resize(Window* w, uint32_t nw, uint32_t nh) {
    mos_event e{};
    e.type = MOS_EV_RESIZE;
    e.w = nw;
    e.h = nh;
    push_event(w, e);
}

static void toggle_maximize(Window* w) {
    if (!(w->flags & MOS_WIN_RESIZABLE)) return;
    if (!w->maximized) {
        w->rx = w->x; w->ry = w->y; w->rw = w->w; w->rh = w->h;
        int panel_h = 0;
        list_for_each(n, g_windows) {
            Window* p = win_of(n);
            if ((p->flags & MOS_WIN_PANEL) && p->y > g_h / 2) panel_h = g_h - p->y;
        }
        damage(outer(w));
        w->x = BORDER;
        w->y = TITLE + BORDER;
        w->maximized = true;
        send_resize(w, g_w - 2 * BORDER, g_h - panel_h - TITLE - 2 * BORDER);
    } else {
        damage(outer(w));
        w->x = w->rx;
        w->y = w->ry;
        w->maximized = false;
        send_resize(w, w->rw, w->rh);
    }
    damage(outer(w));
}

static void minimize(Window* w) {
    w->minimized = true;
    damage(outer(w));
    if (g_focus == w) focus_top();
    notify_panels();
}

static void mouse_event_to(Window* w, uint32_t type, uint32_t buttons, int wheel) {
    mos_event e{};
    e.type = type;
    e.x = g_mx - w->x;
    e.y = g_my - w->y;
    e.button = buttons;
    e.wheel = wheel;
    e.mods = input::modifiers();
    push_event(w, e);
}

static void handle_mouse(const RawInput& in) {
    int ox = g_mx, oy = g_my;
    Rect old_cursor = cursor_rect();
    if (in.absolute) {
        g_mx = (int)((uint64_t)in.ax * g_w / 65536);
        g_my = (int)((uint64_t)in.ay * g_h / 65536);
    } else {
        g_mx += in.dx;
        g_my += in.dy;
    }
    if (g_mx < 0) g_mx = 0;
    if (g_my < 0) g_my = 0;
    if (g_mx >= g_w) g_mx = g_w - 1;
    if (g_my >= g_h) g_my = g_h - 1;
    bool moved = g_mx != ox || g_my != oy;
    if (moved) {
        damage(old_cursor);
        damage(cursor_rect());
    }
    uint32_t pressed = in.buttons & ~g_buttons, released = g_buttons & ~in.buttons;
    g_buttons = in.buttons;

    if (moved) {
        if (g_drag == Drag::Move && g_drag_win) {
            damage(outer(g_drag_win));
            g_drag_win->x = g_mx - g_drag_dx;
            g_drag_win->y = g_my - g_drag_dy;
            if (g_drag_win->y < TITLE + BORDER) g_drag_win->y = TITLE + BORDER;
            damage(outer(g_drag_win));
        } else if (g_drag == Drag::Resize && g_drag_win) {
            Window* w = g_drag_win;
            damage({w->x, w->y, w->x + g_resize_w + 1, w->y + g_resize_h + 1});
            g_resize_w = g_mx - w->x + 1;
            g_resize_h = g_my - w->y + 1;
            if (g_resize_w < 80) g_resize_w = 80;
            if (g_resize_h < 40) g_resize_h = 40;
            damage({w->x, w->y, w->x + g_resize_w + 1, w->y + g_resize_h + 1});
        } else {
            Hit hit;
            Window* w = g_capture ? g_capture : window_at(g_mx, g_my, &hit);
            if (w && (g_capture || hit == HIT_CLIENT)) mouse_event_to(w, MOS_EV_MOUSE_MOVE, g_buttons, 0);
        }
    }
    if (pressed) {
        Hit hit;
        Window* w = window_at(g_mx, g_my, &hit);
        if (w) {
            if (!(w->flags & MOS_WIN_PANEL)) {
                if (!(w->flags & MOS_WIN_DESKTOP)) raise(w);
                set_focus(w);
            }
            switch (hit) {
            case HIT_CLIENT:
                g_capture = w;
                mouse_event_to(w, MOS_EV_MOUSE_DOWN, g_buttons, 0);
                break;
            case HIT_TITLE:
                if (!w->maximized) {
                    g_drag = Drag::Move;
                    g_drag_win = w;
                    g_drag_dx = g_mx - w->x;
                    g_drag_dy = g_my - w->y;
                }
                break;
            case HIT_RESIZE:
                g_drag = Drag::Resize;
                g_drag_win = w;
                g_resize_w = (int)w->w;
                g_resize_h = (int)w->h;
                break;
            case HIT_CLOSE: {
                mos_event e{};
                e.type = MOS_EV_CLOSE;
                push_event(w, e);
                break;
            }
            case HIT_MAX: toggle_maximize(w); break;
            case HIT_MIN: minimize(w); break;
            default: break;
            }
        }
    }
    if (released) {
        if (g_drag == Drag::Resize && g_drag_win) {
            damage({g_drag_win->x, g_drag_win->y, g_drag_win->x + g_resize_w + 1, g_drag_win->y + g_resize_h + 1});
            send_resize(g_drag_win, (uint32_t)g_resize_w, (uint32_t)g_resize_h);
        }
        if (g_drag != Drag::None) {
            g_drag = Drag::None;
            g_drag_win = nullptr;
        } else if (g_capture) {
            mouse_event_to(g_capture, MOS_EV_MOUSE_UP, g_buttons, 0);
        }
        if (!g_buttons) g_capture = nullptr;
    }
    if (in.wheel) {
        Hit hit;
        Window* w = window_at(g_mx, g_my, &hit);
        if (w && hit == HIT_CLIENT) mouse_event_to(w, MOS_EV_MOUSE_WHEEL, g_buttons, in.wheel);
    }
}

static void cycle_focus() {
    // bring the bottom-most normal window to the top (Alt+Tab)
    list_for_each(n, g_windows) {
        Window* w = win_of(n);
        if (w->flags & (MOS_WIN_DESKTOP | MOS_WIN_PANEL)) continue;
        if (w == g_focus && g_windows.count > 1) continue;
        w->minimized = false;
        raise(w);
        set_focus(w);
        notify_panels();
        return;
    }
}

static void handle_key(const RawInput& in) {
    if (in.pressed && (in.mods & MOS_MOD_ALT) && in.key == MOS_KEY_TAB) { cycle_focus(); return; }
    if (in.pressed && (in.mods & MOS_MOD_ALT) && in.key == MOS_KEY_F1 + 3 && g_focus) { // Alt+F4
        mos_event e{};
        e.type = MOS_EV_CLOSE;
        push_event(g_focus, e);
        return;
    }
    if (!g_focus) return;
    mos_event e{};
    e.type = in.pressed ? MOS_EV_KEY_DOWN : MOS_EV_KEY_UP;
    e.key = in.key;
    e.ch = in.ch;
    e.mods = in.mods;
    push_event(g_focus, e);
}

// Driver callbacks (interrupt context).
static void sink_key(uint32_t key, uint32_t ch, bool pressed, uint32_t mods) {
    kern::IrqLockGuard g(g_input_lock);
    if (g_in_count == 256) return;
    RawInput& r = g_input[(g_in_head + g_in_count++) % 256];
    r = {};
    r.kind = 0;
    r.key = key;
    r.ch = ch;
    r.pressed = pressed;
    r.mods = mods;
    wake();
}

static void sink_mouse(int dx, int dy, bool absolute, uint32_t ax, uint32_t ay, uint32_t buttons, int wheel) {
    kern::IrqLockGuard g(g_input_lock);
    if (g_in_count && !wheel) { // merge consecutive motion with the same buttons
        RawInput& l = g_input[(g_in_head + g_in_count - 1) % 256];
        if (l.kind == 1 && l.buttons == buttons && !l.wheel && l.absolute == absolute) {
            l.dx += dx; l.dy += dy; l.ax = ax; l.ay = ay;
            wake();
            return;
        }
    }
    if (g_in_count == 256) return;
    RawInput& r = g_input[(g_in_head + g_in_count++) % 256];
    r = {};
    r.kind = 1;
    r.dx = dx; r.dy = dy; r.absolute = absolute; r.ax = ax; r.ay = ay; r.buttons = buttons; r.wheel = wheel;
    wake();
}

static const input::Sink g_sink = {sink_key, sink_mouse};

static void compositor_thread(void*) {
    for (;;) {
        g_wake.down();
        g_busy = true;
        __atomic_store_n(&g_wake_pending, false, __ATOMIC_RELEASE);
        g_lock.lock();
        for (;;) {
            RawInput in;
            {
                kern::IrqLockGuard g(g_input_lock);
                if (!g_in_count) break;
                in = g_input[g_in_head];
                g_in_head = (g_in_head + 1) % 256;
                g_in_count--;
            }
            if (in.kind == 0) handle_key(in);
            else handle_mouse(in);
        }
        for (int i = 0; i < g_ndamage; i++) compose(g_damage[i]);
        g_ndamage = 0;
        g_lock.unlock();
        g_busy = false;
    }
}

// ---------------------------------------------------------------- public API
bool available() { return g_back != nullptr; }

void init() {
    auto& bi = kern::g_bootinfo;
    g_windows.init();
    if (!bi.fb_addr || bi.fb_bpp != 32) {
        LOG("gui", "no 32-bpp framebuffer: window system disabled");
        return;
    }
    g_w = (int)bi.fb_width;
    g_h = (int)bi.fb_height;
    g_pitch = (int)(bi.fb_pitch / 4);
    g_fb = (uint32_t*)mm::map_mmio(bi.fb_addr, (uint64_t)bi.fb_pitch * bi.fb_height);
    g_back = (uint32_t*)mm::kmalloc((size_t)g_w * g_h * 4);
    if (!g_back) return;
    g_mx = g_w / 2;
    g_my = g_h / 2;
    sched::start(sched::create_kernel_thread("compositor", compositor_thread, nullptr, sched::PRIO_HIGH));
    LOG("gui", "window system ready (%dx%d)", g_w, g_h);
}

static void start_display() {
    if (g_started) return;
    g_started = true;
    gui::fbcon_disable();
    input::set_sink(&g_sink);
    damage({0, 0, g_w, g_h});
}

static void free_surface(proc::Process* p, Window* w) {
    for (size_t i = 0; i < w->npages; i++) {
        if (p && p->as && p->as != mm::kernel_space()) mm::unmap_page(p->as, w->user_va + i * mm::PAGE_SIZE);
        mm::unmap_page(mm::kernel_space(), (uint64_t)w->surface + i * mm::PAGE_SIZE);
        mm::free_page(w->frames[i]);
    }
    mm::kfree(w->frames);
    w->frames = nullptr;
    w->npages = 0;
}

static int alloc_surface(proc::Process* p, Window* w, uint32_t width, uint32_t height) {
    size_t pages = mm::align_up((uint64_t)width * height * 4, mm::PAGE_SIZE) / mm::PAGE_SIZE;
    uint64_t* frames = (uint64_t*)mm::kcalloc(pages, sizeof(uint64_t));
    if (!frames) return -MOS_ENOMEM;
    uint64_t kva;
    {
        kern::LockGuard g(g_va_lock);
        kva = g_surface_va;
        g_surface_va += (pages + 1) * mm::PAGE_SIZE;
    }
    uint64_t f = sched::lock();
    uint64_t uva = p->mmap_next;
    p->mmap_next += (pages + 1) * mm::PAGE_SIZE;
    sched::unlock(f);
    for (size_t i = 0; i < pages; i++) {
        frames[i] = mm::alloc_page();
        if (!frames[i]) {
            for (size_t k = 0; k < i; k++) mm::free_page(frames[k]);
            mm::kfree(frames);
            return -MOS_ENOMEM;
        }
        mm::map_page(mm::kernel_space(), kva + i * mm::PAGE_SIZE, frames[i], mm::PTE_WRITE | mm::PTE_NX);
        mm::map_page(p->as, uva + i * mm::PAGE_SIZE, frames[i], mm::PTE_WRITE | mm::PTE_USER | mm::PTE_NX | mm::PTE_SHARED);
    }
    w->surface = (uint32_t*)kva;
    w->frames = frames;
    w->npages = pages;
    w->user_va = uva;
    w->w = width;
    w->h = height;
    return 0;
}

static void fill_info(const Window* w, mos_win_info* out) {
    out->wid = w->wid;
    out->w = w->w;
    out->h = w->h;
    out->pitch = w->w * 4;
    out->pixels = (uint32_t*)w->user_va;
}

int create_window(proc::Process* p, const mos_win_params& prm, mos_win_info* out) {
    if (!available()) return -MOS_ENODEV;
    uint32_t width = prm.w, height = prm.h;
    if (prm.flags & MOS_WIN_DESKTOP) { width = g_w; height = g_h; }
    if (width == 0 || height == 0 || width > (uint32_t)g_w || height > (uint32_t)g_h) return -MOS_EINVAL;
    void* mem = mm::kcalloc(1, sizeof(Window));
    if (!mem) return -MOS_ENOMEM;
    Window* w = new (mem) Window();
    w->owner = p;
    w->pid = p->pid;
    w->flags = prm.flags;
    strlcpy(w->title, prm.title, sizeof w->title);
    int r = alloc_surface(p, w, width, height);
    if (r) { mm::kfree(w); return r; }
    for (size_t i = 0; i < (size_t)width * height; i++) w->surface[i] = 0xF0F0F0;
    sched::MutexGuard g(g_lock);
    static int cascade = 0;
    if (prm.flags & MOS_WIN_DESKTOP) {
        w->x = w->y = 0;
    } else if (prm.x < 0 || prm.y < 0) {
        w->x = 150 + (cascade % 8) * 32;
        w->y = 60 + (cascade % 8) * 28;
        cascade++;
        if (w->x + (int)width > g_w) w->x = g_w > (int)width ? (g_w - (int)width) / 2 : 0;
        if (w->y + (int)height > g_h) w->y = g_h > (int)height ? (g_h - (int)height) / 2 : TITLE + BORDER;
    } else {
        w->x = prm.x;
        w->y = prm.y;
    }
    w->minimized = prm.flags & MOS_WIN_HIDDEN;
    w->wid = g_next_wid++;
    g_windows.push_back(&w->z);
    raise(w);
    start_display();
    if (!(w->flags & (MOS_WIN_PANEL | MOS_WIN_DESKTOP)) && !w->minimized) set_focus(w);
    else notify_panels();
    fill_info(w, out);
    wake();
    return 0;
}

static void destroy_locked(proc::Process* p, Window* w) {
    damage(outer(w));
    g_windows.remove(&w->z);
    if (g_capture == w) g_capture = nullptr;
    if (g_drag_win == w) { g_drag_win = nullptr; g_drag = Drag::None; }
    bool was_focus = g_focus == w;
    if (was_focus) g_focus = nullptr;
    sched::wake_all(&w->waiters);
    sched::wake_all(&g_any_event);
    free_surface(p, w);
    if (was_focus) focus_top();
    notify_panels();
    mm::kfree(w);
    wake();
}

int destroy_window(proc::Process* p, int wid) {
    sched::MutexGuard g(g_lock);
    Window* w = find(wid);
    if (!w || w->owner != p) return -MOS_EBADF;
    destroy_locked(p, w);
    return 0;
}

void on_process_exit(proc::Process* p) {
    if (!available()) return;
    sched::MutexGuard g(g_lock);
    for (;;) {
        Window* victim = nullptr;
        list_for_each(n, g_windows) if (win_of(n)->owner == p) { victim = win_of(n); break; }
        if (!victim) break;
        destroy_locked(p, victim);
    }
}

int present(proc::Process* p, int wid, int x, int y, uint32_t w, uint32_t h) {
    sched::MutexGuard g(g_lock);
    Window* win = find(wid);
    if (!win || win->owner != p) return -MOS_EBADF;
    if (win->minimized) return 0;
    Rect r = client(win);
    if (w && h) r = intersect(r, {win->x + x, win->y + y, win->x + x + (int)w, win->y + y + (int)h});
    damage(r);
    wake();
    return 0;
}

int next_event(proc::Process* p, int wid, mos_event* ev, uint32_t timeout_ms) {
    uint64_t deadline = kern::uptime_ms() + timeout_ms;
    for (;;) {
        // Queues are modified under the scheduler lock; the window list under g_lock.
        g_lock.lock();
        Window* found = nullptr;
        if (wid >= 0) {
            Window* w = find(wid);
            if (!w || w->owner != p) { g_lock.unlock(); return -MOS_EBADF; }
            found = w;
        }
        uint64_t f = sched::lock();
        if (!found || !found->qcount) {
            found = nullptr;
            list_for_each(n, g_windows) {
                Window* w = win_of(n);
                if (w->owner == p && w->qcount && (wid < 0 || w->wid == wid)) { found = w; break; }
            }
        }
        if (found) {
            *ev = found->q[found->qhead];
            found->qhead = (found->qhead + 1) % QUEUE;
            found->qcount--;
            sched::unlock(f);
            g_lock.unlock();
            return 1;
        }
        uint64_t gen = g_event_gen;
        sched::unlock(f);
        g_lock.unlock();
        if (proc::interrupted()) return -MOS_EINTR;
        uint64_t now = kern::uptime_ms();
        if (timeout_ms && now >= deadline) return 0;
        f = sched::lock();
        if (g_event_gen == gen) sched::block_locked(&g_any_event, timeout_ms ? deadline - now : 0);
        sched::unlock(f);
    }
}

int set_title(proc::Process* p, int wid, const char* title) {
    sched::MutexGuard g(g_lock);
    Window* w = find(wid);
    if (!w || w->owner != p) return -MOS_EBADF;
    strlcpy(w->title, title, sizeof w->title);
    damage(outer(w));
    notify_panels();
    wake();
    return 0;
}

int move_resize(proc::Process* p, int wid, int x, int y, uint32_t w, uint32_t h, mos_win_info* out) {
    sched::MutexGuard g(g_lock);
    Window* win = find(wid);
    if (!win || win->owner != p) return -MOS_EBADF;
    if (w > (uint32_t)g_w || h > (uint32_t)g_h) return -MOS_EINVAL;
    damage(outer(win));
    if (x != -1 || y != -1) {
        win->x = x;
        win->y = y;
    }
    if (w && h && (w != win->w || h != win->h)) {
        Window tmp;
        int r = alloc_surface(p, &tmp, w, h);
        if (r) return r;
        // copy the overlapping part of the old content
        for (uint32_t row = 0; row < h; row++)
            for (uint32_t col = 0; col < w; col++)
                tmp.surface[row * w + col] = (row < win->h && col < win->w) ? win->surface[row * win->w + col] : 0xF0F0F0;
        free_surface(p, win);
        win->surface = tmp.surface;
        win->frames = tmp.frames;
        win->npages = tmp.npages;
        win->user_va = tmp.user_va;
        win->w = w;
        win->h = h;
    }
    damage(outer(win));
    fill_info(win, out);
    wake();
    return 0;
}

int list_windows(mos_win_entry* out, int max) {
    sched::MutexGuard g(g_lock);
    int n = 0;
    list_for_each(node, g_windows) {
        Window* w = win_of(node);
        if (n >= max) break;
        out[n].wid = w->wid;
        out[n].pid = w->pid;
        out[n].flags = w->flags;
        out[n].state = (w->minimized ? MOS_WINLIST_MINIMIZED : 0) | (w == g_focus ? MOS_WINLIST_FOCUSED : 0);
        strlcpy(out[n].title, w->title, sizeof out[n].title);
        n++;
    }
    return n;
}

int activate(int wid, int action) {
    sched::MutexGuard g(g_lock);
    Window* w = find(wid);
    if (!w) return -MOS_EBADF;
    if (action == MOS_ACT_TOGGLE) action = (w == g_focus && !w->minimized) ? MOS_ACT_MINIMIZE : MOS_ACT_RAISE;
    if (action == MOS_ACT_MINIMIZE) {
        minimize(w);
    } else {
        w->minimized = false;
        raise(w);
        set_focus(w);
        notify_panels();
    }
    wake();
    return 0;
}

void screen_info(mos_screen_info* out) {
    out->width = (uint32_t)g_w;
    out->height = (uint32_t)g_h;
    out->bpp = 32;
    out->windows = (uint32_t)g_windows.count;
}

uint32_t screen_pixel(uint32_t x, uint32_t y) {
    if (!g_fb || x >= (uint32_t)g_w || y >= (uint32_t)g_h) return 0;
    return g_fb[y * g_pitch + x] & 0xFFFFFF;
}

void wait_idle() {
    for (int i = 0; i < 500; i++) {
        bool pending;
        {
            kern::IrqLockGuard g(g_input_lock);
            pending = g_in_count > 0;
        }
        if (!pending && !g_busy && !g_wake_pending) return;
        sched::sleep_ms(2);
    }
}

} // namespace gui
