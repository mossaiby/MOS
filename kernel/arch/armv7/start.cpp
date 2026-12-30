// ARMv7 boot: turn the device tree into the MOS boot info (memory map, RAM disk, flags),
// set up the early console, then enter the generic kmain. A loader that passes ATAGs instead
// (the LT29i's) gets the built-in tree of that board for the devices, and the ATAGs give the
// memory map, the command line and the RAM disk. Runs on the boot page tables:
// only the 1 GiB of RAM holding the kernel is mapped (direct map), plus the kernel image. RAM
// outside that GiB is left out of the memory map (the kernel has no highmem).
#include <mos/bootinfo.h>
#include "arch/arch.h"
#include "arch/arm/fdt.h"
#include "arch/arm/platform.h"
#include "mm/mm.h"
#include "mos_common.h"

extern "C" char __kernel_start[], __kernel_end[];
extern "C" uint64_t boot_l2_k[512];
extern "C" uint32_t boot_l1_sd[4096];
extern "C" uint32_t g_short_pt;

namespace {
// Without LPAE the hardware walks boot_l1_sd: map the 2 MiB block as two device sections there too.
void early_sd_block(uint32_t va, uint64_t phys) {
    if (!g_short_pt) return;
    constexpr uint32_t SECT_DEVICE = 0x416;   // AP[0] | XN | B | section
    uint32_t pa = (uint32_t)phys & ~0x1FFFFFu;
    __atomic_store_n(&boot_l1_sd[va >> 20], pa | SECT_DEVICE, __ATOMIC_RELAXED);
    __atomic_store_n(&boot_l1_sd[(va >> 20) + 1], (pa + 0x100000) | SECT_DEVICE, __ATOMIC_RELAXED);
}
} // namespace
extern "C" [[noreturn]] void kmain(uint64_t bootinfo);
extern "C" const uint8_t mos_lt29i_dtb[];

