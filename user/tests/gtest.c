/* GUI test client driven by kernel/gui/gui_tests.cpp: creates a green window and
 * reports the input it receives. Exit status 0 = all expected events seen. */
#include <stdio.h>
#include <mos/mos.h>
#include <mos/mosgui.h>

int main(void) {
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
