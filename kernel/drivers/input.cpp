#include "drivers/input.h"
#include "drivers/console.h"
#include <mos/gui.h>

namespace input {

static const Sink* g_sink;
static uint32_t g_mods;

void set_sink(const Sink* s) { g_sink = s; }
uint32_t modifiers() { return g_mods; }

// Without a window system, keys feed the console TTY (arrows, Home, End, Delete, Page Up and
// Page Down become VT100 sequences).
static void to_console(uint32_t key, uint32_t ch) {
    const char* seq = nullptr;
    switch (key) {
    case MOS_KEY_UP: seq = "\033[A"; break;
    case MOS_KEY_DOWN: seq = "\033[B"; break;
    case MOS_KEY_RIGHT: seq = "\033[C"; break;
    case MOS_KEY_LEFT: seq = "\033[D"; break;
    case MOS_KEY_HOME: seq = "\033[H"; break;
    case MOS_KEY_END: seq = "\033[F"; break;
    case MOS_KEY_DELETE: seq = "\033[3~"; break;
    case MOS_KEY_PGUP: seq = "\033[5~"; break;
    case MOS_KEY_PGDN: seq = "\033[6~"; break;
    }
    if (seq) {
        for (; *seq; seq++) dev::console::input_char(*seq);
        return;
    }
    if (ch) dev::console::input_char((char)ch);
}

void key(uint32_t keycode, uint32_t ch, bool pressed) {
    uint32_t bit = keycode == MOS_KEY_SHIFT ? MOS_MOD_SHIFT : keycode == MOS_KEY_CTRL ? MOS_MOD_CTRL
                   : keycode == MOS_KEY_ALT ? MOS_MOD_ALT : 0;
    if (bit) g_mods = pressed ? (g_mods | bit) : (g_mods & ~bit);
    if (g_sink) {
        g_sink->key(keycode, ch, pressed, g_mods);
        return;
    }
    if (pressed) to_console(keycode, ch);
}

// Scan code set 1 (PS/2 with controller translation; also the Linux evdev KEY_* codes
// 1..88, which virtio-input uses). E0-prefixed codes: ext = true.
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

static bool g_shift, g_ctrl, g_caps;

void set1_key(uint8_t code, bool ext, bool pressed) {
    code &= 0x7F;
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

void mouse_relative(int dx, int dy, uint32_t buttons, int wheel) {
    if (g_sink) g_sink->mouse(dx, dy, 0, 0, 0, buttons, wheel);
}

void mouse_absolute(uint32_t x, uint32_t y, uint32_t max, uint32_t buttons, int wheel) {
    if (g_sink) g_sink->mouse(0, 0, 1, x * 65536ull / (max + 1), y * 65536ull / (max + 1), buttons, wheel);
}

void pointer(uint32_t x, uint32_t xmax, uint32_t y, uint32_t ymax, uint32_t buttons) {
    if (g_sink) g_sink->mouse(0, 0, 1, x * 65536ull / (xmax + 1), y * 65536ull / (ymax + 1), buttons, 0);
}

void touch(int dx, int dy, uint32_t buttons, uint32_t x, uint32_t xmax, uint32_t y, uint32_t ymax, uint32_t phase) {
    if (g_sink)
        g_sink->mouse(dx, dy, 2 | (phase & 12), x * 65536ull / (xmax + 1), y * 65536ull / (ymax + 1), buttons, 0);
}

} // namespace input
