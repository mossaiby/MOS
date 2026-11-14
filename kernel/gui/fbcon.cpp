// Framebuffer text console: mirrors the kernel log on screen during boot,
// until the window system takes over the display.
#include "gui/fbcon.h"
#include "core/kernel.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace gui {

static uint32_t* g_fb;
static uint32_t g_w, g_h, g_pitch; // pitch in pixels
static uint32_t g_cols, g_rows, g_cx, g_cy;
static bool g_enabled;
static constexpr uint32_t FG = 0xD0D0D0, BG = 0x101828;

static void draw_glyph(uint32_t col, uint32_t row, unsigned char c) {
    const uint8_t* g = &kern::g_font[c * 16];
    uint32_t* p = g_fb + row * 16 * g_pitch + col * 8;
    for (int y = 0; y < 16; y++) {
        uint8_t bits = g[y];
        for (int x = 0; x < 8; x++) p[x] = (bits & (0x80 >> x)) ? FG : BG;
        p += g_pitch;
    }
}

static void scroll() {
    uint32_t line = 16 * g_pitch;
    memmove(g_fb, g_fb + line, (size_t)(g_rows - 1) * line * 4);
    uint32_t* last = g_fb + (g_rows - 1) * line;
    for (uint32_t i = 0; i < line; i++) last[i] = BG;
    g_cy = g_rows - 1;
}

static void putc(char c) {
    if (!g_enabled) return;
    if (c == '\n') {
        g_cx = 0;
        if (++g_cy >= g_rows) scroll();
        return;
    }
    if (c == '\r') { g_cx = 0; return; }
    if (c == '\t') { g_cx = (g_cx + 8) & ~7u; if (g_cx >= g_cols) putc('\n'); return; }
    draw_glyph(g_cx, g_cy, (unsigned char)c);
    if (++g_cx >= g_cols) {
        g_cx = 0;
        if (++g_cy >= g_rows) scroll();
    }
}

void fbcon_init() {
    auto& bi = kern::g_bootinfo;
    if (!bi.fb_addr || bi.fb_bpp != 32) return;
    g_fb = (uint32_t*)mm::map_mmio(bi.fb_addr, (uint64_t)bi.fb_pitch * bi.fb_height);
    g_w = bi.fb_width;
    g_h = bi.fb_height;
    g_pitch = bi.fb_pitch / 4;
    g_cols = g_w / 8;
    g_rows = g_h / 16;
    for (uint32_t y = 0; y < g_h; y++)
        for (uint32_t x = 0; x < g_w; x++) g_fb[y * g_pitch + x] = BG;
    g_enabled = true;
    kern::log_set_sink(putc);
}

void fbcon_disable() {
    g_enabled = false;
    kern::log_set_sink(nullptr);
}

} // namespace gui
