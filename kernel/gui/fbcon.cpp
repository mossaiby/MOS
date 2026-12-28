// Framebuffer text console: mirrors the kernel log on screen during boot,
// until the window system takes over the display. By default a splash screen (logo and
// progress bar) stands in for the log until then; boot option splash=0 shows the log.
#include "gui/fbcon.h"
#include "core/kernel.h"
#include "core/log.h"
#include "core/version.h"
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


// ---------------------------------------------------------------- boot splash
// The log still goes to the serial port and the log ring (dmesg); the splash ends when the
// window system takes the screen, on a kernel panic, or when nobody has taken the screen a
// while after /bin/init started (fbcon_splash_finish): then the console shows the log.
// Generated by a script: three letters as polylines (logo units, height 1000), stroked 150 wide.
static constexpr int LOGO_W = 2700, LOGO_H = 1000, LOGO_STROKE = 150;
static const int16_t k_logo_seg[][4] = {
    {75, 925, 75, 75}, {75, 75, 410, 640}, {410, 640, 745, 75}, {745, 75, 745, 925},
    {1775, 500, 1772, 555}, {1772, 555, 1763, 610}, {1763, 610, 1747, 663}, {1747, 663, 1726, 712},
    {1726, 712, 1700, 759}, {1700, 759, 1668, 801}, {1668, 801, 1632, 837}, {1632, 837, 1592, 868},
    {1592, 868, 1550, 893}, {1550, 893, 1504, 911}, {1504, 911, 1458, 921}, {1458, 921, 1410, 925},
    {1410, 925, 1362, 921}, {1362, 921, 1316, 911}, {1316, 911, 1270, 893}, {1270, 893, 1228, 868},
    {1228, 868, 1188, 837}, {1188, 837, 1152, 801}, {1152, 801, 1120, 759}, {1120, 759, 1094, 712},
    {1094, 712, 1073, 663}, {1073, 663, 1057, 610}, {1057, 610, 1048, 555}, {1048, 555, 1045, 500},
    {1045, 500, 1048, 445}, {1048, 445, 1057, 390}, {1057, 390, 1073, 337}, {1073, 337, 1094, 288},
    {1094, 288, 1120, 241}, {1120, 241, 1152, 199}, {1152, 199, 1188, 163}, {1188, 163, 1227, 132},
    {1227, 132, 1270, 107}, {1270, 107, 1316, 89}, {1316, 89, 1362, 79}, {1362, 79, 1410, 75},
    {1410, 75, 1458, 79}, {1458, 79, 1504, 89}, {1504, 89, 1550, 107}, {1550, 107, 1592, 132},
    {1592, 132, 1632, 163}, {1632, 163, 1668, 199}, {1668, 199, 1700, 241}, {1700, 241, 1726, 287},
    {1726, 287, 1747, 337}, {1747, 337, 1763, 390}, {1763, 390, 1772, 445}, {1772, 445, 1775, 500},
    {2588, 181, 2561, 151}, {2561, 151, 2527, 125}, {2527, 125, 2488, 103}, {2488, 103, 2444, 88},
    {2444, 88, 2398, 78}, {2398, 78, 2350, 75}, {2350, 75, 2302, 78}, {2302, 78, 2256, 88},
    {2256, 88, 2212, 103}, {2212, 103, 2173, 125}, {2173, 125, 2139, 151}, {2139, 151, 2112, 181},
    {2112, 181, 2092, 215}, {2092, 215, 2079, 251}, {2079, 251, 2075, 288}, {2075, 288, 2079, 324},
    {2079, 324, 2092, 360}, {2092, 360, 2112, 394}, {2112, 394, 2139, 424}, {2139, 424, 2173, 450},
    {2173, 450, 2212, 472}, {2212, 472, 2256, 487}, {2256, 487, 2302, 497}, {2302, 497, 2350, 500},
    {2350, 500, 2398, 503}, {2398, 503, 2444, 513}, {2444, 513, 2488, 528}, {2488, 528, 2527, 550},
    {2527, 550, 2561, 576}, {2561, 576, 2588, 606}, {2588, 606, 2608, 640}, {2608, 640, 2621, 676},
    {2621, 676, 2625, 712}, {2625, 712, 2621, 749}, {2621, 749, 2608, 785}, {2608, 785, 2588, 819},
    {2588, 819, 2561, 849}, {2561, 849, 2527, 875}, {2527, 875, 2488, 897}, {2488, 897, 2444, 912},
    {2444, 912, 2398, 922}, {2398, 922, 2350, 925}, {2350, 925, 2302, 922}, {2302, 922, 2256, 912},
    {2256, 912, 2212, 897}, {2212, 897, 2173, 875}, {2173, 875, 2139, 849}, {2139, 849, 2112, 819},
};
static const struct { uint16_t first, count; int16_t x0, x1; } k_logo_letter[] = {
    {0, 4, 0, 820}, {4, 48, 970, 1850}, {52, 48, 2000, 2700},
};

