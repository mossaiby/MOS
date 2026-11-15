// Window-system integration test: a real user process (/bin/gtest) opens a window;
// the test checks the composited framebuffer and injects input through the same path
// the PS/2 and USB drivers use.
#include "core/ktest.h"
#include "gui/gui.h"
#include "drivers/input.h"
#include "proc/process.h"
#include "sched/sched.h"
#include "core/kernel.h"
#include "mos_common.h"

static int g_sw, g_sh;

static void mouse_to(int x, int y, uint32_t buttons) {
    // absolute coordinates on a 0..65535 scale, rounded up so they hit the exact pixel
    uint32_t ax = (uint32_t)(((uint64_t)x * 65536 + g_sw - 1) / g_sw);
    uint32_t ay = (uint32_t)(((uint64_t)y * 65536 + g_sh - 1) / g_sh);
    input::mouse_absolute(ax, ay, 65535, buttons, 0);
    gui::wait_idle();
}

static void click(int x, int y) {
    mouse_to(x, y, 0);
    mouse_to(x, y, MOS_BTN_LEFT);
    mouse_to(x, y, 0);
}

KTEST("late", gui_window_input_and_compositing) {
    if (!gui::available()) {
        kern::kprintf("  no framebuffer: skipped\n");
        return true;
    }
    mos_screen_info si;
    gui::screen_info(&si);
    g_sw = (int)si.width;
    g_sh = (int)si.height;
    const char* argv[] = {"gtest", nullptr};
    proc::SpawnArgs a{};
    a.argv = argv;
    int pid = proc::spawn_path("/bin/gtest", a);
    KEXPECT(pid > 0);
    bool up = false;
    for (int i = 0; i < 500 && !up; i++) {
        mos_win_entry e[16];
        int n = gui::list_windows(e, 16);
        for (int k = 0; k < n; k++) if (!strcmp(e[k].title, "gtest") && e[k].pid == pid) up = true;
        if (!up) sched::sleep_ms(10);
    }
    KEXPECT(up);
    sched::sleep_ms(50);
    gui::wait_idle();
    // window content composited at its client position (200,150)
    KEXPECT(gui::screen_pixel(300, 200) == 0x00FF00);
    click(210, 170);                       // client (10,20)
    input::key('a', 'a', true);
    input::key('a', 'a', false);
    gui::wait_idle();
    // drag the title bar by (+100,+100)
    mouse_to(250, 140, 0);
    mouse_to(250, 140, MOS_BTN_LEFT);
    mouse_to(300, 190, MOS_BTN_LEFT);
    mouse_to(350, 240, MOS_BTN_LEFT);
    mouse_to(350, 240, 0);
    sched::sleep_ms(20);
    gui::wait_idle();
    KEXPECT(gui::screen_pixel(400, 300) == 0x00FF00);
    KEXPECT(gui::screen_pixel(210, 170) != 0x00FF00);
    // close button of the moved window: client origin (300,250), width 200
    click(300 + 200 - 20 + 6, 250 - MOS_WIN_TITLE_H + 3 + 6);
    int status = -1, r = 0;
    for (int i = 0; i < 500 && r == 0; i++) {
        r = proc::wait(pid, &status, MOS_WNOHANG);
        if (!r) sched::sleep_ms(10);
    }
    kern::kprintf("  gtest exit status %d\n", status);
    KEXPECT(r == pid && status == 0);
    sched::sleep_ms(20);
    gui::wait_idle();
    KEXPECT(gui::screen_pixel(400, 300) != 0x00FF00); // window gone from the screen
    return true;
}
