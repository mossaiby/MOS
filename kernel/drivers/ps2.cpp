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

// ---- keyboard
static const char k_normal[128] = {
    0, 27, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', 8, 9,
    'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\n', 0, 'a', 's',
    'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`', 0, '\\', 'z', 'x', 'c', 'v',
    'b', 'n', 'm', ',', '.', '/', 0, '*', 0, ' ', 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, '7', '8', '9', '-', '4', '5', '6', '+', '1',
    '2', '3', '0', '.', 0, 0, 0, 0, 0};
static const char k_shift[128] = {
    0, 27, '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', 8, 9,
    'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\n', 0, 'A', 'S',
    'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~', 0, '|', 'Z', 'X', 'C', 'V',
    'B', 'N', 'M', '<', '>', '?', 0, '*', 0, ' ', 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, '7', '8', '9', '-', '4', '5', '6', '+', '1',
    '2', '3', '0', '.', 0, 0, 0, 0, 0};

static bool g_e0, g_shift, g_ctrl, g_caps;

static void kbd_scancode(uint8_t sc) {
    if (sc == 0xE0) { g_e0 = true; return; }
    bool pressed = !(sc & 0x80);
    uint8_t code = sc & 0x7F;
    bool ext = g_e0;
    g_e0 = false;
    uint32_t key = 0, ch = 0;
    if (ext) {
        switch (code) {
        case 0x48: key = MOS_KEY_UP; break;
        case 0x50: key = MOS_KEY_DOWN; break;
        case 0x4B: key = MOS_KEY_LEFT; break;
        case 0x4D: key = MOS_KEY_RIGHT; break;
        case 0x47: key = MOS_KEY_HOME; break;
        case 0x4F: key = MOS_KEY_END; break;
        case 0x49: key = MOS_KEY_PGUP; break;
        case 0x51: key = MOS_KEY_PGDN; break;
        case 0x52: key = MOS_KEY_INSERT; break;
        case 0x53: key = MOS_KEY_DELETE; break;
        case 0x1C: key = MOS_KEY_ENTER; ch = '\n'; break;
        case 0x1D: key = MOS_KEY_CTRL; g_ctrl = pressed; break;
        case 0x38: key = MOS_KEY_ALT; break;
        case 0x35: key = '/'; ch = '/'; break;
        default: return;
        }
    } else {
        switch (code) {
        case 0x2A: case 0x36: key = MOS_KEY_SHIFT; g_shift = pressed; break;
        case 0x1D: key = MOS_KEY_CTRL; g_ctrl = pressed; break;
        case 0x38: key = MOS_KEY_ALT; break;
        case 0x3A: key = MOS_KEY_CAPS; if (pressed) g_caps = !g_caps; break;
        case 0x3B: case 0x3C: case 0x3D: case 0x3E: case 0x3F:
        case 0x40: case 0x41: case 0x42: case 0x43: case 0x44:
            key = MOS_KEY_F1 + (code - 0x3B); break;
        case 0x57: key = MOS_KEY_F1 + 10; break;
        case 0x58: key = MOS_KEY_F1 + 11; break;
        default: {
            char c = g_shift ? k_shift[code] : k_normal[code];
            if (!c) return;
            if (g_caps && c >= 'a' && c <= 'z') c -= 32;
            else if (g_caps && c >= 'A' && c <= 'Z' && g_shift) c += 32;
            key = (uint32_t)(unsigned char)c;
            if (key >= 'A' && key <= 'Z') key += 32; // key code is the unshifted key
            ch = (uint32_t)(unsigned char)c;
            if (g_ctrl && ((c | 32) >= 'a' && (c | 32) <= 'z')) ch = (uint32_t)((c | 32) - 'a' + 1); // ^A..^Z
        }
        }
    }
    input::key(key, ch, pressed);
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
