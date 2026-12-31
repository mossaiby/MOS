// Board detection and the board-specific pieces of boot (console, boot info).
#include "drivers/display.h"
#include "arch/arm/platform.h"
#include "arch/arm/fdt.h"
#include "arch/arch.h"
#include "mos_common.h"
#include "uefi_font.h"   // 8x16 console font, generated from DejaVu Sans Mono (shared with the UEFI loader)

namespace arch {

namespace {

bool root_compatible(const char* c) {
    fdt::Node root;
    return fdt::find_path("/", &root) && fdt::is_compatible(root, c);
}

// The console from /chosen stdout-path ("serial0:115200n8" or a full path).
bool stdout_node(fdt::Node* out) {
    fdt::Node chosen, aliases;
    if (!fdt::find_path("/chosen", &chosen)) return false;
    const char* sp = (const char*)fdt::prop(chosen, "stdout-path");
    if (!sp) sp = (const char*)fdt::prop(chosen, "linux,stdout-path");
    if (!sp) return false;
    char path[128];
    size_t i = 0;
    while (sp[i] && sp[i] != ':' && i + 1 < sizeof path) path[i] = sp[i], i++;
    path[i] = 0;
    if (path[0] != '/') {
        if (!fdt::find_path("/aliases", &aliases)) return false;
        const char* p = (const char*)fdt::prop(aliases, path);
        if (!p) return false;
        return fdt::find_path(p, out);
    }
    return fdt::find_path(path, out);
}

} // namespace

void platform_detect() {
    if (root_compatible("raspberrypi,3-model-b") || root_compatible("raspberrypi,3-model-b-plus") ||
        root_compatible("brcm,bcm2837"))
        g_board = Board::RaspberryPi3;
    else if (root_compatible("linux,dummy-virt"))
        g_board = Board::QemuVirt;
#if defined(__arm__)
    else if (root_compatible("sony,lt29i")) {
        g_board = Board::LT29i;
        lt29i_early();
    }
#endif

    fdt::Node n;
    bool have = stdout_node(&n);
    int kind = -1;
    if (have && fdt::is_compatible(n, "arm,pl011")) kind = UART_PL011;
    else if (have && fdt::is_compatible(n, "brcm,bcm2835-aux-uart")) kind = UART_MINI;
    if (kind < 0) {
        if (fdt::find_compatible("arm,pl011", 0, &n) && fdt::okay(n)) kind = UART_PL011;
        else if (fdt::find_compatible("brcm,bcm2835-aux-uart", 0, &n) && fdt::okay(n)) kind = UART_MINI;
    }
    uint64_t base, size;
    if (kind >= 0 && fdt::reg(n, 0, &base, &size)) {
        uart_early_init(base, kind);
        uart_set_irq(dt_irq(n, 0));
    }
}

void rpi_boot_info(mos_bootinfo* bi);
bool rpi_set_mode(uint32_t w, uint32_t h, dev::display::Mode* out);
bool ramfb_present();
bool ramfb_set_mode(uint32_t w, uint32_t h, dev::display::Mode* out);

const char* firmware_display_name() {
    if (g_board == Board::RaspberryPi3) return "rpi";
#if defined(__arm__)
    if (g_board == Board::LT29i) return "lt29i";
#endif
    return ramfb_present() ? "ramfb" : nullptr;
}

bool firmware_set_mode(uint32_t w, uint32_t h, dev::display::Mode* out) {
    if (g_board == Board::RaspberryPi3) return rpi_set_mode(w, h, out);
#if defined(__arm__)
    if (g_board == Board::LT29i) return lt29i_set_mode(w, h, out);
#endif
    return ramfb_set_mode(w, h, out);
}

// A firmware framebuffer that needs a flush (the LT29i, turned sideways), or null.
firmware_flush_fn firmware_flush() {
#if defined(__arm__)
    if (g_board == Board::LT29i) return lt29i_flush;
#endif
    return nullptr;
}

// A hardware pointer over the firmware framebuffer (the LT29i's MDP), if any.
void firmware_cursor(dev::display::Driver* d) {
#if defined(__arm__)
    if (g_board == Board::LT29i) {
        d->cursor_image = lt29i_cursor_image;
        d->cursor_move = lt29i_cursor_move;
    }
#else
    (void)d;
#endif
}

void platform_boot_info(mos_bootinfo* bi) {
    bi->font_addr = (uint64_t)mos_font8x16;
    if (g_board == Board::RaspberryPi3) rpi_boot_info(bi);
    else ramfb_boot_info(bi);
}

// GIC: <type num flags> (type 0 SPI, 1 PPI). BCM2835 ARM controller: <bank irq>.
// BCM2836 local controller: <irq flags>.
int dt_irq(const fdt::Node& node, int i) {
    uint32_t cells[4];
    int n = fdt::irq_cells(node, i, cells, 4);
    if (n <= 0) return -1;
    fdt::Node parent;
    if (fdt::interrupt_parent(node, &parent) &&
        (fdt::is_compatible(parent, "brcm,bcm2836-l1-intc") || fdt::is_compatible(parent, "brcm,bcm2836-armctrl-ic") ||
         fdt::is_compatible(parent, "brcm,bcm2835-armctrl-ic")))
        return bcm_dt_irq(parent, cells, n);
    if (n >= 3) return cells[0] == 0 ? (int)cells[1] + 32 : cells[0] == 1 ? (int)cells[1] + 16 : -1;
    return -1;
}

} // namespace arch
