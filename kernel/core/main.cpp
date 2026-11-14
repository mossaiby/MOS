// MOS kernel entry (C++).
#include <mos/bootinfo.h>
#include "core/log.h"
#include "core/version.h"
#include "arch/x86_64/cpu.h"

extern "C" void (*__init_array_start[])();
extern "C" void (*__init_array_end[])();

namespace kern {
mos_bootinfo g_bootinfo;          // copy of the boot info (low memory is reclaimed later)
mos_e820_entry g_mmap[128];
}

static void run_global_ctors() {
    for (auto* f = __init_array_start; f != __init_array_end; f++) (*f)();
}

static const char* e820_name(uint32_t t) {
    switch (t) {
    case MOS_E820_USABLE: return "usable";
    case MOS_E820_RESERVED: return "reserved";
    case MOS_E820_ACPI_RECLAIM: return "acpi-reclaim";
    case MOS_E820_ACPI_NVS: return "acpi-nvs";
    case MOS_E820_BAD: return "bad";
    default: return "unknown";
    }
}

extern "C" [[noreturn]] void kmain(uint64_t bootinfo_phys) {
    using namespace kern;
    log_init();
    kprintf("\nMOS %s (x86_64) kernel starting\n", MOS_VERSION);

    // Low memory is identity mapped by stage 2 at this point.
    auto* bi = reinterpret_cast<mos_bootinfo*>(bootinfo_phys);
    if (bi->magic != MOS_BOOTINFO_MAGIC || bi->version != MOS_BOOTINFO_VERSION)
        panic("bad boot info (magic %x version %u)", bi->magic, bi->version);
    g_bootinfo = *bi;
    uint32_t n = bi->mmap_count > 128 ? 128 : bi->mmap_count;
    auto* src = reinterpret_cast<mos_e820_entry*>(bi->mmap_addr);
    for (uint32_t i = 0; i < n; i++) g_mmap[i] = src[i];
    g_bootinfo.mmap_count = n;

    run_global_ctors();

    LOG("boot", "kernel phys %lx-%lx, boot drive %x", g_bootinfo.kernel_start, g_bootinfo.kernel_end,
        g_bootinfo.boot_drive);
    for (uint32_t i = 0; i < n; i++)
        LOG("boot", "e820 %016lx-%016lx %s", g_mmap[i].base, g_mmap[i].base + g_mmap[i].length,
            e820_name(g_mmap[i].type));
    if (g_bootinfo.fb_addr)
        LOG("boot", "framebuffer %lx %ux%u pitch %u bpp %u", g_bootinfo.fb_addr, g_bootinfo.fb_width,
            g_bootinfo.fb_height, g_bootinfo.fb_pitch, g_bootinfo.fb_bpp);
    else
        LOG("boot", "no framebuffer (text mode)");

    kprintf("MOS: boot OK\n");
    if (g_bootinfo.flags & 1) qemu_exit(0); // test mode: success
    arch::halt_forever();
}
