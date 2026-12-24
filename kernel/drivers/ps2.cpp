// PS/2 keyboard and mouse through the i8042 controller (IRQ 1 and 12).
// Keyboard: scan code set 1 (controller translation enabled). Mouse: standard 3-byte
// packets, IntelliMouse 4-byte packets (scroll wheel) when the device reports ID 3.
#include "drivers/input.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/apic.h"
#include "arch/x86_64/idt.h"
#include "core/log.h"
#include <mos/gui.h>

namespace input {

static constexpr uint16_t DATA = 0x60, STATUS = 0x64, CMD = 0x64;

static bool wait_write() {
    for (int i = 0; i < 100000; i++) {
        if (!(arch::inb(STATUS) & 2)) return true;
        arch::pause();
    }
    return false;
}
static bool wait_read() {
    for (int i = 0; i < 100000; i++) {
        if (arch::inb(STATUS) & 1) return true;
        arch::pause();
    }
    return false;
}
static void cmd(uint8_t c) { wait_write(); arch::outb(CMD, c); }
static void data(uint8_t d) { wait_write(); arch::outb(DATA, d); }
static int read_data() { return wait_read() ? arch::inb(DATA) : -1; }

static int mouse_cmd(uint8_t c) {
    cmd(0xD4);
    data(c);
    return read_data(); // ACK 0xFA
}

// ---- keyboard (translation to MOS keys: input::set1_key)
static bool g_e0;

static void kbd_scancode(uint8_t sc) {
    if (sc == 0xE0) { g_e0 = true; return; }
    bool ext = g_e0;
    g_e0 = false;
    set1_key(sc & 0x7F, ext, !(sc & 0x80));
}

static void kbd_irq(arch::InterruptFrame*) {
    while (arch::inb(STATUS) & 1) {
        uint8_t st = arch::inb(STATUS);
        uint8_t b = arch::inb(DATA);
        if (st & 0x20) continue; // mouse byte; handled by IRQ 12
        kbd_scancode(b);
    }
}

// ---- mouse
static bool g_wheel;
static uint8_t g_pkt[4];
static int g_idx;

static void mouse_irq(arch::InterruptFrame*) {
    while (arch::inb(STATUS) & 1) {
        uint8_t st = arch::inb(STATUS);
        uint8_t b = arch::inb(DATA);
        if (!(st & 0x20)) { kbd_scancode(b); continue; }
        if (g_idx == 0 && !(b & 0x08)) continue; // resynchronise on the always-1 bit
        g_pkt[g_idx++] = b;
        if (g_idx < (g_wheel ? 4 : 3)) continue;
        g_idx = 0;
        int dx = g_pkt[1] - ((g_pkt[0] & 0x10) ? 256 : 0);
        int dy = g_pkt[2] - ((g_pkt[0] & 0x20) ? 256 : 0);
        int wheel = g_wheel ? (int8_t)(g_pkt[3] << 4) >> 4 : 0;
        uint32_t buttons = 0;
        if (g_pkt[0] & 1) buttons |= MOS_BTN_LEFT;
        if (g_pkt[0] & 2) buttons |= MOS_BTN_RIGHT;
        if (g_pkt[0] & 4) buttons |= MOS_BTN_MIDDLE;
        input::mouse_relative(dx, -dy, buttons, wheel);
    }
}

void ps2_init() {
    cmd(0xAD); // disable keyboard
    cmd(0xA7); // disable mouse
    while (arch::inb(STATUS) & 1) arch::inb(DATA);
    cmd(0x20);
    int cfg = read_data();
    if (cfg < 0) {
        LOG("ps2", "no i8042 controller");
        return;
    }
    cfg |= 0x01 | 0x02 | 0x40; // IRQ1, IRQ12, translation to set 1
    cfg &= ~0x30;              // clocks enabled
    cmd(0x60);
    data((uint8_t)cfg);
    cmd(0xAE);
    cmd(0xA8);
    // mouse: defaults, try to enable the IntelliMouse wheel, start streaming
    mouse_cmd(0xF6);
    mouse_cmd(0xF3); mouse_cmd(200);
    mouse_cmd(0xF3); mouse_cmd(100);
    mouse_cmd(0xF3); mouse_cmd(80);
    mouse_cmd(0xF2);
    int id = read_data();
    g_wheel = id == 3;
    mouse_cmd(0xF4);
    while (arch::inb(STATUS) & 1) arch::inb(DATA);
    arch::set_handler(arch::VEC_IRQ_BASE + 1, kbd_irq);
    arch::set_handler(arch::VEC_IRQ_BASE + 12, mouse_irq);
    arch::ioapic_route_isa(1, arch::VEC_IRQ_BASE + 1, 0);
    arch::ioapic_route_isa(12, arch::VEC_IRQ_BASE + 12, 0);
    LOG("ps2", "keyboard and mouse enabled (mouse id %d%s)", id, g_wheel ? ", wheel" : "");
}

} // namespace input
