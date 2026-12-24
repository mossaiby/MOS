// Physical page allocator: one bit per 4 KiB frame (1 = used), plus a 16-bit share count per
// frame for copy-on-write. A used frame with share count 0 has exactly one owner; page_ref()
// adds owners and free_page() drops one owner, releasing the frame when the last one goes.
// General allocations come from above 4 GiB first; that keeps the memory below for devices
// with 32-bit DMA (alloc_pages_low).
#include "mm/mm.h"
#include "core/log.h"
#include "core/spinlock.h"
#include "core/kernel.h"
#include "mos_common.h"

extern "C" char __kernel_end[];

namespace mm {

static uint64_t* g_bitmap;     // accessed through the boot identity/kernel map, then direct map
static uint16_t* g_refs;       // extra owners per frame (same placement rules as the bitmap)
static uint64_t g_frames;      // number of frames covered
static uint64_t g_free;
static uint64_t g_total_usable;
static uint64_t g_hint, g_hint_high; // next-fit positions below and above 4 GiB
static bool g_high_ready;            // the direct map covers memory above 4 GiB
constexpr uint64_t LOW_FRAMES = 0x100000000ull / PAGE_SIZE;
static uint64_t g_max_phys;
static kern::IrqSpinlock g_lock;

static inline void set_used(uint64_t f) { g_bitmap[f / 64] |= 1ull << (f % 64); }
static inline void set_free(uint64_t f) { g_bitmap[f / 64] &= ~(1ull << (f % 64)); }
static inline bool is_used(uint64_t f) { return g_bitmap[f / 64] & (1ull << (f % 64)); }

void pmm_init() {
    auto& bi = kern::g_bootinfo;
    uint64_t top = 0;
    for (uint32_t i = 0; i < bi.mmap_count; i++) {
        auto& e = kern::g_mmap[i];
        if (e.type == MOS_E820_USABLE && e.base + e.length > top) top = e.base + e.length;
    }
    g_max_phys = top;
    g_frames = top / PAGE_SIZE;
    uint64_t bitmap_bytes = align_up((g_frames + 63) / 64 * 8, PAGE_SIZE);

    // Place the bitmap and the share counts in the first usable RAM after the kernel image,
    // inside the boot mapping (boot_phys_to_virt). Under UEFI the memory
    // right after the kernel may belong to the firmware (e.g. ACPI NVS), so check the map.
    uint64_t kend_phys = align_up(kernel_virt_to_phys(__kernel_end), PAGE_SIZE);
    uint64_t refs_bytes = align_up(g_frames * sizeof(uint16_t), PAGE_SIZE);
    uint64_t need = bitmap_bytes + refs_bytes, bitmap_phys = 0;
    for (uint32_t i = 0; i < bi.mmap_count && !bitmap_phys; i++) {
        auto& e = kern::g_mmap[i];
        if (e.type != MOS_E820_USABLE) continue;
        uint64_t start = align_up(e.base, PAGE_SIZE);
        if (start < kend_phys) start = kend_phys;
        if (start + need <= e.base + e.length && start + need <= boot_map_end()) bitmap_phys = start;
    }
    if (!bitmap_phys) kern::panic("pmm: no usable memory for the page bitmap in the boot mapping");
    g_bitmap = boot_phys_to_virt<uint64_t>(bitmap_phys);
    memset(g_bitmap, 0xFF, bitmap_bytes);
    g_refs = boot_phys_to_virt<uint16_t>(bitmap_phys + bitmap_bytes);
    memset(g_refs, 0, refs_bytes);
    bitmap_bytes += refs_bytes; // reserved together below

    for (uint32_t i = 0; i < bi.mmap_count; i++) {
        auto& e = kern::g_mmap[i];
        if (e.type != MOS_E820_USABLE) continue;
        uint64_t s = align_up(e.base, PAGE_SIZE) / PAGE_SIZE;
        uint64_t en = align_down(e.base + e.length, PAGE_SIZE) / PAGE_SIZE;
        for (uint64_t f = s; f < en && f < g_frames; f++) {
            if (!is_used(f)) continue; // firmware maps may overlap: count every frame once
            set_free(f);
            g_free++;
        }
    }
    // Where entries overlap, the one that is not usable wins.
    for (uint32_t i = 0; i < bi.mmap_count; i++) {
        auto& e = kern::g_mmap[i];
        if (e.type == MOS_E820_USABLE) continue;
        uint64_t en = align_up(e.base + e.length, PAGE_SIZE) / PAGE_SIZE;
        for (uint64_t f = e.base / PAGE_SIZE; f < en && f < g_frames; f++) {
            if (is_used(f)) continue;
            set_used(f);
            g_free--;
        }
    }
    g_total_usable = g_free;
    // Reserve: first 1 MiB (BIOS, boot structures, AP trampoline) and the kernel image,
    // then the bitmap and share counts.
    auto reserve = [](uint64_t from, uint64_t to) {
        for (uint64_t f = from; f < to && f < g_frames; f++) {
            if (!is_used(f)) {
                set_used(f);
                g_free--;
            }
        }
    };
    reserve(0, kend_phys / PAGE_SIZE);
    reserve(bitmap_phys / PAGE_SIZE, (bitmap_phys + bitmap_bytes) / PAGE_SIZE);
    uint64_t reserve_end = (bitmap_phys + bitmap_bytes) / PAGE_SIZE;
    g_hint = reserve_end;
    LOG("pmm", "%lu MiB usable, %lu MiB free, bitmap %lu KiB at %lx", g_total_usable * 4 / 1024,
        g_free * 4 / 1024, bitmap_bytes / 1024, bitmap_phys);
}

// Called by vmm_init once the direct map is live.
void pmm_relocate_bitmap() {
    g_bitmap = phys_to_virt<uint64_t>((uint64_t)g_bitmap - (uint64_t)boot_phys_to_virt(0));
    g_refs = phys_to_virt<uint16_t>((uint64_t)g_refs - (uint64_t)boot_phys_to_virt(0));
    g_high_ready = true;
}

// Next-fit search for n free frames in [lo, hi), starting at the zone's hint.
static uint64_t find_run(size_t n, uint64_t lo, uint64_t hi, uint64_t hint) {
    if (hint < lo || hint >= hi) hint = lo;
    for (int pass = 0; pass < 2; pass++) {
        uint64_t start = pass == 0 ? hint : lo;
        uint64_t run = 0, run_start = 0;
        for (uint64_t f = start; f < hi; f++) {
            if ((f % 64) == 0 && g_bitmap[f / 64] == ~0ull) {
                run = 0;
                f += 63;
                continue;
            }
            if (is_used(f)) {
                run = 0;
                continue;
            }
            if (run == 0) run_start = f;
            if (++run == n) return run_start;
        }
    }
    return 0;
}

static uint64_t alloc_run(size_t n, bool low_only) {
    uint64_t f = 0;
    {
        kern::IrqLockGuard g(g_lock);
        if (!n || g_free < n) return 0;
        if (!low_only && g_high_ready && g_frames > LOW_FRAMES) f = find_run(n, LOW_FRAMES, g_frames, g_hint_high);
        if (!f) f = find_run(n, 256, g_frames < LOW_FRAMES ? g_frames : LOW_FRAMES, g_hint);
        if (!f) return 0;
        for (size_t i = 0; i < n; i++) set_used(f + i);
        g_free -= n;
        (f >= LOW_FRAMES ? g_hint_high : g_hint) = f + n;
    }
    uint64_t pa = f * PAGE_SIZE;
    memset(phys_to_virt(pa), 0, n * PAGE_SIZE);
    return pa;
}

uint64_t alloc_pages(size_t n) { return alloc_run(n, false); }
uint64_t alloc_pages_low(size_t n) { return alloc_run(n, true); }

void pmm_add_region(uint64_t phys, uint64_t len) {
    kern::IrqLockGuard g(g_lock);
    uint64_t end = align_down(phys + len, PAGE_SIZE) / PAGE_SIZE;
    for (uint64_t f = align_up(phys, PAGE_SIZE) / PAGE_SIZE; f < end && f < g_frames; f++) {
        if (!is_used(f)) continue;
        set_free(f);
        g_free++;
        g_total_usable++;
    }
}

uint64_t alloc_page() { return alloc_pages(1); }

// User memory (process pages, page faults) may not take the last frames: the kernel keeps
// working (heap growth, stacks, buffers) while the OOM killer frees memory.
static uint64_t g_user_reserve = 0;
uint64_t user_reserve_pages() {
    if (!g_user_reserve) {
        uint64_t r = g_total_usable / 64;
        g_user_reserve = r < 256 ? 256 : r > 4096 ? 4096 : r;
    }
    return g_user_reserve;
}
void set_user_reserve_pages(uint64_t n) { g_user_reserve = n; }
uint64_t alloc_user_page() {
    if (g_free <= user_reserve_pages()) return 0;
    return alloc_pages(1);
}

void free_pages(uint64_t phys, size_t n) {
    kern::IrqLockGuard g(g_lock);
    uint64_t f = phys / PAGE_SIZE;
    size_t freed = 0;
    for (size_t i = 0; i < n; i++) {
        if (f + i >= g_frames || !is_used(f + i)) kern::panic("pmm: double free of frame %lx", (f + i) * PAGE_SIZE);
        if (g_refs[f + i]) {   // shared: drop one owner only
            g_refs[f + i]--;
            continue;
        }
        set_free(f + i);
        freed++;
    }
    g_free += freed;
    uint64_t& hint = f >= LOW_FRAMES ? g_hint_high : g_hint;
    if (freed && f < hint) hint = f;
}

void free_page(uint64_t phys) { free_pages(phys, 1); }

bool page_ref(uint64_t phys) {
    kern::IrqLockGuard g(g_lock);
    uint64_t f = phys / PAGE_SIZE;
    if (f >= g_frames || !is_used(f) || g_refs[f] == 0xFFFF) return false;
    g_refs[f]++;
    return true;
}

uint32_t page_owners(uint64_t phys) {
    kern::IrqLockGuard g(g_lock);
    uint64_t f = phys / PAGE_SIZE;
    if (f >= g_frames || !is_used(f)) return 0;
    return 1u + g_refs[f];
}
uint64_t total_pages() { return g_total_usable; }
uint64_t free_page_count() { return g_free; }
uint64_t max_phys_addr() { return g_max_phys; }

} // namespace mm
