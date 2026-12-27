// Framebuffer text console: mirrors the kernel log on screen during boot,
// until the window system takes over the display.
#include "gui/fbcon.h"
#include "core/kernel.h"
#include "core/log.h"
#include "mm/mm.h"
#include "drivers/display.h"
#include "mos_common.h"

namespace gui {

static uint32_t* g_fb;
static uint32_t g_w, g_h, g_pitch; // pitch in pixels
static uint32_t g_cols, g_rows, g_cx, g_cy;
static bool g_enabled;
static bool g_fb_seen;   // the console has had a screen (an owner may have it now)
static uint32_t g_dirty0 = ~0u, g_dirty1;   // pixel rows changed since the last flush
static constexpr uint32_t DEF_FG = 0xD0D0D0, BG = 0x101828;
static constexpr uint8_t DEF_FGI = 16;  // colour index: 0..15 ANSI, 16 default
static uint8_t g_fgi = DEF_FGI;
static const uint32_t k_ansi[16] = {0x000000, 0xCD3131, 0x0DBC79, 0xE5E510, 0x2472C8, 0xBC3FBC, 0x11A8CD, 0xE5E5E5,
                                    0x666666, 0xF14C4C, 0x23D18B, 0xF5F543, 0x3B8EEA, 0xD670D6, 0x29B8DB, 0xFFFFFF};
static int g_esc;            // 0 none, 1 got ESC, 2 in CSI
static int g_params[4], g_nparams;

// What is on screen, one cell per character (glyph | colour index << 8): scrolling redraws
// only the cells that change and never reads the framebuffer, which is uncached or
// write-combined memory where reads are very slow. Up to 4K screens with the 8x16 font.
static constexpr uint32_t MAX_CELLS = 512 * 136;
static constexpr uint16_t BLANK = ' ' | DEF_FGI << 8;
static uint16_t g_cells[MAX_CELLS];
static int32_t g_curx = -1, g_cury = -1; // where the cursor is drawn (-1: nowhere)
static bool g_cur_hit;                   // the cell under it was drawn again

static uint32_t colour(uint8_t idx) { return idx < 16 ? k_ansi[idx] : DEF_FG; }

static void draw_cell(uint32_t col, uint32_t row, uint16_t cell) {
    const uint8_t* g = &kern::g_font[(cell & 0xFF) * 16];
    uint32_t fg = colour((uint8_t)(cell >> 8));
    uint32_t* p = g_fb + row * 16 * g_pitch + col * 8;
    if (row * 16 < g_dirty0) g_dirty0 = row * 16;
    if (row * 16 + 16 > g_dirty1) g_dirty1 = row * 16 + 16;
    if ((int32_t)col == g_curx && (int32_t)row == g_cury) g_cur_hit = true;
    for (int y = 0; y < 16; y++) {
        uint8_t bits = g[y];
        for (int x = 0; x < 8; x++) p[x] = (bits & (0x80 >> x)) ? fg : BG;
        p += g_pitch;
    }
}

static void put_cell(uint32_t col, uint32_t row, uint16_t cell) {
    if ((cell & 0xFF) == ' ') cell = BLANK;
    uint16_t& old = g_cells[row * g_cols + col];
    if (old == cell) return;
    old = cell;
    draw_cell(col, row, cell);
}

static void draw_glyph(uint32_t col, uint32_t row, unsigned char c) { put_cell(col, row, (uint16_t)(c | g_fgi << 8)); }

static void fill_rows(uint32_t r0, uint32_t r1) {
    if (r0 * 16 < g_dirty0) g_dirty0 = r0 * 16;
    if (r1 * 16 > g_dirty1) g_dirty1 = r1 * 16 < g_h ? r1 * 16 : g_h;
    for (uint32_t y = r0 * 16; y < r1 * 16 && y < g_h; y++)
        for (uint32_t x = 0; x < g_w; x++) g_fb[y * g_pitch + x] = BG;
    for (uint32_t i = r0 * g_cols; i < r1 * g_cols; i++) g_cells[i] = BLANK;
    if (g_cury >= (int32_t)r0 && g_cury < (int32_t)r1) g_cur_hit = true;
}

// The cursor: an underline in the cell it is in, moved when the screen is flushed.
static void cursor_update() {
    uint32_t x = g_cx < g_cols ? g_cx : g_cols - 1, y = g_cy;
    if ((int32_t)x == g_curx && (int32_t)y == g_cury && !g_cur_hit) return;
    if (g_curx >= 0 && (uint32_t)g_curx < g_cols && (uint32_t)g_cury < g_rows)
        draw_cell(g_curx, g_cury, g_cells[g_cury * g_cols + g_curx]);
    g_cur_hit = false;
    g_curx = (int32_t)x;
    g_cury = (int32_t)y;
    uint32_t* p = g_fb + (y * 16 + 14) * g_pitch + x * 8;
    for (int r = 0; r < 2; r++, p += g_pitch)
        for (int i = 0; i < 8; i++) p[i] = DEF_FG;
    if (y * 16 < g_dirty0) g_dirty0 = y * 16;
    if (y * 16 + 16 > g_dirty1) g_dirty1 = y * 16 + 16;
}

static void scroll() {
    for (uint32_t r = 0; r + 1 < g_rows; r++)
        for (uint32_t c = 0; c < g_cols; c++) put_cell(c, r, g_cells[(r + 1) * g_cols + c]);
    for (uint32_t c = 0; c < g_cols; c++) put_cell(c, g_rows - 1, BLANK);
    g_cy = g_rows - 1;
}

// Minimal ANSI/VT100: CSI n J (clear), H (home/position), A B C D (cursor moves), K (erase line),
// m (SGR colours).
static void csi(char final) {
    int p0 = g_nparams ? g_params[0] : 0;
    switch (final) {
    case 'J':
        if (p0 == 2) { fill_rows(0, g_rows); g_cx = g_cy = 0; }
        break;
    case 'H':
        g_cy = g_nparams > 0 && g_params[0] ? g_params[0] - 1 : 0;
        g_cx = g_nparams > 1 && g_params[1] ? g_params[1] - 1 : 0;
        if (g_cy >= g_rows) g_cy = g_rows - 1;
        if (g_cx >= g_cols) g_cx = g_cols - 1;
        break;
    case 'K':
        for (uint32_t x = g_cx; x < g_cols; x++) draw_glyph(x, g_cy, ' ');
        break;
    case 'A': case 'B': case 'C': case 'D': {
        uint32_t n = p0 > 0 ? (uint32_t)p0 : 1;
        if (final == 'A') g_cy = g_cy > n ? g_cy - n : 0;
        else if (final == 'B') g_cy = g_cy + n < g_rows ? g_cy + n : g_rows - 1;
        else if (final == 'C') g_cx = g_cx + n < g_cols ? g_cx + n : g_cols - 1;
        else g_cx = g_cx > n ? g_cx - n : 0;
        break;
    }
    case 'm':
        if (!g_nparams) g_fgi = DEF_FGI;
        for (int i = 0; i < g_nparams; i++) {
            int v = g_params[i];
            if (v == 0) g_fgi = DEF_FGI;
            else if (v >= 30 && v <= 37) g_fgi = (uint8_t)(v - 30);
            else if (v >= 90 && v <= 97) g_fgi = (uint8_t)(v - 90 + 8);
            else if (v == 39) g_fgi = DEF_FGI;
        }
        break;
    }
}

static void putc(char c) {
    if (!g_enabled) return;
    if (g_esc == 1) {
        g_esc = c == '[' ? 2 : 0;
        g_nparams = 0;
        g_params[0] = 0;
        return;
    }
    if (g_esc == 2) {
        if (c >= '0' && c <= '9') {
            if (!g_nparams) g_nparams = 1;
            g_params[g_nparams - 1] = g_params[g_nparams - 1] * 10 + (c - '0');
        } else if (c == ';') {
            if (!g_nparams) g_nparams = 1;
            if (g_nparams < 4) g_params[g_nparams++] = 0;
        } else {
            csi(c);
            g_esc = 0;
        }
        return;
    }
    if (c == 27) { g_esc = 1; return; }
    if (c == 8) { if (g_cx) g_cx--; return; }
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

static void flush() {
    if (!g_enabled) return;
    cursor_update();
    if (g_dirty0 >= g_dirty1) return;
    dev::display::flush(0, g_dirty0, g_w, g_dirty1 - g_dirty0);
    g_dirty0 = ~0u;
    g_dirty1 = 0;
}

// Take the display's current mode; false if there is no screen.
static bool attach() {
    if (!dev::display::present()) return false;
    auto& m = dev::display::mode();
    g_fb = m.kernel;
    g_w = m.width;
    g_h = m.height;
    g_pitch = m.pitch / 4;
    g_cols = (m.nscreens > 1 ? m.screens[0].w : g_w) / 8;   // two monitors: text on the first
    g_rows = g_h / 16;
    if (g_cols * g_rows > MAX_CELLS) g_rows = MAX_CELLS / g_cols; // larger than 4K: use the top part
    if (g_cy >= g_rows) g_cy = g_rows - 1;
    g_curx = g_cury = -1; // a new screen: nothing drawn on it yet
    return true;
}

void fbcon_init() {
    dev::display::init_firmware();
    if (!attach()) return;
    for (uint32_t y = 0; y < g_h; y++)
        for (uint32_t x = 0; x < g_w; x++) g_fb[y * g_pitch + x] = BG;
    for (uint32_t i = 0; i < g_cols * g_rows; i++) g_cells[i] = BLANK;
    g_enabled = true;
    g_fb_seen = true;
    kern::log_set_sink_flush(flush);
    kern::log_set_sink(putc);
}

static bool g_was_enabled;   // across fbcon_display_changing .. changed

void fbcon_display_changing() {
    g_was_enabled |= g_enabled;
    kern::log_set_sink(nullptr);   // under the log lock: no character is being drawn after this
    g_enabled = false;
}

void fbcon_display_changed() {
    bool was = g_enabled || g_was_enabled;
    g_was_enabled = false;
    kern::log_set_sink(nullptr);
    g_enabled = false;
    if (!attach()) return;
    kern::log_set_sink_flush(flush);
    // Off while a compositor owns the screen; on (or now, if the machine booted without a
    // firmware framebuffer) otherwise.
    if (was || !g_fb_seen) fbcon_resume();
    g_fb_seen = true;
}

void fbcon_disable() {
    g_enabled = false;
    kern::log_set_sink(nullptr);
}

void fbcon_resume() {
    if (!g_fb || g_enabled) return;
    fill_rows(0, g_rows);
    g_cx = g_cy = 0;
    g_curx = g_cury = -1;
    g_esc = 0;
    g_fgi = DEF_FGI;
    g_enabled = true;
    // Show what was logged while the window system had the screen (e.g. why it went away).
    kern::log_set_sink_replay(putc, g_rows > 4 ? g_rows / 2 : 1);
}

} // namespace gui
