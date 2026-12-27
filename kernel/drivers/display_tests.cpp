// Display driver test: a mode change through the active driver (bochs, virtio-gpu, ramfb or the
// Raspberry Pi firmware), then back. Skipped where the mode is fixed or the compositor holds
// the screen.
#include "core/ktest.h"
#include "core/log.h"
#include "drivers/display.h"
#include "gui/fbcon.h"
#include "ipc/ipc.h"
#include "mos_common.h"
#include <mos/syscall.h>

namespace display = dev::display;

KTEST("late", display_mode_set) {
    if (!display::present() || !(display::flags() & MOS_DISPLAY_MODESET) || ipc::display_owned()) return true;
    uint32_t w0 = display::mode().width, h0 = display::mode().height;
    KEXPECT(display::set_mode(801, 600) == -MOS_EINVAL);
    KEXPECT(display::set_mode(100, 100) == -MOS_EINVAL);
    mos_display_mode list[MOS_DISPLAY_MAX_MODES];
    int n = display::modes(list, MOS_DISPLAY_MAX_MODES);
    bool listed = false;
    for (int i = 0; i < n; i++) listed |= list[i].width == 800 && list[i].height == 600;
    KEXPECT(listed);

    gui::fbcon_display_changing();
    int r = display::set_mode(800, 600);
    gui::fbcon_display_changed();
    KEXPECT(r == 0);
    const display::Mode& m = display::mode();
    KEXPECT(m.width == 800 && m.height == 600 && m.pitch >= 800 * 4 && m.kernel);
    m.kernel[(m.pitch / 4) * 599 + 799] = 0x00123456;
    display::flush(799, 599, 1, 1);
    KEXPECT(ipc::screen_pixel(799, 599) == 0x00123456);
    uint32_t sw = 0, sh = 0;
    ipc::screen_size(&sw, &sh);
    KEXPECT(sw == 800 && sh == 600);

    gui::fbcon_display_changing();
    r = display::set_mode(w0, h0);
    gui::fbcon_display_changed();
    KEXPECT(r == 0);
    KEXPECT(display::mode().width == w0 && display::mode().height == h0);
    return true;
}

// virtio-gpu with two outputs (QEMU max_outputs=2): one framebuffer, each output showing an
// equal part side by side; a mode change splits the new width between them. Skipped with one
// output, another driver, or while the compositor holds the screen.
KTEST("late", virtio_gpu_two_screens) {
    if (!display::present() || strcmp(display::driver_name(), "virtio-gpu") || display::mode().nscreens < 2 ||
        ipc::display_owned())
        return true;
    auto split = [](uint32_t w, uint32_t h) {
        const display::Mode& m = display::mode();
        if (m.width != w || m.height != h || m.nscreens != 2) return false;
        uint32_t half = (w / 2) & ~7u;
        return m.screens[0].x == 0 && m.screens[0].y == 0 && m.screens[0].w == half && m.screens[0].h == h &&
               m.screens[1].x == half && m.screens[1].y == 0 && m.screens[1].w == half && m.screens[1].h == h;
    };
    uint32_t w0 = display::mode().width, h0 = display::mode().height;
    KEXPECT(split(w0, h0));
    mos_display_info di;
    display::info(&di);
    KEXPECT(di.nscreens == 2 && di.screens[1].x == (int32_t)(w0 / 2 & ~7u) && di.screens[1].h == h0);

    gui::fbcon_display_changing();
    int r = display::set_mode(2048, 768);
    gui::fbcon_display_changed();
    KEXPECT(r == 0);
    KEXPECT(split(2048, 768));
    const display::Mode& m = display::mode();
    m.kernel[(m.pitch / 4) * 700 + 1500] = 0x00654321;   // on the second monitor
    display::flush(1500, 700, 1, 1);
    KEXPECT(ipc::screen_pixel(1500, 700) == 0x00654321);
    // the pointer crosses from one output to the other and back (each keeps its own image)
    display::cursor_move(1500, 300, true);
    display::cursor_move(100, 300, true);
    display::cursor_move(0, 0, false);

    gui::fbcon_display_changing();
    r = display::set_mode(w0, h0);
    gui::fbcon_display_changed();
    KEXPECT(r == 0);
    KEXPECT(split(w0, h0));
    kern::kprintf("  two screens: %ux%u as 2 x %ux%u\n", w0, h0, display::mode().screens[0].w, h0);
    return true;
}
