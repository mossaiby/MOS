// Device-independent input layer. Keyboard/mouse drivers (PS/2, USB HID) report here;
// events go to the window system when it is running, otherwise keys go to the console.
#pragma once
#include <stdint.h>

namespace input {

void key(uint32_t keycode, uint32_t ch, bool pressed);   // MOS_KEY_* / ASCII
void mouse_relative(int dx, int dy, uint32_t buttons, int wheel);
void mouse_absolute(uint32_t x, uint32_t y, uint32_t max, uint32_t buttons, int wheel); // 0..max scale
// A touch screen used as a touchpad: relative motion and buttons, plus the finger's position
// x/y on 0..xmax/0..ymax and MOS_MOUSE_TOUCH_START/END in `phase` (mos/ipc.h).
void pointer(uint32_t x, uint32_t xmax, uint32_t y, uint32_t ymax, uint32_t buttons);   // to a place
void touch(int dx, int dy, uint32_t buttons, uint32_t x, uint32_t xmax, uint32_t y, uint32_t ymax, uint32_t phase);
uint32_t modifiers();
// Scan code set 1 make code (ext: E0 prefix) -> key(); keeps shift/ctrl/caps state.
void set1_key(uint8_t code, bool ext, bool pressed);

// Consumer hooks (set by the window system).
struct Sink {
    void (*key)(uint32_t keycode, uint32_t ch, bool pressed, uint32_t mods);
    void (*mouse)(int dx, int dy, uint32_t flags, uint32_t ax, uint32_t ay, uint32_t buttons, int wheel); // MOS_MOUSE_*
};
void set_sink(const Sink* s);

void ps2_init();

} // namespace input