namespace arch {

uint64_t g_dtb_phys;
static mos_bootinfo g_bi;
static mos_e820_entry g_map[128];
static uint32_t g_map_n;

namespace {

struct Range { uint64_t base, end; };
Range g_ram[16], g_resv[32];
int g_ram_n, g_resv_n;

void add_ram(uint64_t b, uint64_t s) {
    uint64_t e = b + s;
    if (b < mm::g_direct_phys) b = mm::g_direct_phys;
    if (e > mm::direct_map_end_phys()) e = mm::direct_map_end_phys();
    if (e > b && g_ram_n < 16) g_ram[g_ram_n++] = {b, e};
}
void add_resv(uint64_t b, uint64_t e) {
    if (e > b && g_resv_n < 32) g_resv[g_resv_n++] = {mm::align_down(b, mm::PAGE_SIZE), mm::align_up(e, mm::PAGE_SIZE)};
}
void add_entry(uint64_t b, uint64_t e, uint32_t type) {
    if (e <= b || g_map_n >= 128) return;
    g_map[g_map_n++] = {b, e - b, type, 1};
}

template <typename T> void sort(T* a, int n) {
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && a[j].base < a[j - 1].base; j--) {
            T t = a[j];
            a[j] = a[j - 1];
            a[j - 1] = t;
        }
}

// RAM minus the reserved ranges -> usable entries; the reserved ranges -> reserved entries.
void build_map() {
    sort(g_ram, g_ram_n);
    sort(g_resv, g_resv_n);
    for (int i = 0; i < g_ram_n; i++) {
        uint64_t cur = mm::align_up(g_ram[i].base, mm::PAGE_SIZE), end = mm::align_down(g_ram[i].end, mm::PAGE_SIZE);
        for (int j = 0; j < g_resv_n && cur < end; j++) {
            if (g_resv[j].end <= cur || g_resv[j].base >= end) continue;
            add_entry(cur, g_resv[j].base, MOS_E820_USABLE);
            if (g_resv[j].end > cur) cur = g_resv[j].end;
        }
        add_entry(cur, end, MOS_E820_USABLE);
    }
    for (int j = 0; j < g_resv_n; j++) add_entry(g_resv[j].base, g_resv[j].end, MOS_E820_RESERVED);
}

uint64_t prop_addr(const fdt::Node& n, const char* name, bool* ok) {
    uint32_t len;
    const void* p = fdt::prop(n, name, &len);
    *ok = p && (len == 4 || len == 8);
    return *ok ? fdt::cells(p, (int)(len / 4)) : 0;
}

bool has_word(const char* s, const char* w) {
    size_t wl = strlen(w);
    for (const char* p = s; *p;) {
        while (*p == ' ') p++;
        const char* e = p;
        while (*e && *e != ' ') e++;
        if ((size_t)(e - p) == wl && !memcmp(p, w, wl)) return true;
        p = e;
    }
    return false;
}

// ATAGs (Linux Documentation/arm/Booting): a list of {size in words, tag, data} after ATAG_CORE
constexpr uint32_t ATAG_CORE = 0x54410001, ATAG_INITRD2 = 0x54420005,
                   ATAG_CMDLINE = 0x54410009;
bool g_atags;                 // the loader passed ATAGs
char g_cmdline[1024];         // their command line
uint64_t g_initrd_start, g_initrd_size;

bool is_atag_list(uint64_t phys) {
    if (phys < mm::g_direct_phys || phys + 8 > mm::boot_map_end()) return false;
    const uint32_t* p = (const uint32_t*)mm::boot_phys_to_virt(phys);
    return p[1] == ATAG_CORE && (p[0] == 2 || p[0] == 5);
}

void scan_atags(uint64_t phys) {
    for (int n = 0; n < 64; n++) {
        if (phys + 8 > mm::boot_map_end()) break;
        const uint32_t* p = (const uint32_t*)mm::boot_phys_to_virt(phys);
        uint32_t words = p[0], tag = p[1];
        if (words < 2 || words > 4096 || phys + words * 4ull > mm::boot_map_end()) break;   // ATAG_NONE ends it
        if (tag == ATAG_INITRD2 && words >= 4) {
            g_initrd_start = p[2];
            g_initrd_size = p[3];
        } else if (tag == ATAG_CMDLINE) {
            size_t len = (words - 2) * 4;
            if (len >= sizeof g_cmdline) len = sizeof g_cmdline - 1;
            memcpy(g_cmdline, p + 2, len);
            g_cmdline[len] = 0;
        }
        phys += words * 4ull;
    }
}   // ATAG_MEM is not used: the loader's banks can include the carve-outs Linux removes (firmware
    // and TrustZone memory, which reset the chip when touched); the built-in tree lists only the RAM
    // Linux itself runs in (its /proc/iomem), and scan_memory takes that

void scan_memory() {
    fdt::for_each_node(
        [](const fdt::Node& n, void*) {
            const char* t = (const char*)fdt::prop(n, "device_type");
            if (n.depth == 1 && t && !strcmp(t, "memory")) {
                uint64_t a, s;
                for (int i = 0; fdt::reg(n, i, &a, &s); i++) add_ram(a, s);
            }
            // /reserved-memory children with a static address
            if (n.depth == 2) {
                fdt::Node parent = n;
                parent.off = n.anc[1];
                if (!strcmp(fdt::name(parent), "reserved-memory")) {
                    uint64_t a, s;
                    for (int i = 0; fdt::reg(n, i, &a, &s); i++) add_resv(a, a + s);
                }
            }
            return true;
        },
        nullptr);
    uint64_t a, s;
    for (int i = 0; fdt::mem_reserve(i, &a, &s); i++) add_resv(a, a + s);
}

} // namespace

// Map the early console's 2 MiB region as device memory at the top of the address space
// (L2 slot 511 of the boot tables; vmm_init keeps it). Returns its virtual address.
uint64_t early_device_map(uint64_t phys) {
    constexpr uint64_t BLOCK_DEVICE = 0x0060000000000405ull;  // XN | PXN | AF | idx 1 | block
    __atomic_store_n(&boot_l2_k[511], (phys & ~0x1FFFFFull) | BLOCK_DEVICE, __ATOMIC_RELAXED);
    early_sd_block(0xFFE00000u, phys);
    asm volatile("dsb ishst; mcr p15, 0, %0, c8, c7, 0; dsb nsh; isb" ::"r"(0) : "memory");
    return 0xFFE00000ull + (phys & 0x1FFFFF);
}

// A second early device window (L2 slot 510) for firmware interfaces used while building the
// boot info (fw_cfg, the Raspberry Pi mailbox). Gone once vmm_init switches page tables.
uint64_t early_scratch_map(uint64_t phys) {
    constexpr uint64_t BLOCK_DEVICE = 0x0060000000000405ull;
    __atomic_store_n(&boot_l2_k[510], (phys & ~0x1FFFFFull) | BLOCK_DEVICE, __ATOMIC_RELAXED);
    early_sd_block(0xFFC00000u, phys);
    asm volatile("dsb ishst; mcr p15, 0, %0, c8, c7, 0; dsb nsh; isb" ::"r"(0) : "memory");
    return 0xFFC00000ull + (phys & 0x1FFFFF);
}

