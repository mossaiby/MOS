/* libmosgui: MOS GUI client library (windows, events, 2D drawing, bitmap and TrueType text).
 * Windows live in the user-space compositor (/bin/compositor); this library speaks its
 * port protocol (mos/compositor.h) and keeps surfaces in shared memory.
 * Single-threaded: call it from one thread (other threads may draw into a window's buffer).
 * Windows are double-buffered: drawing goes to a private buffer and mgui_present /
 * mgui_present_rect copy it to the screen, so a redraw in progress is never visible.
 * Link: automatically included by moscc / mosc++. Header: <mos/mosgui.h> */
#ifndef MOS_MOSGUI_H
#define MOS_MOSGUI_H
#include <stdint.h>
#include <stddef.h>
#include <mos/gui.h>
#include <mos/compositor.h>
#ifdef __cplusplus
extern "C" {
#endif

#define MGUI_RGB(r, g, b) ((uint32_t)(((r) & 255) << 16 | ((g) & 255) << 8 | ((b) & 255)))

typedef struct {
    int wid;
    int w, h;
    uint32_t* px;               /* draw here (private back buffer; mgui_present shows it) */
    unsigned flags;
    uint32_t* surface;          /* the shared surface the compositor reads */
    uint32_t* lock;             /* its lock word (mos/compositor.h) */
} mgui_window;

typedef struct {
    uint32_t* px;
    int w, h, stride;           /* stride in pixels */
    int cx0, cy0, cx1, cy1;     /* clip rectangle (half-open) */
} mgui_canvas;

/* windows */
mgui_window* mgui_create(const char* title, int x, int y, int w, int h, unsigned flags);
void mgui_destroy(mgui_window* win);
int mgui_resize(mgui_window* win, int w, int h);           /* answer to MOS_EV_RESIZE */
int mgui_move(mgui_window* win, int x, int y);
void mgui_present(mgui_window* win);
void mgui_present_rect(mgui_window* win, int x, int y, int w, int h);
int mgui_set_title(mgui_window* win, const char* title);
/* The whole window (decoration included) blended over what is below: 255 opaque (default). */
int mgui_set_opacity(mgui_window* win, int opacity);
/* Wait for the next event of `win` (or of any window of this process if win is NULL).
 * timeout_ms 0 = forever. Returns 1 with an event, 0 on timeout, <0 on error. */
int mgui_next_event(mgui_window* win, mos_event* ev, unsigned timeout_ms);
/* Queue an event (typically MOS_EV_USER) for `win` (or for ev->wid if win is NULL) and wake a
 * thread waiting in mgui_next_event: how a worker thread tells the event loop. Every libmosgui
 * call may be made from any thread; a window's pixels are the application's to share
 * (do not draw into a window while another thread presents or resizes it). */
int mgui_post_event(mgui_window* win, const mos_event* ev);
int mgui_screen(mos_screen_info* out);
int mgui_window_list(mos_win_entry* out, int max);
int mgui_activate(int wid, int action);

/* clipboard (held by the compositor): kind is MOS_CLIP_TEXT or MOS_CLIP_FILES (mos/compositor.h).
 * get returns a malloc'd, NUL-terminated copy (an empty string when the clipboard is empty)
 * or NULL on error. */
int mgui_clipboard_set(const char* data, size_t len, int kind);
char* mgui_clipboard_get(size_t* len, int* kind);
/* paste into a one-line text field: appends the first line of the clipboard text to the
 * NUL-terminated buf (cap bytes in all), without control characters or a cut UTF-8 sequence.
 * Returns the number of bytes added, 0 when there is nothing to paste. */
int mgui_clipboard_paste_line(char* buf, size_t cap);

/* drawing */
mgui_canvas mgui_canvas_of(mgui_window* win);
mgui_canvas mgui_canvas_sub(const mgui_canvas* c, int x, int y, int w, int h); /* clipped sub-area, same origin */
void mgui_clear(mgui_canvas* c, uint32_t color);
void mgui_pixel(mgui_canvas* c, int x, int y, uint32_t color);
void mgui_fill_rect(mgui_canvas* c, int x, int y, int w, int h, uint32_t color);
void mgui_rect(mgui_canvas* c, int x, int y, int w, int h, uint32_t color);
void mgui_line(mgui_canvas* c, int x0, int y0, int x1, int y1, uint32_t color);
void mgui_circle(mgui_canvas* c, int cx, int cy, int r, uint32_t color);
void mgui_fill_circle(mgui_canvas* c, int cx, int cy, int r, uint32_t color);
void mgui_gradient(mgui_canvas* c, int x, int y, int w, int h, uint32_t top, uint32_t bottom);
void mgui_blit(mgui_canvas* c, int x, int y, const uint32_t* src, int w, int h, int src_stride);
/* Move the pixels of a rectangle by dy rows (negative = up); rows uncovered keep old content. */
void mgui_scroll(mgui_canvas* c, int x, int y, int w, int h, int dy);
/* text: 8x16 system font. Returns the width drawn. */
int mgui_text(mgui_canvas* c, int x, int y, const char* s, uint32_t color);
int mgui_text_bg(mgui_canvas* c, int x, int y, const char* s, uint32_t fg, uint32_t bg);
int mgui_char(mgui_canvas* c, int x, int y, unsigned char ch, uint32_t fg, uint32_t bg, int opaque);
#define MGUI_FONT_W 8
#define MGUI_FONT_H 16
/* TrueType text (DejaVu Sans in /usr/share/fonts). Functions accept a NULL font and then
 * fall back to the 8x16 bitmap font. Text is UTF-8; y is the top of the line box. */
typedef struct mgui_font mgui_font;
#define MGUI_FONT_SANS "/usr/share/fonts/DejaVuSans.ttf"
#define MGUI_FONT_SANS_BOLD "/usr/share/fonts/DejaVuSans-Bold.ttf"
#define MGUI_FONT_MONO "/usr/share/fonts/DejaVuSansMono.ttf"
mgui_font* mgui_font_open(const char* path, int pixel_size);  /* NULL if unavailable */
#define MGUI_UI_PX 14
mgui_font* mgui_font_ui(void);         /* DejaVu Sans, MGUI_UI_PX (shared instance) */
mgui_font* mgui_font_ui_bold(void);
int mgui_font_height(const mgui_font* f);
int mgui_font_ascent(const mgui_font* f);
int mgui_text_width(mgui_font* f, const char* utf8);
float mgui_font_kerning(mgui_font* f, uint32_t left, uint32_t right); /* pixels, < 0 = closer */
int mgui_draw_text(mgui_canvas* c, mgui_font* f, int x, int y, const char* utf8, uint32_t color); /* advance */
/* the same, blended at opacity 0..255 (for example a watermark) */
int mgui_draw_text_alpha(mgui_canvas* c, mgui_font* f, int x, int y, const char* utf8, uint32_t color, unsigned opacity);
/* icons: vector drawings scaled to `size` pixels (square), anti-aliased */
enum {
    MGUI_ICON_FOLDER, MGUI_ICON_FOLDER_OPEN, MGUI_ICON_HOME, MGUI_ICON_FILE, MGUI_ICON_TEXT, MGUI_ICON_CODE,
    MGUI_ICON_IMAGE, MGUI_ICON_ARCHIVE, MGUI_ICON_LINK, MGUI_ICON_EXEC, MGUI_ICON_TERMINAL, MGUI_ICON_EDITOR,
    MGUI_ICON_FILES, MGUI_ICON_INFO, MGUI_ICON_DEMO, MGUI_ICON_DISK, MGUI_ICON_COMPUTER, MGUI_ICON_SETTINGS,
    MGUI_ICON_TRASH, MGUI_ICON_UP, MGUI_ICON_BACK, MGUI_ICON_FORWARD, MGUI_ICON_LOGOUT, MGUI_ICON_POWER,
    MGUI_ICON_MOS, MGUI_ICON_COUNT
};
void mgui_icon(mgui_canvas* c, int x, int y, int size, int icon);
/* a rounded tile with the first letter of `name` (for programs without an icon) */
void mgui_icon_letter(mgui_canvas* c, int x, int y, int size, const char* name, uint32_t color);
int mgui_icon_by_name(const char* name);   /* "folder", "terminal", ... or a program path; -1 if none */
int mgui_icon_for_file(const char* name, int is_dir, int is_exec, int is_link);

/* image files (PNG, JPEG, BMP, PPM): pixels are 0xAARRGGBB, rows top to bottom; free() them.
 * On failure these return NULL and mgui_image_error() says why. */
uint32_t* mgui_image_load(const char* path, int* w, int* h);
uint32_t* mgui_image_decode(const void* data, size_t len, int* w, int* h);
uint32_t* mgui_image_scale(const uint32_t* src, int sw, int sh, int dw, int dh);
const char* mgui_image_error(void);
/* make `path` the user's desktop background: rewrites ~/.desktop.conf, which the desktop
 * watches. mode: fill, fit, stretch, center or tile (NULL = fill). Returns 0 or -1. */
int mgui_set_wallpaper(const char* path, const char* mode);

/* widgets */
void mgui_button(mgui_canvas* c, int x, int y, int w, int h, const char* label, int pressed);
void mgui_bevel(mgui_canvas* c, int x, int y, int w, int h, int sunken);

/* theme colours */
#define MGUI_BG       MGUI_RGB(236, 236, 240)
#define MGUI_FG       MGUI_RGB(20, 20, 24)
#define MGUI_ACCENT   MGUI_RGB(58, 114, 192)
#define MGUI_SELECT   MGUI_RGB(190, 210, 240)

#ifdef __cplusplus
}
#endif
#endif
