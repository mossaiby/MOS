// Display driver selection and the current mode (see display.h).
#include "drivers/display.h"
#include "core/kernel.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"
#include <mos/syscall.h>
#if defined(MOS_ARM)
#include "arch/arm/platform.h"
#endif

namespace dev::display {

static Mode g_mode;
static const Driver* g_driver;
static Driver g_firmware;               // the firmware framebuffer as a driver
static uint32_t g_pref_w, g_pref_h;

static const mos_display_mode k_modes[] = {
    {640, 480},   {800, 600},   {1024, 768},  {1152, 864},  {1280, 720},  {1280, 800},  {1280, 1024},
    {1366, 768},  {1440, 900},  {1600, 900},  {1600, 1200}, {1680, 1050}, {1920, 1080}, {1920, 1200},
    {2560, 1440}, {2560, 1600},
};

#if !defined(MOS_ARM)
} // namespace dev::display
namespace arch {
const char* firmware_display_name() { return nullptr; }   // GOP / VBE: the boot mode stays
bool firmware_set_mode(uint32_t, uint32_t, dev::display::Mode*) { return false; }
firmware_flush_fn firmware_flush() { return nullptr; }
void firmware_cursor(dev::display::Driver*) {}
}
namespace dev::display {
#endif

static bool firmware_set_mode(uint32_t w, uint32_t h, Mode* out) { return arch::firmware_set_mode(w, h, out); }

// One output showing all of it unless the driver said otherwise.
static void whole_screen(Mode& m) {
    if (m.nscreens) return;
    m.nscreens = 1;
    m.screens[0] = {0, 0, m.width, m.height};
}

void init_firmware() {
    auto& bi = kern::g_bootinfo;
    if (!bi.fb_addr || bi.fb_bpp != 32) return;
    g_mode.phys = bi.fb_addr;
    g_mode.width = bi.fb_width;
    g_mode.height = bi.fb_height;
    g_mode.pitch = bi.fb_pitch;
    g_mode.cache_bits = mm::framebuffer_cache_bits();
    g_mode.kernel = (uint32_t*)mm::map_framebuffer(bi.fb_addr, (uint64_t)bi.fb_pitch * bi.fb_height);
    whole_screen(g_mode);
    const char* fw = arch::firmware_display_name();
    g_firmware.name = fw ? fw : bi.firmware == MOS_FIRMWARE_UEFI ? "gop" : bi.firmware == MOS_FIRMWARE_BIOS ? "vbe" : "fb";
    if (fw) {
        g_firmware.max_w = g_mode.width > 1920 ? g_mode.width : 1920;   // a phone boots 720x1280
        g_firmware.max_h = g_mode.height > 1200 ? g_mode.height : 1200;
        g_firmware.set_mode = firmware_set_mode;
        g_firmware.flush = arch::firmware_flush();
        arch::firmware_cursor(&g_firmware);
    } else {
        g_firmware.max_w = g_mode.width;
        g_firmware.max_h = g_mode.height;
    }
    g_driver = &g_firmware;
}

bool probe() {
    // A Bochs VGA that scans the firmware framebuffer out first (with two display devices,
    // stay on the one in use), then virtio-gpu, then a Bochs VGA the firmware did not use.
    const Driver* before = g_driver;
    if (!bochs_probe(false) && !virtio_gpu_probe()) bochs_probe(true);
    if (g_driver) {
        char screens[16] = "";
        if (g_mode.nscreens > 1) kern::ksnprintf(screens, sizeof screens, ", %u screens", g_mode.nscreens);
        LOG("display", "%s, %ux%u%s%s%s", g_driver->name, g_mode.width, g_mode.height, screens,
            g_driver->flush ? ", flushed" : "", g_driver->cursor_image ? ", hardware cursor" : "");
    }
    return g_driver != before;
}

void register_driver(const Driver* d, const Mode& m) {
    g_driver = d;
    g_mode = m;
    whole_screen(g_mode);
}

bool present() { return g_driver && g_mode.kernel; }
const Mode& mode() { return g_mode; }
const char* driver_name() { return g_driver ? g_driver->name : "none"; }

static bool g_touch;
void set_touch() { g_touch = true; }

uint32_t flags() {
    if (!g_driver) return 0;
    return (g_driver->cursor_image ? MOS_DISPLAY_HW_CURSOR : 0u) | (g_driver->flush ? MOS_DISPLAY_FLUSH : 0u) |
           (g_driver->set_mode ? MOS_DISPLAY_MODESET : 0u) | (g_touch ? MOS_DISPLAY_TOUCH : 0u);
}

int modes(mos_display_mode* out, int max) {
    if (!g_driver) return 0;
    int n = 0;
    auto add = [&](uint32_t w, uint32_t h) {
        for (int i = 0; i < n; i++)
            if (out[i].width == w && out[i].height == h) return;
        if (n < max) out[n++] = {(uint16_t)w, (uint16_t)h};
    };
    if (!g_driver->set_mode) {
        add(g_mode.width, g_mode.height);
        return n;
    }
    for (auto& m : k_modes)
        if (m.width <= g_driver->max_w && m.height <= g_driver->max_h) add(m.width, m.height);
    add(g_mode.width, g_mode.height);
    if (g_pref_w && g_pref_w <= g_driver->max_w && g_pref_h <= g_driver->max_h) add(g_pref_w, g_pref_h);
    // by area, then width
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0; j--) {
            auto& a = out[j - 1];
            auto& b = out[j];
            uint32_t aa = (uint32_t)a.width * a.height, ba = (uint32_t)b.width * b.height;
            if (aa < ba || (aa == ba && a.width <= b.width)) break;
            mos_display_mode t = a;
            a = b;
            b = t;
        }
    return n;
}