static bool g_splash;                    // the splash is (or is to be) shown instead of the log
static int32_t g_lx, g_ly, g_lh, g_lw;   // logo box (pixels)
static int32_t g_bx, g_by, g_bw;         // progress bar
static constexpr int32_t BAR_H = 6;
static uint32_t g_prog, g_next = 150;    // progress and the next milestone, per mille
static int32_t g_shown = -1;             // bar length on screen
static int32_t g_seg16[sizeof k_logo_seg / sizeof k_logo_seg[0]][5]; // segments in 1/16 pixel, length

// The greeter's background: a vertical gradient from (22,42,70) to (52,104,156).
static uint32_t splash_bg(uint32_t y) {
    uint32_t d = g_h > 1 ? g_h - 1 : 1;
    uint32_t r = 22 + 30 * y / d, g = 42 + 62 * y / d, b = 70 + 86 * y / d;
    return r << 16 | g << 8 | b;
}

// bg moved towards white by a/255
static uint32_t whiten(uint32_t bg, uint32_t a) {
    uint32_t out = 0;
    for (int sh = 0; sh <= 16; sh += 8) {
        uint32_t c = bg >> sh & 0xFF;
        out |= (c + (255 - c) * a / 255) << sh;
    }
    return out;
}

static uint32_t isqrt(uint64_t v) {
    uint64_t r = 0, bit = 1ull << 62;
    while (bit > v) bit >>= 2;
    while (bit) {
        if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
        bit >>= 2;
    }
    return (uint32_t)r;
}

static void mark_dirty(uint32_t y0, uint32_t y1) {
    if (y0 < g_dirty0) g_dirty0 = y0;
    if (y1 > g_dirty1) g_dirty1 = y1 < g_h ? y1 : g_h;
}

// Coverage (0..255) of a pixel whose centre is d/16 pixel from a shape's edge line of half
// width hw/16: one pixel of anti-aliasing.
static uint32_t coverage(int64_t hw, int64_t d) {
    int64_t c = (hw + 8 - d) * 255 / 16;
    return c < 0 ? 0 : c > 255 ? 255 : (uint32_t)c;
}

static void splash_layout() {
    uint32_t sw = dev::display::mode().nscreens > 1 ? dev::display::mode().screens[0].w : g_w;
    g_lh = (int32_t)(g_h * 2 / 15);
    if (g_lh * LOGO_W / LOGO_H > (int32_t)sw * 3 / 4) g_lh = (int32_t)sw * 3 / 4 * LOGO_H / LOGO_W;
    g_lw = g_lh * LOGO_W / LOGO_H;
    g_lx = ((int32_t)sw - g_lw) / 2;
    g_ly = (int32_t)g_h * 2 / 5 - g_lh / 2;
    g_bw = (int32_t)sw * 3 / 10;
    g_bx = ((int32_t)sw - g_bw) / 2;
    g_by = g_ly + g_lh + g_lh * 2 / 3;
    for (size_t i = 0; i < sizeof k_logo_seg / sizeof k_logo_seg[0]; i++) {
        int32_t* s = g_seg16[i];
        for (int k = 0; k < 4; k++) s[k] = k_logo_seg[i][k] * g_lh * 16 / LOGO_H;
        int64_t ax = s[2] - s[0], ay = s[3] - s[1];
        s[4] = (int32_t)isqrt((uint64_t)(ax * ax + ay * ay));
    }
}

