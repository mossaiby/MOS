/* GUI test client driven by kernel/gui/gui_tests.cpp: creates a green window and
 * reports the input it receives. Exit status 0 = all expected events seen. */
#include <stdio.h>
#include <string.h>
#include <mos/mos.h>
#include <mos/mosgui.h>
#include <pthread.h>
#include <stdlib.h>

/* Two windows for the blending test: at (300,300) a 100x60 surface with per-pixel alpha, the
 * left half green at 50% (premultiplied 0x80008000), the right half fully transparent; at
 * (40,300) a decorated 100x60 green window at opacity 128. Waits to be killed. */
static int alpha_test(void) {
    mgui_window* a = mgui_create("alpha", 300, 300, 100, 60, MOS_WIN_ALPHA);
    mgui_window* o = mgui_create("opacity", 40, 300, 100, 60, MOS_WIN_DECORATED);
    if (!a || !o) return 10;
    mgui_canvas c = mgui_canvas_of(a);
    for (int y = 0; y < 60; y++)
        for (int x = 0; x < 100; x++) c.px[y * c.stride + x] = x < 50 ? 0x80008000u : 0;
    mgui_present(a);
    mgui_canvas d = mgui_canvas_of(o);
    mgui_clear(&d, 0x00FF00);
    mgui_set_opacity(o, 128);
    mgui_present(o);
    for (;;) {
        mos_event ev;
        mgui_next_event(0, &ev, 0);
    }
}

/* Background blur: at (420,380) a 120x60 window of 4-pixel black and white stripes, and over
 * it at (450,390) a fully transparent 40x40 window with MOS_WIN_BLUR, which shows the stripes
 * blurred to grey. Waits to be killed. */
static int blur_test(void) {
    mgui_window* s = mgui_create("stripes", 420, 380, 120, 60, 0);
    if (!s) return 10;
    mgui_canvas c = mgui_canvas_of(s);
    for (int y = 0; y < 60; y++)
        for (int x = 0; x < 120; x++) c.px[y * c.stride + x] = (x / 4) & 1 ? 0xFFFFFF : 0;
    mgui_present(s);
    mgui_window* g = mgui_create("glass", 450, 390, 40, 40, MOS_WIN_ALPHA | MOS_WIN_BLUR);
    if (!g) return 11;
    mgui_canvas d = mgui_canvas_of(g);
    for (int y = 0; y < 40; y++)
        for (int x = 0; x < 40; x++) d.px[y * d.stride + x] = 0;
    mgui_present(g);
    for (;;) {
        mos_event ev;
        mgui_next_event(0, &ev, 0);
    }
}

/* TrueType kerning and hinting with DejaVu Sans (also checked by the host tests). */
static int fonts_test(void) {
    mgui_font* f = mgui_font_open(MGUI_FONT_SANS, 32);
    mgui_font* s = mgui_font_open(MGUI_FONT_SANS, 21);
    if (!f || !s) { printf("fonts: FAIL cannot open %s\n", MGUI_FONT_SANS); return 1; }
    int bad = 0;
    float av = mgui_font_kerning(f, 'A', 'V'), ab = mgui_font_kerning(f, 'A', 'B');
    if (!(av < -0.5f && ab == 0)) { printf("fonts: FAIL kerning AV %d/64 AB %d/64 px\n", (int)(av * 64), (int)(ab * 64)); bad++; }
    if (mgui_text_width(f, "AV") > mgui_text_width(f, "A") + mgui_text_width(f, "V") - 1) { printf("fonts: FAIL kerning not in width\n"); bad++; }
    static uint32_t img[64 * 64];
    const char* letters[] = {"H", "O", "x", "o"};
    for (int i = 0; i < 4; i++) {
        for (int k = 0; k < 64 * 64; k++) img[k] = 0xFFFFFF;
        mgui_canvas c = {img, 64, 64, 64, 0, 0, 64, 64};
        mgui_draw_text(&c, s, 8, 8, letters[i], 0x000000);
        int top = -1;
        unsigned peak = 255;
        for (int y = 0; y < 64 && top < 0; y++)
            for (int x = 0; x < 64; x++) {
                unsigned v = img[y * 64 + x] & 0xFF;
                if (v < 250) { if (top < 0) top = y; if (v < peak) peak = v; }
            }
        int want = 8 + mgui_font_ascent(s) - (i < 2 ? 15 : 11);
        if (top != want || peak > 40) { printf("fonts: FAIL hinting %s top row %d (want %d) darkest %u\n", letters[i], top, want, peak); bad++; }
    }
    if (!bad) printf("fonts: kerning and hinting ok\n");
    return bad;
}

/* Threads: four workers share the connection with the main thread, which waits in
 * mgui_next_event on its window. Each worker makes compositor calls (screen size, window
 * list, which must contain the main window), draws TrueType text with a shared font, and
 * posts a MOS_EV_USER event per round; worker 0 also creates and destroys windows of its own.
 * The main thread checks that every event arrives in order, then paints its window blue. */
