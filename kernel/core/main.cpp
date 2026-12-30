// MOS kernel entry (C++).
#include <mos/bootinfo.h>
#include "core/log.h"
#include "core/version.h"
#include "core/kernel.h"
#include "core/ktest.h"
#include "core/time.h"
#include "arch/arch.h"
#include "mm/mm.h"
#include "gui/fbcon.h"
#include "mos_common.h"

extern "C" void (*__init_array_start[])();
extern "C" void (*__init_array_end[])();

namespace kern {
mos_bootinfo g_bootinfo;          // copy of the boot info (low memory is reclaimed later)
mos_e820_entry g_mmap[512];
uint8_t g_font[4096];
[[noreturn]] void kernel_main_late(); // core/init.cpp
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

// A board without a console may report boot progress another way (the LT29i: a short buzz)
namespace arch { [[gnu::weak]] void boot_stage(int) {} }

extern "C" [[noreturn]] void kmain(uint64_t bootinfo_phys) {
    using namespace kern;
    log_init();
    kprintf("\nMOS %s (%s) kernel starting\n", MOS_VERSION, arch::NAME);

    // Low memory is still identity mapped by stage 2: copy what we need.
    auto* bi = reinterpret_cast<mos_bootinfo*>(bootinfo_phys);
    if (bi->magic != MOS_BOOTINFO_MAGIC || bi->version < 1 || bi->version > MOS_BOOTINFO_VERSION)
        panic("bad boot info (magic %x version %u)", bi->magic, bi->version);
    g_bootinfo = *bi;
    if (bi->version < 2) { // v1 (BIOS stage 2): fields after font_addr do not exist
        g_bootinfo.rsdp = 0;
        g_bootinfo.firmware = MOS_FIRMWARE_BIOS;
    }
    if (bi->version < 3) { // v3 (UEFI loader): AP start-up page and RAM disk
        g_bootinfo.ap_trampoline = 0;
        g_bootinfo.ramdisk_addr = 0;
        g_bootinfo.ramdisk_size = 0;
    }
    uint32_t n = bi->mmap_count > 512 ? 512 : bi->mmap_count;
    auto* src = reinterpret_cast<mos_e820_entry*>(bi->mmap_addr);
    for (uint32_t i = 0; i < n; i++) g_mmap[i] = src[i];
    g_bootinfo.mmap_count = n;
    if (bi->font_addr) memcpy(g_font, reinterpret_cast<void*>(bi->font_addr), sizeof g_font);

    run_global_ctors();
    arch::boot_stage(1);

    LOG("boot", "%s boot, kernel phys %lx-%lx, flags %x", g_bootinfo.firmware == MOS_FIRMWARE_UEFI ? "UEFI"
                                              : g_bootinfo.firmware == MOS_FIRMWARE_DT ? "device-tree" : "BIOS",
        g_bootinfo.kernel_start, g_bootinfo.kernel_end, g_bootinfo.flags);
    for (uint32_t i = 0; i < n; i++)
        LOG("boot", "e820 %016lx-%016lx %s", g_mmap[i].base, g_mmap[i].base + g_mmap[i].length,
            e820_name(g_mmap[i].type));

    // Memory
    mm::kaslr_regions_init();
    mm::pmm_init();
    arch::boot_stage(2);
    mm::vmm_init();
    mm::heap_init();
    arch::boot_stage(3);

    // CPU tables and interrupts
    arch::cpu_init_bsp();

    gui::fbcon_init();
    if (g_bootinfo.fb_addr)
        LOG("boot", "framebuffer %lx %ux%u pitch %u bpp %u", g_bootinfo.fb_addr, g_bootinfo.fb_width,
            g_bootinfo.fb_height, g_bootinfo.fb_pitch, g_bootinfo.fb_bpp);

    arch::platform_init();
    arch::boot_stage(4);
    gui::fbcon_progress(20, 35);
    time_init();
    arch::sti();
    arch::boot_stage(5);
    LOG("boot", "interrupts enabled");

    if (test_mode() && ktest_run_all("early") != 0) panic("early kernel tests failed");

    kernel_main_late();
}
