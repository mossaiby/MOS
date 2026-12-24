/* libmosgui implementation: client side of the compositor protocol (mos/compositor.h),
 * 2D drawing, bitmap and TrueType text (ttf.c). */
#include <mos/mosgui.h>
#include <mos/compositor.h>
#include <mos/mos.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <errno.h>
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

/* ---------------------------------------------------------------- connection */
static int g_server = -1, g_server_pid, g_port = -1;
static uint32_t g_seq;
static mos_screen_info g_screen;

#define LOCALQ 256
static mos_event g_q[LOCALQ];
static int g_qhead, g_qcount;

static void enqueue(const mos_event* e) {
    if (g_qcount && e->type == MOS_EV_MOUSE_MOVE) { /* coalesce motion of the same window */
        mos_event* last = &g_q[(g_qhead + g_qcount - 1) % LOCALQ];
        if (last->type == MOS_EV_MOUSE_MOVE && last->wid == e->wid) { *last = *e; return; }
    }
    if (g_qcount == LOCALQ) { g_qhead = (g_qhead + 1) % LOCALQ; g_qcount--; }
    g_q[(g_qhead + g_qcount++) % LOCALQ] = *e;
}

static int send_msg(mos_cmsg* m) {
    for (int tries = 0; tries < 2000; tries++) {
        if (mos_port_send(g_server, m, sizeof *m) == 0) return 0;
        if (errno != EAGAIN) return -1;
        mos_sleep_ms(1); /* the compositor's queue is full: let it catch up */
    }
    return -1;
}

/* Receive until a reply of `type` with `seq` arrives; events are queued locally. */
static int wait_reply(uint32_t type, uint32_t seq, mos_smsg* out, unsigned timeout_ms) {
    uint64_t deadline = mos_uptime_ms() + timeout_ms;
    for (;;) {
        uint64_t now = mos_uptime_ms();
        if (now >= deadline) return -1;
        mos_port_msg_info info;
        int n = mos_port_recv(g_port, out, sizeof *out, (unsigned)(deadline - now), &info);
        if (n < 0) {
            if (errno == ETIMEDOUT) return -1;
            if (errno == EINTR) continue;
            return -1;
        }
        if (info.sender_pid != g_server_pid && g_server_pid) continue;
        if (out->type == SMSG_EVENT) { enqueue(&out->event); continue; }
        if (out->type == type && (type == SMSG_WELCOME || out->seq == seq)) return 0;
    }
}

static int connect_server(void) {
    if (g_server >= 0) return 0;
    for (int i = 0; i < 200 && g_server < 0; i++) { /* the compositor may still be starting */
        g_server = mos_port_lookup(MOS_COMPOSITOR_PORT);
        if (g_server < 0) mos_sleep_ms(25);
    }
    if (g_server < 0) return -1;
    if (g_port < 0) g_port = mos_port_create(0, 64 * 1024);
    if (g_port < 0) return -1;
    mos_cmsg m;
    memset(&m, 0, sizeof m);
    m.type = CMSG_HELLO;
    m.port = g_port;
    if (send_msg(&m)) return -1;
    mos_smsg r;
    mos_port_msg_info info;
    for (;;) { /* the first reply also tells us the compositor's pid */
        int n = mos_port_recv(g_port, &r, sizeof r, 5000, &info);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { g_server = -1; return -1; }
        if (r.type == SMSG_WELCOME) break;
    }
    g_server_pid = info.sender_pid;
    g_screen.width = (uint32_t)r.w;
    g_screen.height = (uint32_t)r.h;
    g_screen.bpp = 32;
    return 0;
}

/* ---------------------------------------------------------------- clipboard */
int mgui_clipboard_set(const char* data, size_t len, int kind) {
    if (connect_server()) return -1;
    if (len > MOS_CLIP_MAX) { errno = E2BIG; return -1; }
    int shm = -1;
    char* p = 0;
    if (len) {
        shm = mos_shm_create(len);
        p = shm < 0 ? 0 : (char*)mos_shm_map(shm, 0);
        if (!p || mos_shm_grant(shm, g_server_pid)) {
            if (p) mos_shm_unmap(p);
            if (shm >= 0) mos_shm_release(shm);
            return -1;
        }
        memcpy(p, data, len);
    }
    mos_cmsg m;
    memset(&m, 0, sizeof m);
    m.type = CMSG_CLIP_SET;
    m.seq = ++g_seq;
    m.shm = shm;
    m.w = (uint32_t)len;
    m.action = kind;
    mos_smsg r;
    int rc = send_msg(&m) || wait_reply(SMSG_CLIP, m.seq, &r, 5000) || r.result < 0 ? -1 : 0;
    if (p) mos_shm_unmap(p);
    if (shm >= 0) mos_shm_release(shm);
    return rc;
}

