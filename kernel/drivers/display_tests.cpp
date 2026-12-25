// Display driver test: a mode change through the active driver (bochs, virtio-gpu, ramfb or the
// Raspberry Pi firmware), then back. Skipped where the mode is fixed or the compositor holds
// the screen.
#include "core/ktest.h"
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