#define WORKERS 4
#define ROUNDS 25
static mgui_window* g_main;
static mgui_font* g_tfont;
static int g_bad;

static void* worker(void* arg) {
    int id = (int)(long)arg;
    static __thread uint32_t img[96 * 32];
    for (int round = 0; round < ROUNDS; round++) {
        mos_screen_info si;
        if (mgui_screen(&si) || !si.width) { __atomic_add_fetch(&g_bad, 1, __ATOMIC_RELAXED); printf("threads: worker %d screen failed\n", id); }
        mos_win_entry list[32];
        int n = mgui_window_list(list, 32), found = 0;
        for (int i = 0; i < n; i++) found |= list[i].wid == g_main->wid;
        if (!found) { __atomic_add_fetch(&g_bad, 1, __ATOMIC_RELAXED); printf("threads: worker %d list %d without the main window\n", id, n); }
        mgui_canvas c = {img, 96, 32, 96, 0, 0, 96, 32};
        mgui_clear(&c, 0xFFFFFF);
        mgui_draw_text(&c, g_tfont, 2, 2, round & 1 ? "Thread" : "\xc3\xa9t\xc3\xa9", 0);
        if (id == 0 && round % 5 == 0) {
            mgui_window* w = mgui_create("worker", 40 + round * 4, 420, 80, 40, MOS_WIN_DECORATED);
            if (!w) { __atomic_add_fetch(&g_bad, 1, __ATOMIC_RELAXED); printf("threads: worker window failed\n"); }
            else {
                mgui_canvas d = mgui_canvas_of(w);
                mgui_clear(&d, 0xCC8800);
                mgui_present(w);
                mgui_destroy(w);
            }
        }
        mos_event ev;
        memset(&ev, 0, sizeof ev);
        ev.type = MOS_EV_USER;
        ev.x = id;
        ev.y = round;
        mgui_post_event(g_main, &ev);
    }
    return 0;
}

static int threads_test(void) {
    g_main = mgui_create("threads", 620, 120, 160, 80, MOS_WIN_DECORATED);
    g_tfont = mgui_font_open(MGUI_FONT_SANS, 14);
    if (!g_main || !g_tfont) return 10;
    mgui_canvas c = mgui_canvas_of(g_main);
    mgui_clear(&c, 0x808080);
    mgui_present(g_main);
    pthread_t t[WORKERS];
    for (long i = 0; i < WORKERS; i++)
        if (pthread_create(&t[i], 0, worker, (void*)i)) return 12;
    int next[WORKERS] = {0}, got = 0;
    while (got < WORKERS * ROUNDS) {
        mos_event ev;
        int r = mgui_next_event(g_main, &ev, 20000);
        if (r <= 0) { printf("threads: FAIL waited %d (got %d events)\n", r, got); return 13; }
        if (ev.type != MOS_EV_USER) continue;
        if (ev.x < 0 || ev.x >= WORKERS || ev.y != next[ev.x]) {
            printf("threads: FAIL event %d/%d out of order\n", ev.x, ev.y);
            return 14;
        }
        next[ev.x]++;
        got++;
    }
    for (int i = 0; i < WORKERS; i++) pthread_join(t[i], 0);
    if (g_bad) return 15;
    mgui_clear(&c, 0x2050C0);
    mgui_present(g_main);
    printf("threads: %d workers, %d events, ok\n", WORKERS, got);
    mos_event ev;
    mgui_next_event(g_main, &ev, 300000);   /* stay on screen until killed */
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "threads")) return threads_test();
    if (argc > 1 && !strcmp(argv[1], "alpha")) return alpha_test();
    if (argc > 1 && !strcmp(argv[1], "fonts")) return fonts_test();
    if (argc > 1 && !strcmp(argv[1], "blur")) return blur_test();
    mgui_window* w = mgui_create("gtest", 200, 150, 200, 100, MOS_WIN_DECORATED);
    if (!w) return 10;
    mgui_canvas c = mgui_canvas_of(w);
    mgui_clear(&c, 0x00FF00);
    mgui_present(w);
    int got_click = 0, got_key = 0, got_focus = 0;
    for (;;) {
        mos_event ev;
        int r = mgui_next_event(w, &ev, 20000);
        if (r <= 0) return 11;
        switch (ev.type) {
        case MOS_EV_MOUSE_DOWN:
            printf("gtest: mouse down at %d,%d buttons %u\n", ev.x, ev.y, ev.button);
            if (ev.x == 10 && ev.y == 20 && (ev.button & MOS_BTN_LEFT)) got_click = 1;
            break;
        case MOS_EV_KEY_DOWN:
            printf("gtest: key %u ch %u\n", ev.key, ev.ch);
            if (ev.ch == 'a') got_key = 1;
            break;
        case MOS_EV_FOCUS:
            if (ev.button) got_focus = 1;
            break;
        case MOS_EV_CLOSE:
            printf("gtest: close (click %d key %d focus %d)\n", got_click, got_key, got_focus);
            mgui_destroy(w);
            return got_click && got_key && got_focus ? 0 : 12;
        }
    }
}
