// QEMU "ramfb" display for the virt machine (-device ramfb): the guest picks a buffer in its
// own RAM and announces it by writing a RAMFBCfg to the fw_cfg file "etc/ramfb" with the
// fw_cfg DMA interface (QEMU docs/specs/fw_cfg.rst). Runs while the boot info is built, so the
// framebuffer is known from the first kernel message on, exactly like a UEFI GOP buffer.
#include <mos/bootinfo.h>
#include "arch/arch.h"
#include "arch/aarch64/fdt.h"
#include "arch/aarch64/platform.h"
#include "mm/mm.h"
#include "drivers/display.h"
#include "mos_common.h"

namespace arch {
namespace {

// fw_cfg MMIO: data at +0, selector (16-bit big-endian) at +8, DMA address (64-bit BE) at +16
constexpr uint16_t SEL_SIGNATURE = 0x0000, SEL_ID = 0x0001, SEL_FILE_DIR = 0x0019;
constexpr uint32_t DMA_ERROR = 1, DMA_SELECT = 8, DMA_WRITE = 16;

struct [[gnu::packed]] DmaAccess {
    uint32_t control, length;
    uint64_t address;
};
struct [[gnu::packed]] RamfbCfg {
    uint64_t addr;
    uint32_t fourcc, flags, width, height, stride;
};

volatile uint8_t* g_fw;
uint64_t g_fw_phys;      // fw_cfg registers, for the runtime mapping
uint16_t g_key;          // "etc/ramfb"
uint64_t g_buf_phys;     // the buffer from mode changes (the boot one is never freed)
size_t g_buf_pages;

uint16_t be16(uint16_t v) { return __builtin_bswap16(v); }
uint32_t be32(uint32_t v) { return __builtin_bswap32(v); }
uint64_t be64(uint64_t v) { return __builtin_bswap64(v); }

void select(uint16_t key) { *(volatile uint16_t*)(g_fw + 8) = be16(key); }
void read_bytes(void* out, size_t n) {
    for (size_t i = 0; i < n; i++) ((uint8_t*)out)[i] = g_fw[0];
}

bool dma_write(uint16_t key, const void* buf, uint32_t len) {
    static DmaAccess acc __attribute__((aligned(16)));
    acc.control = be32(((uint32_t)key << 16) | DMA_SELECT | DMA_WRITE);
    acc.length = be32(len);
    acc.address = be64(mm::kernel_virt_to_phys(buf));
    asm volatile("dsb sy" ::: "memory");
    uint64_t a = mm::kernel_virt_to_phys(&acc);
    *(volatile uint32_t*)(g_fw + 16) = be32((uint32_t)(a >> 32));
    *(volatile uint32_t*)(g_fw + 20) = be32((uint32_t)a);   // the low half starts the transfer
    for (int i = 0; i < 1000000; i++) {
        uint32_t c = be32(*(volatile uint32_t*)&acc.control);
        if (!(c & ~DMA_ERROR)) return !(c & DMA_ERROR);
        pause();
    }
    return false;
}

// "video=WxH" on the kernel command line, else 1024x768
void wanted_mode(uint32_t* w, uint32_t* h) {
    *w = 1024;
    *h = 768;
    const char* p = boot_args();
    while ((p = strstr(p, "video=")) != nullptr) {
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

} // namespace

bool ramfb_boot_info(mos_bootinfo* bi) {
    fdt::Node n;
    uint64_t base, size;
    if (!fdt::find_compatible("qemu,fw-cfg-mmio", 0, &n) || !fdt::reg(n, 0, &base, &size)) return false;
    g_fw = (volatile uint8_t*)early_scratch_map(base);
    char sig[4];
    select(SEL_SIGNATURE);
    read_bytes(sig, 4);
    uint32_t id = 0;
    select(SEL_ID);
    read_bytes(&id, 4);   // little-endian
    if (memcmp(sig, "QEMU", 4) || !(id & 2)) return false;   // bit 1: DMA interface
    uint32_t count;
    select(SEL_FILE_DIR);
    read_bytes(&count, 4);
    count = be32(count);
    uint16_t key = 0;
    for (uint32_t i = 0; i < count && i < 256; i++) {
        struct [[gnu::packed]] { uint32_t size; uint16_t select, reserved; char name[56]; } f;
        read_bytes(&f, sizeof f);
        if (!strcmp(f.name, "etc/ramfb")) key = be16(f.select);
    }
    if (!key) return false;   // no -device ramfb
    uint32_t w, h;
    wanted_mode(&w, &h);
    uint32_t stride = w * 4;
    uint64_t fb = platform_steal((uint64_t)stride * h, 2 * 1024 * 1024);
    if (!fb) return false;
    static RamfbCfg cfg;
    cfg.addr = be64(fb);
    cfg.fourcc = be32(0x34325258);   // DRM_FORMAT_XRGB8888 ("XR24"): B, G, R, X in memory
    cfg.flags = 0;
    cfg.width = be32(w);
    cfg.height = be32(h);
    cfg.stride = be32(stride);
    if (!dma_write(key, &cfg, sizeof cfg)) return false;
    bi->fb_addr = fb;
    bi->fb_width = w;
    bi->fb_height = h;
    bi->fb_pitch = stride;
    bi->fb_bpp = 32;
    g_fw_phys = base;
    g_key = key;
    return true;
}

bool ramfb_present() { return g_key != 0; }

// A new buffer of the new size, announced like the first one. QEMU (and OVMF's ramfb driver,
// which changes modes the same way) take a new RAMFBCfg at any time.
bool ramfb_set_mode(uint32_t w, uint32_t h, dev::display::Mode* out) {
    if (!g_key) return false;
    g_fw = (volatile uint8_t*)mm::map_mmio(g_fw_phys, 0x1000);
    uint32_t stride = w * 4;
    size_t pages = mm::align_up((uint64_t)stride * h, mm::PAGE_SIZE) / mm::PAGE_SIZE;
    uint64_t fb = mm::alloc_pages(pages);
    if (!fb) return false;
    static RamfbCfg cfg;
    cfg.addr = be64(fb);
    cfg.fourcc = be32(0x34325258);
    cfg.flags = 0;
    cfg.width = be32(w);
    cfg.height = be32(h);
    cfg.stride = be32(stride);
    if (!dma_write(g_key, &cfg, sizeof cfg)) {
        mm::free_pages(fb, pages);
        return false;
    }
    if (g_buf_phys) mm::free_pages(g_buf_phys, g_buf_pages);
    g_buf_phys = fb;
    g_buf_pages = pages;
    out->phys = fb;
    out->width = w;
    out->height = h;
    out->pitch = stride;
    out->cache_bits = 0;   // ordinary RAM, like the kernel's direct map of it
    out->kernel = mm::phys_to_virt<uint32_t>(fb);
    return true;
}

} // namespace arch