// Take `size` bytes of RAM (aligned) for a firmware-owned buffer, from the top of the highest
// RAM bank, avoiding the reserved ranges; the range becomes reserved. Before build_map only.
uint64_t platform_steal(uint64_t size, uint64_t align) {
    size = mm::align_up(size, mm::PAGE_SIZE);
    for (int i = g_ram_n - 1; i >= 0; i--) {
        uint64_t top = g_ram[i].end;
        for (int tries = 0; tries < 8; tries++) {
            if (top < g_ram[i].base + size) break;
            uint64_t b = mm::align_down(top - size, align);
            if (b < g_ram[i].base) break;
            int clash = -1;
            for (int j = 0; j < g_resv_n; j++)
                if (g_resv[j].base < b + size && g_resv[j].end > b) clash = j;
            if (clash < 0) {
                add_resv(b, b + size);
                return b;
            }
            top = g_resv[clash].base;
        }
    }
    return 0;
}

const char* boot_args() {
    if (g_atags) return g_cmdline;
    fdt::Node chosen;
    if (!fdt::find_path("/chosen", &chosen)) return "";
    const char* a = (const char*)fdt::prop(chosen, "bootargs");
    return a ? a : "";
}

} // namespace arch

extern "C" [[noreturn]] void arm_start(uint64_t dtb_phys) {
    using namespace arch;
    const void* dtb = nullptr;
    if (dtb_phys >= mm::g_direct_phys && dtb_phys + 64 <= mm::boot_map_end()) dtb = mm::boot_phys_to_virt(dtb_phys);
    if (!fdt::init(dtb)) {
        // ATAGs: the LT29i's bootloader, the only such board MOS knows. With neither, its
        // built-in tree (and memory node) is still the best guess.
        if (is_atag_list(dtb_phys)) {
            g_atags = true;
            scan_atags(dtb_phys);
        }
        dtb = mos_lt29i_dtb;
        dtb_phys = mm::kernel_virt_to_phys(mos_lt29i_dtb);
        if (!fdt::init(dtb)) halt_forever();
    }
    g_dtb_phys = dtb_phys;
    platform_detect();                        // which board; the early console
    scan_memory();

    uint64_t kstart = mm::g_kernel_phys, kend = kstart + (uint64_t)(__kernel_end - __kernel_start);
    add_resv(kstart, kend);
    add_resv(dtb_phys, dtb_phys + fdt::total_size());

    g_bi.magic = MOS_BOOTINFO_MAGIC;
    g_bi.version = MOS_BOOTINFO_VERSION;
    g_bi.kernel_start = kstart;
    g_bi.kernel_end = kend;
    g_bi.firmware = MOS_FIRMWARE_DT;
    fdt::Node chosen;
    if (fdt::find_path("/chosen", &chosen)) {
        bool ok1, ok2;
        uint64_t rs = prop_addr(chosen, "linux,initrd-start", &ok1), re = prop_addr(chosen, "linux,initrd-end", &ok2);
        if (ok1 && ok2 && re > rs) {
            g_bi.ramdisk_addr = rs;
            g_bi.ramdisk_size = re - rs;
            add_resv(rs, re);
        }
        // set by the MOS UEFI loader (and the Linux EFI stub): started from UEFI firmware
        if (fdt::prop(chosen, "linux,uefi-system-table")) g_bi.firmware = MOS_FIRMWARE_UEFI;
        const char* args = boot_args();
        if (args && has_word(args, "test")) g_bi.flags |= MOS_BOOT_FLAG_TEST;
        if (args && has_word(args, "splash=0")) g_bi.flags |= MOS_BOOT_FLAG_NOSPLASH;
    }
    // a MOSFS image as the RAM disk; a gzip one is a Linux initramfs (the boot image needs one)
    if (g_atags && g_initrd_size >= 512 && g_initrd_start >= mm::g_direct_phys &&
        g_initrd_start + g_initrd_size <= mm::direct_map_end_phys()) {
        const uint8_t* m = (const uint8_t*)mm::boot_phys_to_virt(g_initrd_start);
        if (m[0] != 0x1F || m[1] != 0x8B) {
            g_bi.ramdisk_addr = g_initrd_start;
            g_bi.ramdisk_size = g_initrd_size;
        }
        add_resv(g_initrd_start, g_initrd_start + g_initrd_size);
    }
    platform_boot_info(&g_bi);                // framebuffer, reserved firmware memory
    build_map();
    g_bi.mmap_count = g_map_n;
    g_bi.mmap_entry_size = sizeof(mos_e820_entry);
    g_bi.mmap_addr = (uintptr_t)g_map;         // kmain copies through this pointer
    kmain((uintptr_t)&g_bi);
}

namespace arch {
void platform_reserve(uint64_t base, uint64_t end) { add_resv(base, end); }
}