char* mgui_clipboard_get(size_t* len, int* kind) {
    if (len) *len = 0;
    if (connect_server()) return 0;
    mos_cmsg m;
    memset(&m, 0, sizeof m);
    m.type = CMSG_CLIP_GET;
    m.seq = ++g_seq;
    mos_smsg r;
    if (send_msg(&m) || wait_reply(SMSG_CLIP, m.seq, &r, 5000) || r.result < 0) return 0;
    if (kind) *kind = r.x;
    char* out = malloc(r.w + 1);
    if (!out) return 0;
    if (r.w) {
        mos_map_info info;
        const char* src = (const char*)mos_shm_map(r.result, &info);
        if (!src || info.size < r.w) {
            if (src) mos_shm_unmap((void*)src);
            free(out);
            return 0;
        }
        memcpy(out, src, r.w);
        mos_shm_unmap((void*)src);
    }
    out[r.w] = 0;
    if (len) *len = r.w;
    return out;
}

/* A surface: shared memory granted to the compositor. */
static uint32_t* new_surface(int w, int h, int* shm_out) {
    int shm = mos_shm_create((unsigned long)w * h * 4);
    if (shm < 0) return 0;
    uint32_t* px = (uint32_t*)mos_shm_map(shm, 0);
    if (!px || mos_shm_grant(shm, g_server_pid)) {
        if (px) mos_shm_unmap(px);
        mos_shm_release(shm);
        return 0;
    }
    *shm_out = shm;
    return px;
}

static void drop_surface(uint32_t* px, int shm) {
    if (px) mos_shm_unmap(px);
    if (shm >= 0) mos_shm_release(shm);
}

mgui_window* mgui_create(const char* title, int x, int y, int w, int h, unsigned flags) {
    if (connect_server()) return 0;
    if (flags & MOS_WIN_DESKTOP) { w = (int)g_screen.width; h = (int)g_screen.height; }
    if (w <= 0 || h <= 0 || w > (int)g_screen.width || h > (int)g_screen.height) return 0;
    int shm;
    uint32_t* px = new_surface(w, h, &shm);
    if (!px) return 0;
    for (long i = 0; i < (long)w * h; i++) px[i] = 0xF0F0F0;
    mos_cmsg m;
    memset(&m, 0, sizeof m);
    m.type = CMSG_CREATE;
    m.seq = ++g_seq;
    m.shm = shm;
    m.w = (uint32_t)w;
    m.h = (uint32_t)h;
    m.params.x = x;
    m.params.y = y;
    m.params.w = (uint32_t)w;
    m.params.h = (uint32_t)h;
    m.params.flags = flags;
    strncpy(m.params.title, title ? title : "", sizeof m.params.title - 1);
    mos_smsg r;
    if (send_msg(&m) || wait_reply(SMSG_CREATED, m.seq, &r, 5000) || r.result < 0) {
        drop_surface(px, shm);
        return 0;
    }
    mos_shm_release(shm); /* the two mappings keep it alive */
    mgui_window* win = (mgui_window*)calloc(1, sizeof *win);
    win->wid = r.result;
    win->w = w;
    win->h = h;
    win->px = px;
    win->flags = flags;
    return win;
}

void mgui_destroy(mgui_window* win) {
    if (!win) return;
    mos_cmsg m;
    memset(&m, 0, sizeof m);
    m.type = CMSG_DESTROY;
    m.wid = win->wid;
    send_msg(&m);
    mos_shm_unmap(win->px);
    /* drop queued events of this window */
    int n = g_qcount;
    for (int i = 0; i < n; i++) {
        mos_event e = g_q[g_qhead];
        g_qhead = (g_qhead + 1) % LOCALQ;
        g_qcount--;
        if (e.wid != win->wid) enqueue(&e);
    }
    free(win);
}

int mgui_resize(mgui_window* win, int w, int h) {
    if (w <= 0 || h <= 0 || w > (int)g_screen.width || h > (int)g_screen.height) return -MOS_EINVAL;
    int shm;
    uint32_t* px = new_surface(w, h, &shm);
    if (!px) return -MOS_ENOMEM;
    for (int y = 0; y < h; y++) /* keep the overlapping part of the old content */
        for (int x = 0; x < w; x++) px[y * w + x] = (y < win->h && x < win->w) ? win->px[y * win->w + x] : 0xF0F0F0;
    mos_cmsg m;
    memset(&m, 0, sizeof m);
    m.type = CMSG_ATTACH;
    m.seq = ++g_seq;
    m.wid = win->wid;
    m.shm = shm;
    m.w = (uint32_t)w;
    m.h = (uint32_t)h;
    mos_smsg r;
    if (send_msg(&m) || wait_reply(SMSG_ATTACHED, m.seq, &r, 5000) || r.result < 0) {
        drop_surface(px, shm);
        return -MOS_EIO;
    }
    mos_shm_release(shm);
    mos_shm_unmap(win->px); /* the compositor already switched to the new surface */
    win->px = px;
    win->w = w;
    win->h = h;
    return 0;
}

