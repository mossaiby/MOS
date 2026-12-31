/* MOS window system types (applications <-> /bin/compositor, see mos/compositor.h).
 *
 * Every window owns a 32-bit XRGB surface in shared memory, mapped into the owning
 * process and the compositor. Applications draw into it and present a rectangle; the
 * compositor copies it to the screen together with the window decoration. Input
 * arrives as mos_event messages on the application's port. Use libmosgui. */
#ifndef MOS_GUI_H
#define MOS_GUI_H
#include <stdint.h>

/* window flags */
#define MOS_WIN_DECORATED  0x01  /* title bar, border and buttons drawn by the window manager */
#define MOS_WIN_RESIZABLE  0x02
#define MOS_WIN_DESKTOP    0x04  /* full-screen background, always at the bottom */
#define MOS_WIN_PANEL      0x08  /* always on top, never focused by Alt+Tab (task bar) */
#define MOS_WIN_HIDDEN     0x10  /* create minimised */
#define MOS_WIN_ALPHA      0x20  /* the surface has per-pixel alpha: premultiplied ARGB (0xAARRGGBB,
                                    each colour already multiplied by alpha); else alpha is ignored */
#define MOS_WIN_BLUR       0x40  /* blur what shows through the window (with MOS_WIN_ALPHA or an
                                    opacity below 255): frosted glass */
#define MOS_WIN_NOMINIMIZE 0x80  /* no minimise button, and never minimised (the login box) */

/* geometry of the decoration (for apps that want to compute outer sizes) */
#define MOS_WIN_TITLE_H 24
#define MOS_WIN_BORDER  2

typedef struct {
    int32_t x, y;            /* client area position; -1 = let the WM choose */
    uint32_t w, h;           /* client area size */
    uint32_t flags;
    char title[64];
} mos_win_params;

typedef struct {
    int32_t wid;
    uint32_t w, h;
    uint32_t pitch;          /* bytes per surface row */
    uint32_t* pixels;        /* surface mapped in the caller's address space */
} mos_win_info;

typedef struct {
    uint32_t width, height;
    uint32_t bpp;
    uint32_t windows;
    uint32_t nscreens;           /* monitors the desktop spans; 0 (old servers) means one */
    struct { int32_t x, y; uint32_t w, h; } screens[4];   /* each monitor's part of the desktop */
} mos_screen_info;

/* events */
#define MOS_EV_NONE        0
#define MOS_EV_KEY_DOWN    1
#define MOS_EV_KEY_UP      2
#define MOS_EV_MOUSE_MOVE  3
#define MOS_EV_MOUSE_DOWN  4
#define MOS_EV_MOUSE_UP    5
#define MOS_EV_MOUSE_WHEEL 6
#define MOS_EV_RESIZE      7   /* w,h = new client size requested by the WM: call mos_win_resize */
#define MOS_EV_CLOSE       8   /* close button pressed */
#define MOS_EV_FOCUS       9   /* button = 1 gained, 0 lost */
#define MOS_EV_WINLIST     10  /* window list changed (sent to panels) */
#define MOS_EV_USER        11  /* queued by the application itself (mgui_post_event) */

/* mouse buttons */
#define MOS_BTN_LEFT   1
#define MOS_BTN_RIGHT  2
#define MOS_BTN_MIDDLE 4

/* modifier bits */
#define MOS_MOD_SHIFT 1
#define MOS_MOD_CTRL  2
#define MOS_MOD_ALT   4

/* key codes: printable keys use their ASCII value; others below */
#define MOS_KEY_ESC       27
#define MOS_KEY_BACKSPACE 8
#define MOS_KEY_TAB       9
#define MOS_KEY_ENTER     10
#define MOS_KEY_UP        0x100
#define MOS_KEY_DOWN      0x101
#define MOS_KEY_LEFT      0x102
#define MOS_KEY_RIGHT     0x103
#define MOS_KEY_HOME      0x104
#define MOS_KEY_END       0x105
#define MOS_KEY_PGUP      0x106
#define MOS_KEY_PGDN      0x107
#define MOS_KEY_INSERT    0x108
#define MOS_KEY_DELETE    0x109
#define MOS_KEY_F1        0x110 /* F1..F12 = 0x110..0x11B */
#define MOS_KEY_SHIFT     0x120
#define MOS_KEY_CTRL      0x121
#define MOS_KEY_ALT       0x122
#define MOS_KEY_CAPS      0x123

typedef struct {
    uint32_t type;
    int32_t wid;
    int32_t x, y;            /* mouse position relative to the client area */
    uint32_t key;            /* MOS_KEY_* / ASCII */
    uint32_t ch;             /* translated character (0 if none) */
    uint32_t button;         /* buttons held (mouse) / wheel delta sign (wheel) / focus flag */
    uint32_t mods;
    uint32_t w, h;           /* MOS_EV_RESIZE */
    int32_t wheel;
} mos_event;

/* window list entry (CMSG_LIST) */
typedef struct {
    int32_t wid;
    int32_t pid;
    uint32_t flags;
    uint32_t state;          /* bit0 minimised, bit1 focused */
    char title[64];
} mos_win_entry;

#define MOS_WINLIST_MINIMIZED 1
#define MOS_WINLIST_FOCUSED   2

/* CMSG_ACTIVATE actions */
#define MOS_ACT_RAISE    0
#define MOS_ACT_MINIMIZE 1
#define MOS_ACT_TOGGLE   2   /* raise if hidden or not focused, minimise if focused */

#endif
