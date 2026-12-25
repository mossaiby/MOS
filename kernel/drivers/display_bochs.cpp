// Bochs / QEMU standard VGA (PCI 1234:1111: QEMU's "-vga std" and "bochs-display"): the
// VBE "dispi" registers set any resolution in the video memory behind BAR 0. The registers
// are 16 bits wide at BAR 2 + 0x500; the VGA attribute port at BAR 2 + 0x400 unblanks the
// screen after a mode change (std VGA only; bochs-display has no VGA part).
#include "drivers/display.h"
#include "drivers/pci.h"
#include "core/kernel.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace dev::display {
namespace {

enum : uint16_t { ID = 0, XRES, YRES, BPP, ENABLE, BANK, VIRT_WIDTH, VIRT_HEIGHT, X_OFFSET, Y_OFFSET, VIDEO_MEMORY_64K };
constexpr uint16_t ENABLED = 0x01, LFB = 0x40;

volatile uint8_t* g_mmio;
uint64_t g_vram_phys, g_vram_size;
uint32_t* g_vram;
bool g_vga;

uint16_t rd(uint16_t reg) { return *(volatile uint16_t*)(g_mmio + 0x500 + reg * 2); }
void wr(uint16_t reg, uint16_t v) { *(volatile uint16_t*)(g_mmio + 0x500 + reg * 2) = v; }

bool set_mode(uint32_t w, uint32_t h, Mode* out) {
    if ((uint64_t)w * h * 4 > g_vram_size) return false;
    wr(ENABLE, 0);
    wr(BPP, 32);
    wr(XRES, (uint16_t)w);
    wr(YRES, (uint16_t)h);
    wr(BANK, 0);
    wr(VIRT_WIDTH, (uint16_t)w);
    wr(VIRT_HEIGHT, (uint16_t)h);
    wr(X_OFFSET, 0);
    wr(Y_OFFSET, 0);
    wr(ENABLE, ENABLED | LFB);
    if (g_vga) g_mmio[0x400] = 0x20;   // attribute controller: palette address source (unblank)
    if (rd(XRES) != w || rd(YRES) != h || rd(BPP) != 32) return false;
    out->phys = g_vram_phys;
    out->width = w;
    out->height = h;
    out->pitch = (uint32_t)rd(VIRT_WIDTH) * 4;
    out->cache_bits = mm::framebuffer_cache_bits();
    out->kernel = g_vram;
    return true;
}

Driver g_drv = {"bochs", 0, 0, set_mode, nullptr, nullptr, nullptr, nullptr};

} // namespace

bool bochs_probe(bool foreign) {
    const pci::Device* d = pci::find(0x1234, 0x1111);
    if (!d) return false;
    uint64_t vram = pci::bar_address(*d, 0), regs = pci::bar_address(*d, 2);
    if (!vram || !regs || (d->bar[2] & 1)) return false;
    auto& bi = kern::g_bootinfo;
    bool fw = bi.fb_addr && bi.fb_bpp == 32;
    if (!g_mmio) {
        pci::enable_bus_master(*d);   // memory space on
        g_mmio = (volatile uint8_t*)mm::map_mmio(regs, 0x1000);
    }
    uint16_t id = rd(ID);
    if (id < 0xB0C0 || id > 0xB0CF) return false;
    g_vram_size = rd(VIDEO_MEMORY_64K) ? (uint64_t)rd(VIDEO_MEMORY_64K) << 16 : 16u << 20;
    bool owner = fw && bi.fb_addr >= vram && bi.fb_addr < vram + g_vram_size;
    if (fw && !owner && !foreign) return false;   // the screen in use is another device's
    g_vram_phys = vram;
    g_vga = d->class_code == 0x03 && d->subclass == 0x00;
    g_vram = (uint32_t*)mm::map_framebuffer(vram, g_vram_size);
    g_drv.max_w = 2560;
    g_drv.max_h = 1600;
    while ((uint64_t)g_drv.max_w * g_drv.max_h * 4 > g_vram_size) {
        g_drv.max_w = g_drv.max_w * 3 / 4 & ~7u;
        g_drv.max_h = g_drv.max_h * 3 / 4;
    }
    Mode m{};
    if (owner && bi.fb_addr == vram) {   // keep what the firmware set up: no flash on the screen
        m.phys = vram;
        m.width = bi.fb_width;
        m.height = bi.fb_height;
        m.pitch = bi.fb_pitch;
        m.cache_bits = mm::framebuffer_cache_bits();
        m.kernel = g_vram;
    } else {
        uint32_t w = fw ? bi.fb_width : 1024, h = fw ? bi.fb_height : 768;
        if (!set_mode(w, h, &m) && !set_mode(1024, 768, &m)) return false;
    }
    LOG("display", "bochs dispi %x, %lu MiB video memory at %lx", id, g_vram_size >> 20, vram);
    register_driver(&g_drv, m);
    return true;
}

} // namespace dev::display
