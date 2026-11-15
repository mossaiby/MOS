// Window-system integration test with the user-space compositor: /bin/compositor and the
// client /bin/gtest run as normal processes; the test injects input through the same path
// as the PS/2 and USB drivers and checks the framebuffer.
#include "core/ktest.h"
#include "core/log.h"
#include "ipc/ipc.h"
#include "drivers/input.h"
#include "proc/process.h"
#include "sched/sched.h"
#include "core/kernel.h"
#include "mos_common.h"
#include <mos/gui.h>

static uint32_t g_sw, g_sh;

static void mouse_to(int x, int y, uint32_t buttons) {
    // absolute coordinates on a 0..65535 scale, rounded up so they hit the exact pixel
    uint32_t ax = (uint32_t)(((uint64_t)x * 65536 + g_sw - 1) / g_sw);
    uint32_t ay = (uint32_t)(((uint64_t)y * 65536 + g_sh - 1) / g_sh);
    input::mouse_absolute(ax, ay, 65535, buttons, 0);
    sched::sleep_ms(15);
}

static void click(int x, int y) {
    mouse_to(x, y, 0);
    mouse_to(x, y, MOS_BTN_LEFT);
    mouse_to(x, y, 0);
}

// Poll the framebuffer until pixel (x,y) is (or is not) `color`.
static bool wait_pixel(int x, int y, uint32_t color, bool equal, int ms) {
    for (int t = 0; t < ms; t += 10) {
        if ((ipc::screen_pixel((uint32_t)x, (uint32_t)y) == color) == equal) return true;
        sched::sleep_ms(10);
    }
    return false;
}

static int spawn(const char* path, const char* name) {
    const char* argv[] = {name, nullptr};
    proc::SpawnArgs a{};
    a.argv = argv;
    return proc::spawn_path(path, a);
}

KTEST("late", gui_user_compositor) {
    ipc::screen_size(&g_sw, &g_sh);
    if (!g_sw) {
        kern::kprintf("  no framebuffer: skipped\n");
        return true;
    }
    int comp = spawn("/bin/compositor", "compositor");
    KEXPECT(comp > 0);
    for (int i = 0; i < 300 && ipc::port_lookup("compositor") < 0; i++) sched::sleep_ms(10);
    KEXPECT(ipc::port_lookup("compositor") > 0 && ipc::display_owner() == comp);
    int pid = spawn("/bin/gtest", "gtest");
    KEXPECT(pid > 0);
    // window content composited at its client position (200,150)
    KEXPECT(wait_pixel(300, 200, 0x00FF00, true, 5000));
    // the pointer just left of the window: its damage touches the border but not the client
    // area (the compositor once copied a negative row width there and crashed)
    for (int x = 200 - MOS_WIN_BORDER - 14; x < 200; x++) mouse_to(x, 220, 0);
    KEXPECT(ipc::display_owner() == comp);
    KEXPECT(wait_pixel(300, 200, 0x00FF00, true, 1000));
    click(210, 170);                       // client (10,20)
    input::key('a', 'a', true);
    input::key('a', 'a', false);
    // drag the title bar by (+100,+100)
    mouse_to(250, 140, 0);
    mouse_to(250, 140, MOS_BTN_LEFT);
    mouse_to(300, 190, MOS_BTN_LEFT);
    mouse_to(350, 240, MOS_BTN_LEFT);
    mouse_to(350, 240, 0);
    KEXPECT(wait_pixel(400, 300, 0x00FF00, true, 3000));
    KEXPECT(wait_pixel(210, 170, 0x00FF00, false, 3000));
    // close button of the moved window: client origin (300,250), width 200
    click(300 + 200 - 20 + 6, 250 - MOS_WIN_TITLE_H + 3 + 6);
    int status = -1, r = 0;
    for (int i = 0; i < 500 && r == 0; i++) {
        r = proc::wait(pid, &status, MOS_WNOHANG);
        if (!r) sched::sleep_ms(10);
    }
    kern::kprintf("  gtest exit status %d\n", status);
    KEXPECT(r == pid && status == 0);
    KEXPECT(wait_pixel(400, 300, 0x00FF00, false, 3000)); // window gone from the screen
    // a client that dies without destroying its window: the compositor cleans up
    pid = spawn("/bin/gtest", "gtest");
    KEXPECT(wait_pixel(300, 200, 0x00FF00, true, 5000));
    proc::kill(pid);
    proc::wait(pid, &status, 0);
    KEXPECT(wait_pixel(300, 200, 0x00FF00, false, 3000));
    // compositor exit returns the display (and keyboard) to the kernel console, which shows
    // what was logged while the window system had the screen (the reason it went away)
    kern::kprintf("  gui test marker before the compositor exits\n");
    proc::kill(comp);
    proc::wait(comp, &status, 0);
    KEXPECT(ipc::display_owner() == 0 && ipc::port_lookup("compositor") < 0);
    bool text = false;
    for (uint32_t y = 0; y < 16 * 8 && y < g_sh && !text; y++)
        for (uint32_t x = 0; x < g_sw && !text; x++) text = ipc::screen_pixel(x, y) == 0xD0D0D0;
    KEXPECT(text);
    static char tail[4096];
    uint64_t end = 0;
    kern::log_read(~0ull, tail, 0, &end);
    uint64_t n = kern::log_read(end > sizeof tail ? end - sizeof tail : 0, tail, sizeof tail - 1, nullptr);
    tail[n] = 0;
    KEXPECT(strstr(tail, "gui test marker before the compositor exits") != nullptr);
    return true;
}
