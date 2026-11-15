/* MOS graphics demo: animated colour field and bouncing balls.
 * Click to add a ball, Space to pause, keys 1-3 change the background effect. */
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <mos/mos.h>
#include <mos/mosgui.h>

#define MAX_BALLS 64

typedef struct { double x, y, vx, vy; int r; uint32_t color; } ball;

static ball g_b[MAX_BALLS];
static int g_nb;
static int g_mode = 1, g_paused;

static void add_ball(double x, double y) {
    if (g_nb == MAX_BALLS) return;
    ball* b = &g_b[g_nb++];
    b->x = x;
    b->y = y;
    b->vx = (rand() % 600 - 300) / 60.0;
    b->vy = (rand() % 600 - 300) / 60.0;
    b->r = 8 + rand() % 18;
    b->color = MGUI_RGB(80 + rand() % 176, 80 + rand() % 176, 80 + rand() % 176);
}

static void background(mgui_canvas* c, int t) {
    for (int y = 0; y < c->h; y += 2) {
        for (int x = 0; x < c->w; x += 2) {
            uint32_t col;
            if (g_mode == 1) {
                int v = (int)(128 + 64 * sin(x * 0.03 + t * 0.05) + 64 * sin(y * 0.04 - t * 0.03));
                col = MGUI_RGB(v / 3, v / 2, v);
            } else if (g_mode == 2) {
                col = MGUI_RGB((x + t) & 255, (y + t * 2) & 255, ((x ^ y) + t) & 255);
            } else {
                int cx = x - c->w / 2, cy = y - c->h / 2;
                int d = (int)sqrt((double)(cx * cx + cy * cy));
                int v = (d * 4 - t * 6) & 255;
                col = MGUI_RGB(v, 255 - v, 128);
            }
            uint32_t* p = c->px + y * c->stride + x;
            p[0] = col;
            if (x + 1 < c->w) p[1] = col;
            if (y + 1 < c->h) {
                p[c->stride] = col;
                if (x + 1 < c->w) p[c->stride + 1] = col;
            }
        }
    }
}

int main(void) {
    mgui_window* win = mgui_create("Graphics Demo", -1, -1, 420, 320, MOS_WIN_DECORATED | MOS_WIN_RESIZABLE);
    if (!win) return 1;
    srand((unsigned)mos_uptime_ms());
    for (int i = 0; i < 6; i++) add_ball(win->w / 2.0, win->h / 2.0);
    int t = 0, frames = 0;
    long fps_t0 = mos_uptime_ms();
    char fps[32] = "";
    for (;;) {
        mos_event ev;
        while (mgui_next_event(win, &ev, 1) > 0) {
            if (ev.type == MOS_EV_CLOSE) { mgui_destroy(win); return 0; }
            if (ev.type == MOS_EV_RESIZE) mgui_resize(win, (int)ev.w, (int)ev.h);
            if (ev.type == MOS_EV_MOUSE_DOWN) add_ball(ev.x, ev.y);
            if (ev.type == MOS_EV_KEY_DOWN) {
                if (ev.ch == ' ') g_paused = !g_paused;
                if (ev.ch >= '1' && ev.ch <= '3') g_mode = (int)ev.ch - '0';
            }
        }
        if (g_paused) { mos_sleep_ms(30); continue; }
        mgui_canvas c = mgui_canvas_of(win);
        background(&c, t++);
        for (int i = 0; i < g_nb; i++) {
            ball* b = &g_b[i];
            b->x += b->vx;
            b->y += b->vy;
            b->vy += 0.15;
            if (b->x < b->r) { b->x = b->r; b->vx = -b->vx; }
            if (b->x > c.w - b->r) { b->x = c.w - b->r; b->vx = -b->vx; }
            if (b->y > c.h - b->r) { b->y = c.h - b->r; b->vy = -b->vy * 0.95; }
            if (b->y < b->r) { b->y = b->r; b->vy = -b->vy; }
            mgui_fill_circle(&c, (int)b->x, (int)b->y, b->r, b->color);
            mgui_circle(&c, (int)b->x, (int)b->y, b->r, 0x000000);
        }
        frames++;
        long now = mos_uptime_ms();
        if (now - fps_t0 >= 1000) {
            snprintf(fps, sizeof fps, "%d fps, %d balls", frames, g_nb);
            frames = 0;
            fps_t0 = now;
        }
        mgui_text_bg(&c, 6, 6, fps, 0xFFFFFF, 0x000000);
        mgui_present(win);
        mos_sleep_ms(16);
    }
}
