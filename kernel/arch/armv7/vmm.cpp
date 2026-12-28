// ARMv7 LPAE paging (3 levels, 4 KiB granule, 32-bit VA). The root's level-1 entries 0..1 map
// the user half (TTBR0 = root), 2..3 the kernel half (TTBR1 = root + 16). Every space copies the
// kernel entries into its root, where only the software walks use them; the hardware takes the
// kernel half from TTBR1. Levels are numbered 1..3 (shift 30, 21, 12), so the walks below are
// the AArch64 ones without level 0.
//
// Callers see the logical x86-style PTE_* flags of mm.h; this file converts them to and from
// descriptors. There is no hardware dirty bit, so writable user pages start read-only with
// SW_WRITE set, and the first write fault (arm_dirty_fault) makes them writable and dirty.
#include "mm/mm.h"
#include "arch/arch.h"
#include "core/log.h"
#include "core/kernel.h"
#include "core/spinlock.h"
#include "mos_common.h"
#include <mos/bootinfo.h>

extern "C" char __kernel_start[], __kernel_end[];
extern "C" uint64_t boot_l2_k[512];

namespace mm {

uint64_t g_kernel_phys;    // set by boot.S
uint64_t g_direct_phys;    // set by boot.S: physical base of the direct map
uint64_t g_kernel_slide;   // no KASLR: always 0

void pmm_relocate_bitmap();

namespace {

constexpr uint64_t D_VALID = 1, D_TABLE = 2, D_PAGE = 2;
constexpr uint64_t D_ATTR_NORMAL = 0 << 2, D_ATTR_DEVICE = 1 << 2, D_ATTR_NC = 2 << 2, D_ATTR_MASK = 7 << 2;
constexpr uint64_t D_AP_EL0 = 1 << 6, D_AP_RO = 1 << 7;
constexpr uint64_t D_SH_INNER = 3 << 8, D_AF = 1 << 10, D_NG = 1 << 11;
constexpr uint64_t D_PXN = 1ull << 53, D_UXN = 1ull << 54;
constexpr uint64_t D_SW_COW = 1ull << 55, D_SW_SHARED = 1ull << 56, D_SW_WRITE = 1ull << 57, D_SW_DIRTY = 1ull << 58;
constexpr uint64_t D_SW_PCACHE = 1ull << 59; // ignored by the MMU without FEAT_HPDS2 (not enabled)
constexpr uint64_t D_ADDR = 0x000000FFFFFFF000ull;
constexpr uint64_t USER_END = 0x80000000ull;

AddressSpace g_kernel_space;
kern::IrqSpinlock g_vmm_lock;  // protects kernel-half page-table updates
uint64_t g_mmio_next; // 0 until the first mapping: then g_mmio_base (KASLR)

inline uint64_t* table(uint64_t d) { return phys_to_virt<uint64_t>(d & D_ADDR); }
inline bool is_user_va(uint64_t va) { return va < USER_END; }

// Logical flags -> leaf descriptor (page: level 3; block: level 1 or 2).
uint64_t to_hw(uint64_t pa, uint64_t fl, bool page) {
    uint64_t d = (pa & D_ADDR) | D_VALID | (page ? D_PAGE : 0) | D_AF;
    if (fl & PTE_PCD) d |= D_ATTR_DEVICE;
    else if (fl & PTE_PWT) d |= D_ATTR_NC | D_SH_INNER;
    else d |= D_ATTR_NORMAL | D_SH_INNER;
    bool user = fl & PTE_USER;
    if (user) d |= D_AP_EL0 | D_NG | D_PXN | ((fl & PTE_NX) ? D_UXN : 0);
    else d |= ((fl & PTE_NX) ? D_UXN | D_PXN : 0) | ((fl & PTE_GLOBAL) ? 0 : D_NG); // XN applies to PL1 too;
                                                                                    // PROT_NONE is not global
    if (fl & PTE_WRITE) {
        d |= D_SW_WRITE;
        if (user && !(fl & PTE_DIRTY)) d |= D_AP_RO;  // clean: the first write faults
        else d |= D_SW_DIRTY;
    } else {
        d |= D_AP_RO;
    }
    if (fl & PTE_COW) d |= D_SW_COW;
    if (fl & PTE_SHARED) d |= D_SW_SHARED;
    if (fl & PTE_PCACHE) d |= D_SW_PCACHE;
    return d;
}

// Descriptor at a level (0..3) -> logical entry (address | flags).
uint64_t to_logical(uint64_t d, int level) {
    if (!(d & D_VALID)) return 0;
    uint64_t e = d & D_ADDR;
    e |= PTE_PRESENT;
    bool leaf = level == 3 || !(d & D_TABLE);
    if (!leaf) return e | PTE_ACCESSED | PTE_WRITE | PTE_USER; // table: permissions come from the leaf
    if (d & D_AF) e |= PTE_ACCESSED;                   // cleared by swap aging (arm_access_fault)
    if (level < 3) e |= PTE_HUGE;
    bool user = d & D_AP_EL0;
    if (user) e |= PTE_USER;
    if (d & D_SW_WRITE) e |= PTE_WRITE;
    if (d & D_SW_DIRTY) e |= PTE_DIRTY;
    if (!(d & D_NG)) e |= PTE_GLOBAL;
    if (user ? (d & D_UXN) : (d & D_PXN)) e |= PTE_NX;
    uint64_t a = d & D_ATTR_MASK;
    if (a == D_ATTR_DEVICE) e |= PTE_PCD | PTE_PWT;
    else if (a == D_ATTR_NC) e |= PTE_PWT;
    if (d & D_SW_COW) e |= PTE_COW;
    if (d & D_SW_SHARED) e |= PTE_SHARED;
    if (d & D_SW_PCACHE) e |= PTE_PCACHE;
    return e;
}

inline void barrier_pte() { asm volatile("dsb ishst" ::: "memory"); }

// Walk to the level-3 descriptor for va, optionally creating intermediate tables.
uint64_t* walk(uint64_t root, uint64_t va, bool create) {
    uint64_t* t = table(root);
    for (int level = 1; level < 3; level++) {
        int idx = (va >> (39 - 9 * level)) & 0x1FF;
        uint64_t e = t[idx];
        if (!(e & D_VALID)) {
            if (!create) return nullptr;
            uint64_t np = alloc_page();
            if (!np) return nullptr;
            barrier_pte();     // the zeroed table must be visible before the walker can see it
            t[idx] = np | D_VALID | D_TABLE;
            e = t[idx];
        } else if (!(e & D_TABLE)) {
            return nullptr;    // block mapping
        }
        t = table(e);
    }
    return &t[(va >> 12) & 0x1FF];
}

uint64_t hole_size(uint64_t root, uint64_t va) {
    uint64_t* t = table(root);
    for (int level = 1; level < 3; level++) {
        uint64_t e = t[(va >> (39 - 9 * level)) & 0x1FF];
        if (!(e & D_VALID)) return 1ull << (39 - 9 * level);
        if (!(e & D_TABLE)) return 0;
        t = table(e);
    }
    return 0;
}

// Store a leaf descriptor, using break-before-make when a live mapping changes its frame.
void set_pte(uint64_t* pte, uint64_t d, uint64_t va) {
    uint64_t old = *pte;
    if ((old & D_VALID) && (d & D_VALID) && (old & D_ADDR) != (d & D_ADDR)) {
        __atomic_store_n(pte, 0, __ATOMIC_RELAXED);
        arch::invlpg(va);
    }
    __atomic_store_n(pte, d, __ATOMIC_RELAXED);
    arch::invlpg(va);
}

uint64_t read_ttbr0() {
    uint32_t lo, hi;
    asm volatile("mrrc p15, 0, %0, %1, c2" : "=r"(lo), "=r"(hi)::"memory");
    return (((uint64_t)hi << 32) | lo) & D_ADDR;
}

// ASID 0 throughout: user entries are non-global, so TLBIASID 0 drops them and keeps the kernel's.
void write_ttbr0(uint64_t root) {
    asm volatile("mcrr p15, 0, %0, %1, c2; isb; mcr p15, 0, %2, c8, c7, 2; dsb nsh; isb" ::"r"((uint32_t)root),
                 "r"((uint32_t)(root >> 32)), "r"(0)
                 : "memory");
}

kern::IrqSpinlock& lock_for(AddressSpace* as, uint64_t va) { return is_user_va(va) ? as->lock : g_vmm_lock; }

bool map_locked(AddressSpace* as, uint64_t va, uint64_t pa, uint64_t flags) {
    uint64_t* pte = walk(as->pml4_phys, va, true);
    if (!pte) return false;
    set_pte(pte, to_hw(pa, flags, true), va);
    return true;
}

uint64_t unmap_locked(AddressSpace* as, uint64_t va, uint64_t* flags_out = nullptr) {
    uint64_t* pte = walk(as->pml4_phys, va, false);
    if (pte && is_swap_entry(*pte)) { // a swapped-out page: its slot goes
        swap_put(swap_slot(*pte));
        __atomic_store_n(pte, 0, __ATOMIC_RELAXED);
        return 0;
    }
    if (!pte || !(*pte & D_VALID)) return 0;
    uint64_t e = to_logical(*pte, 3);
    if (flags_out) *flags_out = e & ~PTE_ADDR_MASK;
    __atomic_store_n(pte, 0, __ATOMIC_RELAXED);
    arch::invlpg(va);
    return e & PTE_ADDR_MASK;
}

// Map [pa, end) at DIRECT_MAP_BASE + pa - g_direct_phys: 2 MiB blocks where possible, else pages.
// RAM outside the 1 GiB window is left out.
void direct_map_range(uint64_t root, uint64_t pa, uint64_t end) {
    pa = align_down(pa, PAGE_SIZE);
    end = align_up(end, PAGE_SIZE);
    if (pa < g_direct_phys) pa = g_direct_phys;
    if (end > direct_map_end_phys()) end = direct_map_end_phys();
    while (pa < end) {
        uint64_t va = DIRECT_MAP_BASE + pa - g_direct_phys;
        if ((pa & 0x1FFFFF) == 0 && end - pa >= 0x200000) {
            uint64_t* t = table(root);
            for (int level = 1; level < 2; level++) {
                uint64_t& e = t[(va >> (39 - 9 * level)) & 0x1FF];
                if (!(e & D_VALID)) {
                    uint64_t np = alloc_page();
                    if (!np) kern::panic("vmm: out of memory");
                    e = np | D_VALID | D_TABLE;
                }
                t = table(e);
            }
            uint64_t& l2 = t[(va >> 21) & 0x1FF];
            if (!(l2 & D_VALID)) l2 = to_hw(pa, PTE_WRITE | PTE_GLOBAL | PTE_NX, false);
            pa += 0x200000;
            continue;
        }
        uint64_t* pte = walk(root, va, true);
        if (pte && !(*pte & D_VALID)) *pte = to_hw(pa, PTE_WRITE | PTE_GLOBAL | PTE_NX, true);
        pa += PAGE_SIZE;
    }
}

} // namespace

void vmm_init() {
    uint64_t root = alloc_page();
    if (!root) kern::panic("vmm: no memory for the kernel tables");
    uint64_t* l0 = table(root);
    for (int i = 2; i < 4; i++) {
        uint64_t t = alloc_page();
        if (!t) kern::panic("vmm: out of memory");
        l0[i] = t | D_VALID | D_TABLE;
    }
    // Direct map: every RAM range the firmware reported (devices go through map_mmio).
    uint64_t mapped = 0;
    for (uint32_t i = 0; i < kern::g_bootinfo.mmap_count; i++) {
        auto& e = kern::g_mmap[i];
        if (e.type != MOS_E820_USABLE && e.type != MOS_E820_RESERVED) continue;
        direct_map_range(root, e.base, e.base + e.length);
        mapped += e.length;
    }
    // Kernel image at KERNEL_VMA, 4 KiB pages.
    uint64_t ksize = align_up((uint64_t)(__kernel_end - __kernel_start), PAGE_SIZE);
    for (uint64_t off = 0; off < ksize; off += PAGE_SIZE) {
        uint64_t* pte = walk(root, KERNEL_VMA + off, true);
        if (!pte) kern::panic("vmm: out of memory");
        *pte = to_hw(g_kernel_phys + off, PTE_WRITE | PTE_GLOBAL, true);
    }
    // The early console's device block (start.cpp) keeps its address.
    uint64_t* l2k = table(l0[3]);
    if (boot_l2_k[511] & D_VALID) l2k[511] = boot_l2_k[511];
    g_kernel_space.pml4_phys = root;
    uint64_t t1 = root + 16;   // level-1 entries 2 and 3
    asm volatile("dsb ishst; mcrr p15, 1, %0, %1, c2; mcrr p15, 0, %2, %1, c2; isb; mcr p15, 0, %1, c8, c7, 0; "
                 "dsb nsh; isb" ::"r"((uint32_t)t1),
                 "r"(0), "r"((uint32_t)root)
                 : "memory");
    pmm_relocate_bitmap();
    LOG("vmm", "kernel page tables active, direct map %lu MiB", mapped >> 20);
    LOG("vmm", "kernel at %lx (physical %lx), direct map from %lx", (uint64_t)(uintptr_t)__kernel_start,
        g_kernel_phys, g_direct_phys);
}

AddressSpace* kernel_space() { return &g_kernel_space; }

AddressSpace* create_address_space() {
    auto* as = static_cast<AddressSpace*>(kcalloc(1, sizeof(AddressSpace)));
    if (!as) return nullptr;
    as->pml4_phys = alloc_page();
    if (!as->pml4_phys) {
        kfree(as);
        return nullptr;
    }
    uint64_t* src = table(g_kernel_space.pml4_phys);
    uint64_t* dst = table(as->pml4_phys);
    for (int i = 2; i < 4; i++) dst[i] = src[i];
    return as;
}

static void free_level(uint64_t tphys, int level) {
    uint64_t* t = table(tphys);
    for (int i = 0; i < 512; i++) {
        uint64_t e = t[i];
        if (!(e & D_VALID)) {
            if (level == 3 && is_swap_entry(e)) swap_put(swap_slot(e));
            continue;
        }
        if (level == 3) {
            if (!(e & D_SW_SHARED)) free_page(e & D_ADDR);
        } else if (e & D_TABLE) {
            free_level(e & D_ADDR, level + 1);
        }
    }
    free_page(tphys & D_ADDR);
}

void destroy_address_space(AddressSpace* as) {
    if (!as || as == &g_kernel_space) return;
    if (read_ttbr0() == as->pml4_phys) write_ttbr0(g_kernel_space.pml4_phys);
    uint64_t* l0 = table(as->pml4_phys);
    for (int i = 0; i < 2; i++)
        if (l0[i] & D_VALID) free_level(l0[i] & D_ADDR, 2);
    free_page(as->pml4_phys);
    kfree(as);
}

bool map_page(AddressSpace* as, uint64_t va, uint64_t pa, uint64_t flags) {
    kern::IrqLockGuard g(lock_for(as, va));
    return map_locked(as, va, pa, flags);
}

uint64_t unmap_page(AddressSpace* as, uint64_t va) {
    kern::IrqLockGuard g(lock_for(as, va));
    return unmap_locked(as, va);
}

uint64_t translate(AddressSpace* as, uint64_t va, uint64_t* flags_out) {
    uint64_t* t = table(as->pml4_phys);
    for (int level = 1; level <= 3; level++) {
        uint64_t d = t[(va >> (39 - 9 * level)) & 0x1FF];
        if (!(d & D_VALID)) return 0;
        if (level == 3 || !(d & D_TABLE)) {
            uint64_t page = 1ull << (39 - 9 * level);
            uint64_t e = to_logical(d, level);
            if (flags_out) *flags_out = e & ~PTE_ADDR_MASK;
            return (d & D_ADDR & ~(page - 1)) | (va & (page - 1));
        }
        t = table(d);
    }
    return 0;
}

int walk_entries(AddressSpace* as, uint64_t va, uint64_t out[4]) {
    uint64_t* t = table(as->pml4_phys);
    int n = 0;
    for (int level = 1; level <= 3; level++) {
        uint64_t d = t[(va >> (39 - 9 * level)) & 0x1FF];
        out[n++] = to_logical(d, level);
        if (!(d & D_VALID) || level == 3 || !(d & D_TABLE)) break;
        t = table(d);
    }
    return n;
}

// A page or a swapped-out page at user va (callers hold the space's lock).
static bool occupied(AddressSpace* as, uint64_t va) {
    if (translate(as, va)) return true;
    uint64_t* pte = walk(as->pml4_phys, va, false);
    return pte && is_swap_entry(*pte);
}

bool map_user_range(AddressSpace* as, uint64_t va, uint64_t len, uint64_t flags) {
    uint64_t s = align_down(va, PAGE_SIZE), e = align_up(va + len, PAGE_SIZE);
    for (uint64_t p = s; p < e; p += PAGE_SIZE) {
        kern::IrqLockGuard g(as->lock);
        if (occupied(as, p)) continue;
        uint64_t f = alloc_user_page();
        if (!f) return false;
        if (!map_locked(as, p, f, flags | PTE_USER)) {
            free_page(f);
            return false;
        }
    }
    return true;
}

void unmap_user_range(AddressSpace* as, uint64_t va, uint64_t len, bool free_frames, bool remote_flush) {
    constexpr int BATCH = 64;
    uint64_t frames[BATCH];
    uint64_t s = align_down(va, PAGE_SIZE), e = align_up(va + len, PAGE_SIZE);
    uint64_t p = s;
    bool stale = false;
    while (p < e) {
        int n = 0;
        {
            kern::IrqLockGuard g(as->lock);
            for (; p < e && n < BATCH; p += PAGE_SIZE) {
                uint64_t fl = 0;
                uint64_t pa = unmap_locked(as, p, &fl);
                if (pa) stale = true;
                else if (uint64_t h = hole_size(as->pml4_phys, p)) p = align_down(p, h) + h - PAGE_SIZE;
                if (pa && free_frames && !(fl & PTE_SHARED)) frames[n++] = pa;
            }
        }
        if (remote_flush && n) {
            arch::tlb_shootdown();
            stale = false;
        }
        for (int i = 0; i < n; i++) free_page(frames[i]);
    }
    if (remote_flush && stale) arch::tlb_shootdown();
}

void switch_space(AddressSpace* as) {
    if (read_ttbr0() != as->pml4_phys) write_ttbr0(as->pml4_phys);
}

static void* map_device(uint64_t phys, uint64_t len, uint64_t cache) {
    kern::IrqLockGuard g(g_vmm_lock);
    if (!g_mmio_next) g_mmio_next = g_mmio_base;
    uint64_t base = g_mmio_next;
    uint64_t off = phys & (PAGE_SIZE - 1);
    uint64_t pages = align_up(len + off, PAGE_SIZE) / PAGE_SIZE;
    g_mmio_next += (pages + 1) * PAGE_SIZE;
    for (uint64_t i = 0; i < pages; i++) {
        uint64_t* pte = walk(g_kernel_space.pml4_phys, base + i * PAGE_SIZE, true);
        if (!pte) kern::panic("vmm: out of memory mapping a device");
        *pte = to_hw(align_down(phys, PAGE_SIZE) + i * PAGE_SIZE, PTE_WRITE | PTE_NX | PTE_GLOBAL | cache, true);
    }
    asm volatile("dsb ishst; isb" ::: "memory");
    return reinterpret_cast<void*>(base + off);
}

void* map_mmio(uint64_t phys, uint64_t len) { return map_device(phys, len, PTE_PCD | PTE_PWT); }
void* map_framebuffer(uint64_t phys, uint64_t len) { return map_device(phys, len, framebuffer_cache_bits()); }
uint64_t framebuffer_cache_bits() { return PTE_WC; }   // normal non-cacheable

AddressSpace* clone_address_space(AddressSpace* src) {
    AddressSpace* as = create_address_space();
    if (!as) return nullptr;
    kern::IrqLockGuard g(src->lock);
    uint64_t* l0 = table(src->pml4_phys);
    {
        const uint64_t i0 = 0;
        uint64_t* l1 = l0;
        for (int i1 = 0; i1 < 2; i1++) {
            if (!(l1[i1] & D_VALID) || !(l1[i1] & D_TABLE)) continue;
            uint64_t* l2 = table(l1[i1]);
            for (int i2 = 0; i2 < 512; i2++) {
                if (!(l2[i2] & D_VALID) || !(l2[i2] & D_TABLE)) continue;
                uint64_t* l3 = table(l2[i2]);
                for (int i3 = 0; i3 < 512; i3++) {
                    uint64_t d = l3[i3];
                    uint64_t va = ((uint64_t)i0 << 39) | ((uint64_t)i1 << 30) | ((uint64_t)i2 << 21) | ((uint64_t)i3 << 12);
                    if (is_swap_entry(d)) { // both spaces refer to the slot
                        uint64_t* cpte = walk(as->pml4_phys, va, true);
                        if (!cpte || !swap_dup(swap_slot(d))) {
                            destroy_address_space(as);
                            return nullptr;
                        }
                        *cpte = d;
                        continue;
                    }
                    if (!(d & D_VALID) || (d & D_SW_SHARED)) continue;
                    uint64_t pa = d & D_ADDR;
                    uint64_t cd = d;
                    if (d & D_SW_PCACHE) cd = (d & D_SW_WRITE) ? (d & ~D_SW_DIRTY) | D_AP_RO : d; // shared, clean in the child
                    else if (d & (D_SW_WRITE | D_SW_COW)) cd = (d & ~(D_SW_WRITE | D_SW_DIRTY)) | D_AP_RO | D_SW_COW;
                    uint64_t* cpte = walk(as->pml4_phys, va, true);
                    if (!cpte || !page_ref(pa)) {
                        destroy_address_space(as);
                        return nullptr;
                    }
                    if (!(d & D_SW_PCACHE)) __atomic_store_n(&l3[i3], cd, __ATOMIC_RELAXED); // TLB flushed by the caller
                    *cpte = cd;
                }
            }
        }
    }
    barrier_pte();
    return as;
}

bool cow_fault(AddressSpace* as, uint64_t va, uint64_t* old_frame) {
    va = align_down(va, PAGE_SIZE);
    if (old_frame) *old_frame = 0;
    kern::IrqLockGuard g(as->lock);
    uint64_t* pte = walk(as->pml4_phys, va, false);
    if (!pte || !(*pte & D_VALID)) return false;
    uint64_t d = *pte;
    if (d & D_SW_WRITE) return true;         // resolved already (maybe still clean)
    if (!(d & D_SW_COW)) return false;
    uint64_t pa = d & D_ADDR;
    uint64_t nd = (d & ~(D_SW_COW | D_AP_RO | D_ADDR)) | D_SW_WRITE | D_SW_DIRTY;
    if (page_owners(pa) == 1) {
        set_pte(pte, nd | pa, va);
    } else {
        uint64_t np = alloc_user_page();
        if (!np) return false;
        memcpy(phys_to_virt(np), phys_to_virt(pa), PAGE_SIZE);
        if (!(d & D_UXN)) arch::sync_icache((uintptr_t)phys_to_virt(np), PAGE_SIZE);
        set_pte(pte, nd | np, va);
        if (old_frame) *old_frame = pa;
        else free_page(pa);
    }
    return true;
}

bool unshare_page(AddressSpace* as, uint64_t va, uint64_t* old_frame) {
    va = align_down(va, PAGE_SIZE);
    *old_frame = 0;
    kern::IrqLockGuard g(as->lock);
    uint64_t* pte = walk(as->pml4_phys, va, false);
    if (!pte || !(*pte & D_VALID) || (*pte & (D_SW_SHARED | D_SW_PCACHE))) return false;
    uint64_t d = *pte, pa = d & D_ADDR;
    if (page_owners(pa) <= 1) return true;
    uint64_t np = alloc_user_page();
    if (!np) return false;
    memcpy(phys_to_virt(np), phys_to_virt(pa), PAGE_SIZE);
    if (!(d & D_UXN)) arch::sync_icache((uintptr_t)phys_to_virt(np), PAGE_SIZE);
    set_pte(pte, (d & ~D_ADDR) | np, va); // a copy-on-write page stays so (now its only owner)
    *old_frame = pa;
    return true;
}

void walk_user_pages(AddressSpace* as, void (*fn)(void* ctx, uint64_t va, uint64_t pte), void* ctx) {
    kern::IrqLockGuard g(as->lock);
    uint64_t* l0 = table(as->pml4_phys);
    {
        const uint64_t i0 = 0;
        uint64_t* l1 = l0;
        for (int i1 = 0; i1 < 2; i1++) {
            if (!(l1[i1] & D_VALID) || !(l1[i1] & D_TABLE)) continue;
            uint64_t* l2 = table(l1[i1]);
            for (int i2 = 0; i2 < 512; i2++) {
                if (!(l2[i2] & D_VALID) || !(l2[i2] & D_TABLE)) continue;
                uint64_t* l3 = table(l2[i2]);
                for (int i3 = 0; i3 < 512; i3++) {
                    if (!(l3[i3] & D_VALID)) continue;
                    fn(ctx, ((uint64_t)i0 << 39) | ((uint64_t)i1 << 30) | ((uint64_t)i2 << 21) | ((uint64_t)i3 << 12),
                       to_logical(l3[i3], 3));
                }
            }
        }
    }
}

int scan_user_entries(AddressSpace* as, uint64_t from, bool swapped, uint64_t* out, int max) {
    kern::IrqLockGuard g(as->lock);
    uint64_t* l0 = table(as->pml4_phys);
    int n = 0;
    {
        const uint64_t i0 = 0;
        uint64_t* l1 = l0;
        for (int i1 = 0; i1 < 2; i1++) {
            uint64_t b1 = ((uint64_t)i0 << 39) | ((uint64_t)i1 << 30);
            if (b1 + (1ull << 30) <= from || !(l1[i1] & D_VALID) || !(l1[i1] & D_TABLE)) continue;
            uint64_t* l2 = table(l1[i1]);
            for (int i2 = 0; i2 < 512; i2++) {
                uint64_t b2 = b1 | ((uint64_t)i2 << 21);
                if (b2 + (1ull << 21) <= from || !(l2[i2] & D_VALID) || !(l2[i2] & D_TABLE)) continue;
                uint64_t* l3 = table(l2[i2]);
                for (int i3 = 0; i3 < 512; i3++) {
                    uint64_t va = b2 | ((uint64_t)i3 << 12), e = l3[i3];
                    if (va < from || !(swapped ? is_swap_entry(e) : (e & D_VALID) != 0)) continue;
                    out[n++] = va;
                    if (n == max) return n;
                }
            }
        }
    }
    return n;
}

uint64_t count_user_pages(AddressSpace* as) {
    if (!as || as == &g_kernel_space) return 0;
    uint64_t n = 0;
    walk_user_pages(as, [](void* c, uint64_t, uint64_t pte) {
        if (!(pte & PTE_SHARED)) ++*(uint64_t*)c;
    }, &n);
    return n;
}

bool test_and_clear_dirty(AddressSpace* as, uint64_t va, uint64_t* pa) {
    kern::IrqLockGuard g(as->lock);
    uint64_t* pte = walk(as->pml4_phys, va, false);
    if (!pte) return false;
    uint64_t d = __atomic_load_n(pte, __ATOMIC_RELAXED);
    for (;;) {
        if (!(d & D_VALID)) return false;
        if (pa) *pa = d & D_ADDR;
        if (!(d & D_SW_DIRTY)) return false;
        uint64_t nd = (d & ~D_SW_DIRTY) | D_AP_RO;
        if (__atomic_compare_exchange_n(pte, &d, nd, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) break;
    }
    arch::invlpg(va);
    return true;
}

bool is_dirty(AddressSpace* as, uint64_t va, uint64_t* pa) {
    kern::IrqLockGuard g(as->lock);
    uint64_t* pte = walk(as->pml4_phys, va, false);
    if (!pte) return false;
    uint64_t d = __atomic_load_n(pte, __ATOMIC_RELAXED);
    if (!(d & D_VALID)) return false;
    if (pa) *pa = d & D_ADDR;
    return (d & D_SW_DIRTY) != 0;
}

// The entry may stay read-only: the next write faults and arm_dirty_fault makes it writable.
void set_dirty(AddressSpace* as, uint64_t va) {
    kern::IrqLockGuard g(as->lock);
    uint64_t* pte = walk(as->pml4_phys, va, false);
    if (!pte) return;
    uint64_t d = __atomic_load_n(pte, __ATOMIC_RELAXED);
    if ((d & D_VALID) && (d & D_SW_WRITE)) __atomic_or_fetch(pte, D_SW_DIRTY, __ATOMIC_RELAXED);
}

// Write permission fault at a user address in the current TTBR0 space: if the page is
// logically writable but still clean, make it writable and dirty. Lock-free (CAS), so it
// can run from any exception context.
bool arm_dirty_fault(uint64_t va) {
    if (!is_user_va(va)) return false;
    uint64_t* pte = walk(read_ttbr0(), va, false);
    if (!pte) return false;
    uint64_t d = __atomic_load_n(pte, __ATOMIC_RELAXED);
    for (;;) {
        if (!(d & D_VALID) || !(d & D_SW_WRITE)) return false;
        if (!(d & D_AP_RO)) break;           // another CPU got there first: just retry the access
        uint64_t nd = (d & ~D_AP_RO) | D_SW_DIRTY;
        if (__atomic_compare_exchange_n(pte, &d, nd, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) break;
    }
    arch::invlpg(align_down(va, PAGE_SIZE));
    return true;
}

// Access flag fault at a user address in the current TTBR0 space (swap aging cleared the flag):
// set it again. Lock-free like arm_dirty_fault.
bool arm_access_fault(uint64_t va) {
    if (!is_user_va(va)) return false;
    uint64_t* pte = walk(read_ttbr0(), va, false);
    if (!pte) return false;
    uint64_t d = __atomic_load_n(pte, __ATOMIC_RELAXED);
    for (;;) {
        if (!(d & D_VALID)) return false;
        if (d & D_AF) break;
        if (__atomic_compare_exchange_n(pte, &d, d | D_AF, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) break;
    }
    arch::invlpg(align_down(va, PAGE_SIZE));
    return true;
}

uint64_t user_entry(AddressSpace* as, uint64_t va) {
    kern::IrqLockGuard g(as->lock);
    uint64_t* pte = walk(as->pml4_phys, align_down(va, PAGE_SIZE), false);
    if (!pte) return 0;
    uint64_t d = *pte;
    if (is_swap_entry(d)) return d;
    return to_logical(d, 3);
}

int swap_out_page(AddressSpace* as, uint64_t va, uint64_t slot, bool age, uint64_t* pa, uint64_t* entry) {
    kern::IrqLockGuard g(as->lock);
    uint64_t* pte = walk(as->pml4_phys, va, false);
    if (!pte) return 0;
    uint64_t d = __atomic_load_n(pte, __ATOMIC_RELAXED);
    if (!(d & D_VALID) || (d & (D_SW_SHARED | D_SW_PCACHE))) return 0;
    if (age && (d & D_AF)) { // second chance: the next access faults and sets the flag again
        __atomic_fetch_and(pte, ~D_AF, __ATOMIC_RELAXED);
        arch::invlpg(va);
        return 2;
    }
    uint64_t f = d & D_ADDR;
    if (page_owners(f) != 1) return 0;
    uint64_t e = make_swap_entry(slot, to_logical(d, 3));
    // exchange: arm_dirty_fault/arm_access_fault on other CPUs use compare-and-swap
    __atomic_exchange_n(pte, e, __ATOMIC_RELAXED);
    arch::invlpg(va);
    *entry = e;
    *pa = f;
    return 1;
}

bool swap_in_page(AddressSpace* as, uint64_t va, uint64_t entry, uint64_t pa) {
    kern::IrqLockGuard g(as->lock);
    uint64_t* pte = walk(as->pml4_phys, va, false);
    if (!pte || *pte != entry) return false;
    barrier_pte(); // the frame's contents first
    set_pte(pte, to_hw(pa, (entry & SWAP_KEEP) | PTE_ACCESSED, true), va);
    return true;
}

int map_user_page_new(AddressSpace* as, uint64_t va, uint64_t pa, uint64_t flags) {
    kern::IrqLockGuard g(as->lock);
    if (occupied(as, va)) return 0;
    return map_locked(as, va, pa, flags | PTE_USER) ? 1 : -1;
}

void protect_user_range(AddressSpace* as, uint64_t va, uint64_t len, bool access, bool write, bool exec) {
    uint64_t s = align_down(va, PAGE_SIZE), e = align_up(va + len, PAGE_SIZE);
    for (uint64_t p = s; p < e; p += PAGE_SIZE) {
        kern::IrqLockGuard g(as->lock);
        uint64_t* pte = walk(as->pml4_phys, p, false);
        if (pte && is_swap_entry(*pte)) { // the page comes back with the new protection
            *pte = (*pte & ~SWAP_KEEP) | (protect_entry(*pte & SWAP_KEEP, access, write, exec) & SWAP_KEEP);
            continue;
        }
        if (!pte || !(*pte & D_VALID)) {
            if (uint64_t h = hole_size(as->pml4_phys, p)) p = align_down(p, h) + h - PAGE_SIZE; // skip it
            continue;
        }
        uint64_t pa = *pte & D_ADDR;
        uint64_t fl = protect_entry(to_logical(*pte, 3) & ~PTE_ADDR_MASK, access, write, exec);
        if (access && exec && (*pte & D_UXN)) arch::sync_icache((uintptr_t)phys_to_virt(pa), PAGE_SIZE); // written as data
        set_pte(pte, to_hw(pa, fl, true), p);
    }
}

} // namespace mm
