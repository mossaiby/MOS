/* libmosgui implementation. */
#include <mos/mosgui.h>
#include <stdlib.h>
#include <string.h>
#include <mos/usys.h>
#include <mos/syscall.h>

static uint8_t g_font[4096];
static int g_font_loaded;

static const uint8_t* font(void) {
    if (!g_font_loaded) {
        mos_syscall2(SYS_GET_FONT, g_font, sizeof g_font);
        g_font_loaded = 1;
    }
    return g_font;
}

mgui_window* mgui_create(const char* title, int x, int y, int w, int h, unsigned flags) {
    mos_win_params p;
    memset(&p, 0, sizeof p);
    p.x = x;
    p.y = y;
    p.w = (uint32_t)w;
    p.h = (uint32_t)h;
    p.flags = flags;
    strncpy(p.title, title ? title : "", sizeof p.title - 1);
    mos_win_info info;
    long r = mos_syscall2(SYS_WIN_CREATE, &p, &info);
    if (r < 0) return 0;
    mgui_window* win = (mgui_window*)malloc(sizeof *win);
    win->wid = info.wid;
    win->w = (int)info.w;
    win->h = (int)info.h;
    win->px = info.pixels;
    win->flags = flags;
    return win;
}

void mgui_destroy(mgui_window* win) {
    if (!win) return;
    mos_syscall1(SYS_WIN_DESTROY, win->wid);
    free(win);
}

int mgui_resize(mgui_window* win, int w, int h) {
    mos_win_info info;
    long r = mos_syscall6(SYS_WIN_MOVE, win->wid, -1, -1, w, h, (long)&info);
    if (r < 0) return (int)r;
    win->w = (int)info.w;
    win->h = (int)info.h;
    win->px = info.pixels;
    return 0;
}

int mgui_move(mgui_window* win, int x, int y) {
    mos_win_info info;
    return (int)mos_syscall6(SYS_WIN_MOVE, win->wid, x, y, 0, 0, (long)&info);
}

void mgui_present(mgui_window* win) { mos_syscall5(SYS_WIN_PRESENT, win->wid, 0, 0, 0, 0); }
void mgui_present_rect(mgui_window* win, int x, int y, int w, int h) { mos_syscall5(SYS_WIN_PRESENT, win->wid, x, y, w, h); }
int mgui_set_title(mgui_window* win, const char* t) { return (int)mos_syscall2(SYS_WIN_SET_TITLE, win->wid, t); }
int mgui_next_event(mgui_window* win, mos_event* ev, unsigned timeout_ms) {
    return (int)mos_syscall3(SYS_WIN_EVENT, win ? win->wid : -1, ev, timeout_ms);
}
int mgui_screen(mos_screen_info* out) { return (int)mos_syscall1(SYS_SCREEN_INFO, out); }
int mgui_window_list(mos_win_entry* out, int max) { return (int)mos_syscall2(SYS_WIN_LIST, out, max); }
int mgui_activate(int wid, int action) { return (int)mos_syscall2(SYS_WIN_ACTIVATE, wid, action); }

/* ---------------------------------------------------------------- drawing */
mgui_canvas mgui_canvas_of(mgui_window* win) {
    mgui_canvas c = {win->px, win->w, win->h, win->w, 0, 0, win->w, win->h};
    return c;
}

mgui_canvas mgui_canvas_sub(const mgui_canvas* c, int x, int y, int w, int h) {
    mgui_canvas s = *c;
    if (x > s.cx0) s.cx0 = x;
    if (y > s.cy0) s.cy0 = y;
    if (x + w < s.cx1) s.cx1 = x + w;
    if (y + h < s.cy1) s.cy1 = y + h;
    return s;
}

void mgui_pixel(mgui_canvas* c, int x, int y, uint32_t color) {
    if (x >= c->cx0 && x < c->cx1 && y >= c->cy0 && y < c->cy1) c->px[y * c->stride + x] = color;
}

void mgui_fill_rect(mgui_canvas* c, int x, int y, int w, int h, uint32_t color) {
    int x0 = x < c->cx0 ? c->cx0 : x, y0 = y < c->cy0 ? c->cy0 : y;
    int x1 = x + w > c->cx1 ? c->cx1 : x + w, y1 = y + h > c->cy1 ? c->cy1 : y + h;
    for (int yy = y0; yy < y1; yy++) {
        uint32_t* p = c->px + yy * c->stride;
        for (int xx = x0; xx < x1; xx++) p[xx] = color;
    }
}

void mgui_clear(mgui_canvas* c, uint32_t color) { mgui_fill_rect(c, 0, 0, c->w, c->h, color); }

void mgui_rect(mgui_canvas* c, int x, int y, int w, int h, uint32_t color) {
    mgui_fill_rect(c, x, y, w, 1, color);
    mgui_fill_rect(c, x, y + h - 1, w, 1, color);
    mgui_fill_rect(c, x, y, 1, h, color);
    mgui_fill_rect(c, x + w - 1, y, 1, h, color);
}

