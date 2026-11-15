#include "drivers/input.h"
#include "drivers/console.h"
#include <mos/gui.h>

namespace input {

static const Sink* g_sink;
static uint32_t g_mods;

void set_sink(const Sink* s) { g_sink = s; }
uint32_t modifiers() { return g_mods; }

// Without a window system, keys feed the console TTY (arrows become VT100 sequences).
static void to_console(uint32_t key, uint32_t ch) {
    const char* seq = nullptr;
    switch (key) {
    case MOS_KEY_UP: seq = "\033[A"; break;
    case MOS_KEY_DOWN: seq = "\033[B"; break;
    case MOS_KEY_RIGHT: seq = "\033[C"; break;
    case MOS_KEY_LEFT: seq = "\033[D"; break;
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

void mouse_relative(int dx, int dy, uint32_t buttons, int wheel) {
    if (g_sink) g_sink->mouse(dx, dy, false, 0, 0, buttons, wheel);
}

void mouse_absolute(uint32_t x, uint32_t y, uint32_t max, uint32_t buttons, int wheel) {
    if (g_sink) g_sink->mouse(0, 0, true, x * 65536ull / (max + 1), y * 65536ull / (max + 1), buttons, wheel);
}

} // namespace input
