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

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "alpha")) return alpha_test();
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