// Distance (1/16 pixel) from (x, y) to a segment.
static int64_t seg_dist(const int32_t* s, int64_t x, int64_t y) {
    int64_t ax = s[2] - s[0], ay = s[3] - s[1], qx = x - s[0], qy = y - s[1];
    int64_t dot = qx * ax + qy * ay;
    if (dot <= 0 || !s[4]) return isqrt((uint64_t)(qx * qx + qy * qy));
    if (dot >= ax * ax + ay * ay) {
        int64_t ex = x - s[2], ey = y - s[3];
        return isqrt((uint64_t)(ex * ex + ey * ey));
    }
    int64_t c = qx * ay - qy * ax;
    return (c < 0 ? -c : c) / s[4];
}

static void splash_logo() {
    int64_t hw = (int64_t)LOGO_STROKE * g_lh * 16 / (2 * LOGO_H);
    for (const auto& L : k_logo_letter) {
        int32_t x0 = L.x0 * g_lh / LOGO_H - 1, x1 = L.x1 * g_lh / LOGO_H + 2;
        for (int32_t y = -1; y < g_lh + 2; y++) {
            int32_t py = g_ly + y;
            if (py < 0 || py >= (int32_t)g_h) continue;
            uint32_t bg = splash_bg((uint32_t)py);
            for (int32_t x = x0; x < x1; x++) {
                int32_t px = g_lx + x;
                if (px < 0 || px >= (int32_t)g_w) continue;
                int64_t best = INT64_MAX;
                for (uint32_t i = L.first; i < L.first + L.count; i++) {
                    int64_t d = seg_dist(g_seg16[i], x * 16 + 8, y * 16 + 8);
                    if (d < best) best = d;
                }
                if (uint32_t a = coverage(hw, best)) g_fb[(uint32_t)py * g_pitch + (uint32_t)px] = whiten(bg, a);
            }
        }
    }
}

// The bar: a rounded track with the filled part (length g_shown) drawn over it.
static void splash_bar() {
    int64_t r = BAR_H * 8;   // radius, 1/16 pixel
    int32_t fill = g_shown < 0 ? 0 : g_shown;
    for (int32_t y = 0; y < BAR_H; y++) {
        int32_t py = g_by + y;
        if (py < 0 || py >= (int32_t)g_h) continue;
        uint32_t bg = splash_bg((uint32_t)py);
        int64_t dy = y * 16 + 8 - r;
        for (int32_t x = 0; x < g_bw; x++) {
            int32_t px = g_bx + x;
            if (px < 0 || px >= (int32_t)g_w) continue;
            int64_t cx = x * 16 + 8;
            auto cov = [&](int32_t len) -> uint32_t {   // capsule from 0 to len pixels
                if (len <= 0) return 0;
                int64_t e0 = r, e1 = (int64_t)len * 16 - r;
                if (e1 < e0) e1 = e0;
                int64_t dx = cx < e0 ? cx - e0 : cx > e1 ? cx - e1 : 0;
                if (cx > (int64_t)len * 16 + 16) return 0;
                return coverage(r, isqrt((uint64_t)(dx * dx + dy * dy)));
            };
            uint32_t track = cov(g_bw) * 50 / 255, bar = cov(fill) * 235 / 255;
            uint32_t a = bar > track ? bar : track;
            g_fb[(uint32_t)py * g_pitch + (uint32_t)px] = whiten(bg, a);
        }
    }
    mark_dirty(g_by < 0 ? 0 : (uint32_t)g_by, (uint32_t)(g_by + BAR_H));
}

static void bar_update() {
    if (!g_splash || !g_enabled) return;
    int32_t len = (int32_t)((int64_t)g_bw * g_prog / 1000);
    if (len == g_shown) return;
    g_shown = len;
    splash_bar();
}