static void simple(uint32_t type, int wid, int x, int y, int w, int h) {
    mos_cmsg m;
    memset(&m, 0, sizeof m);
    m.type = type;
    m.wid = wid;
    m.x = x;
    m.y = y;
    m.w = (uint32_t)w;
    m.h = (uint32_t)h;
    m.action = x;
    send_msg(&m);
}

int mgui_move(mgui_window* win, int x, int y) { simple(CMSG_MOVE, win->wid, x, y, 0, 0); return 0; }
void mgui_present(mgui_window* win) { simple(CMSG_PRESENT, win->wid, 0, 0, 0, 0); }
void mgui_present_rect(mgui_window* win, int x, int y, int w, int h) { simple(CMSG_PRESENT, win->wid, x, y, w, h); }
int mgui_activate(int wid, int action) {
    if (connect_server()) return -1;
    simple(CMSG_ACTIVATE, wid, action, 0, 0, 0);
    return 0;
}

int mgui_set_title(mgui_window* win, const char* t) {
    mos_cmsg m;
    memset(&m, 0, sizeof m);
    m.type = CMSG_TITLE;
    m.wid = win->wid;
    strncpy(m.title, t ? t : "", sizeof m.title - 1);
    return send_msg(&m);
}

int mgui_next_event(mgui_window* win, mos_event* ev, unsigned timeout_ms) {
    if (connect_server()) return -1;
    for (int i = 0; i < g_qcount; i++) { /* already received? */
        int k = (g_qhead + i) % LOCALQ;
        if (win && g_q[k].wid != win->wid) continue;
        *ev = g_q[k];
        for (int j = i; j > 0; j--) g_q[(g_qhead + j) % LOCALQ] = g_q[(g_qhead + j - 1) % LOCALQ];
        g_qhead = (g_qhead + 1) % LOCALQ;
        g_qcount--;
        return 1;
    }
    uint64_t deadline = mos_uptime_ms() + timeout_ms;
    for (;;) {
        unsigned wait = 0;
        if (timeout_ms) {
            uint64_t now = mos_uptime_ms();
            if (now >= deadline) return 0;
            wait = (unsigned)(deadline - now);
        }
        mos_smsg r;
        mos_port_msg_info info;
        int n = mos_port_recv(g_port, &r, sizeof r, wait, &info);
        if (n < 0) {
            if (errno == ETIMEDOUT) return 0;
            return errno == EINTR ? -MOS_EINTR : -1;
        }
        if (r.type != SMSG_EVENT) continue;
        if (win && r.event.wid != win->wid) { enqueue(&r.event); continue; }
        *ev = r.event;
        return 1;
    }
}

int mgui_screen(mos_screen_info* out) {
    if (connect_server()) return (int)mos_syscall1(SYS_SCREEN_INFO, out); /* no compositor: raw size */
    mos_cmsg m;
    memset(&m, 0, sizeof m);
    m.type = CMSG_SCREEN;
    m.seq = ++g_seq;
    mos_smsg r;
    if (send_msg(&m) || wait_reply(SMSG_SCREEN, m.seq, &r, 5000)) return -1;
    *out = r.screen;
    return 0;
}

int mgui_window_list(mos_win_entry* out, int max) {
    if (connect_server()) return -1;
    mos_cmsg m;
    memset(&m, 0, sizeof m);
    m.type = CMSG_LIST;
    m.seq = ++g_seq;
    if (send_msg(&m)) return -1;
    int n = 0;
    for (;;) {
        mos_smsg r;
        if (wait_reply(SMSG_LIST, m.seq, &r, 5000)) return n ? n : -1;
        for (uint32_t i = 0; i < r.count && n < max; i++) out[n++] = r.entries[i];
        if (!r.more) return n;
    }
}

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
    mgui_font* f = mgui_font_ui();
    int tw = mgui_text_width(f, label), th = mgui_font_height(f);
    mgui_draw_text(c, f, x + (w - tw) / 2 + pressed, y + (h - th) / 2 + pressed, label, MGUI_FG);
}