void preferred(uint32_t* w, uint32_t* h) {
    *w = g_pref_w;
    *h = g_pref_h;
}

void set_preferred(uint32_t w, uint32_t h) {
    g_pref_w = w;
    g_pref_h = h;
}

void info(mos_display_info* out) {
    memset(out, 0, sizeof *out);
    strncpy(out->driver, driver_name(), sizeof out->driver - 1);
    if (!present()) return;
    out->width = g_mode.width;
    out->height = g_mode.height;
    out->pitch = g_mode.pitch;
    out->flags = flags();
    out->preferred_w = g_pref_w;
    out->preferred_h = g_pref_h;
    out->nmodes = (uint32_t)modes(out->modes, MOS_DISPLAY_MAX_MODES);
    out->nscreens = g_mode.nscreens;
    for (uint32_t i = 0; i < g_mode.nscreens; i++) {
        auto& s = g_mode.screens[i];
        out->screens[i] = {(int32_t)s.x, (int32_t)s.y, s.w, s.h};
    }
}

int check_mode(uint32_t w, uint32_t h) {
    if (!g_driver) return -MOS_ENODEV;
    if (!g_driver->set_mode) return -MOS_EOPNOTSUPP;
    if (w < 320 || h < 200 || w > g_driver->max_w || h > g_driver->max_h || (w & 7)) return -MOS_EINVAL;
    return 0;
}

static bool g_stale;
void mode_stale() { g_stale = true; }

int set_mode(uint32_t w, uint32_t h) {
    if (!g_driver) return -MOS_ENODEV;
    if (w == g_mode.width && h == g_mode.height && !g_stale) return 0;
    g_stale = false;
    if (int c = check_mode(w, h); c < 0) return c;
    Mode m = g_mode;
    m.nscreens = 0;
    if (!g_driver->set_mode(w, h, &m)) return -MOS_EINVAL;
    whole_screen(m);
    g_mode = m;
    LOG("display", "mode %ux%u", w, h);
    return 0;
}

void poll() {
    if (g_driver && g_driver->poll) g_driver->poll();
}

void flush(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!g_driver || !g_driver->flush) return;
    if (x >= g_mode.width || y >= g_mode.height) return;
    if (w > g_mode.width - x) w = g_mode.width - x;
    if (h > g_mode.height - y) h = g_mode.height - y;
    if (w && h) g_driver->flush(x, y, w, h);
}

bool cursor_image(const uint32_t* argb, int hot_x, int hot_y) {
    return g_driver && g_driver->cursor_image && g_driver->cursor_image(argb, hot_x, hot_y);
}

void cursor_move(int x, int y, bool visible) {
    if (g_driver && g_driver->cursor_move) g_driver->cursor_move(x, y, visible);
}

const char* kernel_args() {
#if defined(MOS_ARM)
    return arch::boot_args();
#else
    return "";
#endif
}

static void (*g_request_hook)(uint32_t, uint32_t);
void set_request_hook(void (*fn)(uint32_t, uint32_t)) { g_request_hook = fn; }

void request_mode(uint32_t w, uint32_t h) {
    if (g_request_hook) g_request_hook(w, h);
    else set_mode(w, h);
}

void parse_video_arg(const char* p, uint32_t* w, uint32_t* h) {
    *w = *h = 0;
    while (p && (p = strstr(p, "video=")) != nullptr) {
        p += 6;
        uint32_t a = 0, b = 0;
        while (*p >= '0' && *p <= '9') a = a * 10 + (uint32_t)(*p++ - '0');
        if (*p++ != 'x') continue;
        while (*p >= '0' && *p <= '9') b = b * 10 + (uint32_t)(*p++ - '0');
        if (a >= 320 && b >= 200 && a <= 3840 && b <= 2160) {
            *w = a;
            *h = b;
        }
    }
}

} // namespace dev::display