static void splash_text(int32_t y, const char* s) {
    int32_t n = (int32_t)strlen(s);
    uint32_t sw = dev::display::mode().nscreens > 1 ? dev::display::mode().screens[0].w : g_w;
    int32_t x0 = ((int32_t)sw - n * 8) / 2;
    for (int32_t r = 0; r < 16; r++) {
        int32_t py = y + r;
        if (py < 0 || py >= (int32_t)g_h) continue;
        uint32_t fg = whiten(splash_bg((uint32_t)py), 150);
        for (int32_t i = 0; i < n; i++) {
            uint8_t bits = kern::g_font[(uint8_t)s[i] * 16 + r];
            for (int32_t b = 0; b < 8; b++) {
                int32_t px = x0 + i * 8 + b;
                if ((bits & (0x80 >> b)) && px >= 0 && px < (int32_t)g_w) g_fb[(uint32_t)py * g_pitch + (uint32_t)px] = fg;
            }
        }
    }
}

static void splash_draw() {
    splash_layout();
    for (uint32_t y = 0; y < g_h; y++) {
        uint32_t c = splash_bg(y);
        for (uint32_t x = 0; x < g_w; x++) g_fb[y * g_pitch + x] = c;
    }
    splash_logo();
    splash_text(g_by + BAR_H + 20, "version " MOS_VERSION);
    g_shown = -1;
    g_enabled = true;
    bar_update();
    if (g_shown < 0) splash_bar();
    mark_dirty(0, g_h);
}

// Log output while the splash is up: each line moves the bar a little towards the next
// milestone.
static void splash_putc(char c) {
    if (c != '\n' || g_prog >= g_next) return;
    g_prog += (g_next - g_prog + 11) / 12;
    bar_update();
}

static uint32_t g_req_done, g_req_next;
static void progress_locked() {
    if (g_req_done * 10 > g_prog) g_prog = g_req_done * 10;
    if (g_req_next * 10 > g_next) g_next = g_req_next * 10;
    if (g_prog > g_next) g_prog = g_next;
    bar_update();
}

void fbcon_progress(uint32_t done, uint32_t next) {
    if (!g_splash) return;
    g_req_done = done;
    g_req_next = next;
    kern::log_call_locked(progress_locked);
}

static void tick_locked() { splash_putc('\n'); }
void fbcon_progress_tick() {
    if (g_splash) kern::log_call_locked(tick_locked);
}

bool fbcon_splash_active() { return g_splash; }

static void putc(char c) {
    if (!g_enabled) return;
    if (g_splash) { splash_putc(c); return; }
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
    if (!g_splash) cursor_update();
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

static void on_panic();

void fbcon_init() {
    g_splash = !(kern::g_bootinfo.flags & MOS_BOOT_FLAG_NOSPLASH);
    kern::log_set_panic_hook(on_panic);
    dev::display::init_firmware();
    if (!attach()) return;
    for (uint32_t i = 0; i < g_cols * g_rows; i++) g_cells[i] = BLANK;
    if (g_splash) {
        splash_draw();
    } else {
        for (uint32_t y = 0; y < g_h; y++)
            for (uint32_t x = 0; x < g_w; x++) g_fb[y * g_pitch + x] = BG;
    }
    g_enabled = true;
    g_fb_seen = true;
    kern::log_set_sink_flush(flush);
    kern::log_set_sink(putc);
    flush();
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
    g_splash = false;   // the window system has the screen: boot is done
}

void fbcon_resume() {
    if (!g_fb || g_enabled) return;
    if (g_splash) {
        for (uint32_t i = 0; i < g_cols * g_rows; i++) g_cells[i] = BLANK;
        splash_draw();
        kern::log_set_sink(putc);
        flush();
        return;
    }
    fill_rows(0, g_rows);
    g_cx = g_cy = 0;
    g_curx = g_cury = -1;
    g_esc = 0;
    g_fgi = DEF_FGI;
    g_enabled = true;
    // Show what was logged while the window system had the screen (e.g. why it went away).
    kern::log_set_sink_replay(putc, g_rows > 4 ? g_rows / 2 : 1);
}

// The splash gives way to the log (the caller holds the display mode lock and nobody owns
// the screen).
void fbcon_splash_finish() {
    if (!g_splash) return;
    kern::log_set_sink(nullptr);
    g_splash = false;
    g_enabled = false;
    fbcon_resume();
}

// A kernel panic: show the log (and the panic message after it) instead of the splash.
static void on_panic() {
    if (!g_splash) return;
    g_splash = false;
    if (!g_fb) return;
    g_enabled = false;
    fbcon_resume();
}

} // namespace gui
