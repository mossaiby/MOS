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

static int spawn(const char* path, const char* name, const char* arg = nullptr) {
    const char* argv[] = {name, arg, nullptr};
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
    // blending: per-pixel alpha, window opacity and the drop shadow, against the plain
    // background the compositor paints where there is no window
    {
        constexpr uint32_t bg = 0x1E2A3A;
        auto d255 = [](uint32_t v) { v += 128; return (v + (v >> 8)) >> 8; };
        auto mix = [&](uint32_t dst, uint32_t src, uint32_t a) {
            uint32_t r = 0;
            for (int s = 0; s < 24; s += 8)
                r |= d255(((src >> s) & 0xFF) * a + ((dst >> s) & 0xFF) * (255 - a)) << s;
            return r;
        };
        pid = spawn("/bin/gtest", "gtest", "alpha");
        KEXPECT(pid > 0);
        // premultiplied 50% green: src + dst * (1 - a)
        uint32_t half = (0x80u << 8) + d255(((bg >> 16) & 0xFF) * 127) * 0x10000 +
                        d255(((bg >> 8) & 0xFF) * 127) * 0x100 + d255((bg & 0xFF) * 127);
        KEXPECT(wait_pixel(310, 330, half, true, 5000));
        KEXPECT(ipc::screen_pixel(390, 330) == bg);                  // transparent half
        KEXPECT(wait_pixel(90, 330, mix(bg, 0x00FF00, 128), true, 3000));
        // the shadow right of the opaque window's border, at half strength (opacity 128)
        uint32_t sh = ipc::screen_pixel(40 + 100 + MOS_WIN_BORDER + 1, 330);
        kern::kprintf("  blended %06x, faded %06x, shadow %06x\n", ipc::screen_pixel(310, 330),
                      ipc::screen_pixel(90, 330), sh);
        KEXPECT(sh != bg && (sh & 0xFF) < (bg & 0xFF) && (sh & 0xFF) > (bg & 0xFF) * 3 / 4);
        proc::kill(pid);
        proc::wait(pid, &status, 0);
        KEXPECT(wait_pixel(310, 330, bg, true, 3000));
    }
    // background blur: stripes stay sharp beside the MOS_WIN_BLUR window and turn grey under it
    {
        pid = spawn("/bin/gtest", "gtest", "blur");
        KEXPECT(pid > 0);
        KEXPECT(wait_pixel(426, 400, 0xFFFFFF, true, 5000));   // a white stripe left of the glass
        auto grey = [](uint32_t p) {
            uint32_t r = (p >> 16) & 0xFF, g = (p >> 8) & 0xFF, b = p & 0xFF;
            return r == g && g == b && r > 0x40 && r < 0xC0;
        };
        bool blurred = false;
        for (int t = 0; t < 3000 && !blurred; t += 10) {
            blurred = grey(ipc::screen_pixel(468, 410)) && grey(ipc::screen_pixel(471, 410));
            if (!blurred) sched::sleep_ms(10);
        }
        kern::kprintf("  under the glass %06x %06x, beside it %06x %06x\n", ipc::screen_pixel(468, 410),
                      ipc::screen_pixel(471, 410), ipc::screen_pixel(422, 400), ipc::screen_pixel(426, 400));
        KEXPECT(blurred);
        KEXPECT(ipc::screen_pixel(422, 400) == 0 && ipc::screen_pixel(426, 400) == 0xFFFFFF);
        KEXPECT(ipc::screen_pixel(530, 430) == ((530 - 420) / 4 & 1 ? 0xFFFFFFu : 0u));   // far side, sharp
        proc::kill(pid);
        proc::wait(pid, &status, 0);
        KEXPECT(wait_pixel(426, 400, 0x1E2A3A, true, 3000));
    }
    // a client with five threads sharing one connection (libmosgui's dispatcher): the window
    // turns blue once every worker's events arrived in order and no compositor call failed
    {
        pid = spawn("/bin/gtest", "gtest", "threads");
        KEXPECT(pid > 0);
        bool done = wait_pixel(700, 160, 0x2050C0, true, 20000);
        int r2 = done ? 0 : proc::wait(pid, &status, MOS_WNOHANG);
        kern::kprintf("  threads client %s (pixel %06x)\n", done ? "done" : "FAILED", ipc::screen_pixel(700, 160));
        KEXPECT(done && r2 == 0);
        proc::kill(pid);
        proc::wait(pid, &status, 0);
        KEXPECT(wait_pixel(700, 160, 0x2050C0, false, 3000));
    }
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
