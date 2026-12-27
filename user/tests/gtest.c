/* GUI test client driven by kernel/gui/gui_tests.cpp: creates a green window and
 * reports the input it receives. Exit status 0 = all expected events seen. */
#include <stdio.h>
#include <string.h>
#include <mos/mos.h>
#include <mos/mosgui.h>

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

int main(int argc, char** argv) {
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