void mgui_line(mgui_canvas* c, int x0, int y0, int x1, int y1, uint32_t color) {
    int dx = x1 > x0 ? x1 - x0 : x0 - x1, sx = x0 < x1 ? 1 : -1;
    int dy = y1 > y0 ? y0 - y1 : y1 - y0, sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        mgui_pixel(c, x0, y0, color);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

void mgui_circle(mgui_canvas* c, int cx, int cy, int r, uint32_t color) {
    int x = r, y = 0, err = 1 - r;
    while (x >= y) {
        mgui_pixel(c, cx + x, cy + y, color); mgui_pixel(c, cx - x, cy + y, color);
        mgui_pixel(c, cx + x, cy - y, color); mgui_pixel(c, cx - x, cy - y, color);
        mgui_pixel(c, cx + y, cy + x, color); mgui_pixel(c, cx - y, cy + x, color);
        mgui_pixel(c, cx + y, cy - x, color); mgui_pixel(c, cx - y, cy - x, color);
        y++;
        if (err < 0) err += 2 * y + 1;
        else { x--; err += 2 * (y - x) + 1; }
    }
}

void mgui_fill_circle(mgui_canvas* c, int cx, int cy, int r, uint32_t color) {
    for (int y = -r; y <= r; y++) {
        int w = 0;
        while ((w + 1) * (w + 1) + y * y <= r * r) w++;
        mgui_fill_rect(c, cx - w, cy + y, 2 * w + 1, 1, color);
    }
}

void mgui_gradient(mgui_canvas* c, int x, int y, int w, int h, uint32_t top, uint32_t bottom) {
    for (int i = 0; i < h; i++) {
        int t = h > 1 ? i * 256 / (h - 1) : 0;
        uint32_t r = (((top >> 16) & 255) * (256 - t) + ((bottom >> 16) & 255) * t) >> 8;
        uint32_t g = (((top >> 8) & 255) * (256 - t) + ((bottom >> 8) & 255) * t) >> 8;
        uint32_t b = ((top & 255) * (256 - t) + (bottom & 255) * t) >> 8;
        mgui_fill_rect(c, x, y + i, w, 1, MGUI_RGB(r, g, b));
    }
}

void mgui_blit(mgui_canvas* c, int x, int y, const uint32_t* src, int w, int h, int stride) {
    for (int row = 0; row < h; row++) {
        int yy = y + row;
        if (yy < c->cy0 || yy >= c->cy1) continue;
        for (int col = 0; col < w; col++) {
            int xx = x + col;
            if (xx >= c->cx0 && xx < c->cx1) c->px[yy * c->stride + xx] = src[row * stride + col];
        }
    }
}

int mgui_char(mgui_canvas* c, int x, int y, unsigned char ch, uint32_t fg, uint32_t bg, int opaque) {
    const uint8_t* g = font() + ch * 16;
    for (int row = 0; row < 16; row++) {
        int yy = y + row;
        if (yy < c->cy0 || yy >= c->cy1) continue;
        uint8_t bits = g[row];
        uint32_t* p = c->px + yy * c->stride;
        for (int col = 0; col < 8; col++) {
            int xx = x + col;
            if (xx < c->cx0 || xx >= c->cx1) continue;
            if (bits & (0x80 >> col)) p[xx] = fg;
            else if (opaque) p[xx] = bg;
        }
    }
    return 8;
}

int mgui_text(mgui_canvas* c, int x, int y, const char* s, uint32_t color) {
    int x0 = x;
    for (; *s; s++) x += mgui_char(c, x, y, (unsigned char)*s, color, 0, 0);
    return x - x0;
}

int mgui_text_bg(mgui_canvas* c, int x, int y, const char* s, uint32_t fg, uint32_t bg) {
    int x0 = x;
    for (; *s; s++) x += mgui_char(c, x, y, (unsigned char)*s, fg, bg, 1);
    return x - x0;
}

void mgui_bevel(mgui_canvas* c, int x, int y, int w, int h, int sunken) {
    uint32_t hi = sunken ? MGUI_RGB(120, 120, 128) : MGUI_RGB(255, 255, 255);
    uint32_t lo = sunken ? MGUI_RGB(255, 255, 255) : MGUI_RGB(120, 120, 128);
    mgui_fill_rect(c, x, y, w, 1, hi);
    mgui_fill_rect(c, x, y, 1, h, hi);
    mgui_fill_rect(c, x, y + h - 1, w, 1, lo);
    mgui_fill_rect(c, x + w - 1, y, 1, h, lo);
}

void mgui_button(mgui_canvas* c, int x, int y, int w, int h, const char* label, int pressed) {
    mgui_fill_rect(c, x, y, w, h, pressed ? MGUI_RGB(200, 204, 212) : MGUI_RGB(222, 224, 230));
    mgui_bevel(c, x, y, w, h, pressed);
    int tw = (int)strlen(label) * 8;
    mgui_text(c, x + (w - tw) / 2 + pressed, y + (h - 16) / 2 + pressed, label, MGUI_FG);
}
