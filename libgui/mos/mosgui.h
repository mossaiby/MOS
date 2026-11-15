/* libmosgui: MOS GUI client library (windows, events, 2D drawing, bitmap and TrueType text).
 * Windows live in the user-space compositor (/bin/compositor); this library speaks its
 * port protocol (mos/compositor.h) and keeps surfaces in shared memory.
 * Single-threaded: call it from one thread (other threads may draw into surfaces).
 * Link: automatically included by moscc / mosc++. Header: <mos/mosgui.h> */
#ifndef MOS_MOSGUI_H
#define MOS_MOSGUI_H
#include <stdint.h>
#include <mos/gui.h>
#ifdef __cplusplus
extern "C" {
#endif

#define MGUI_RGB(r, g, b) ((uint32_t)(((r) & 255) << 16 | ((g) & 255) << 8 | ((b) & 255)))

typedef struct {
    int wid;
    int w, h;
    uint32_t* px;
    unsigned flags;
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
/* Wait for the next event of `win` (or of any window of this process if win is NULL).
 * timeout_ms 0 = forever. Returns 1 with an event, 0 on timeout, <0 on error. */
int mgui_next_event(mgui_window* win, mos_event* ev, unsigned timeout_ms);
int mgui_screen(mos_screen_info* out);
int mgui_window_list(mos_win_entry* out, int max);
int mgui_activate(int wid, int action);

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
int mgui_draw_text(mgui_canvas* c, mgui_font* f, int x, int y, const char* utf8, uint32_t color); /* advance */
/* the same, blended at opacity 0..255 (for example a watermark) */
int mgui_draw_text_alpha(mgui_canvas* c, mgui_font* f, int x, int y, const char* utf8, uint32_t color, unsigned opacity);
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
