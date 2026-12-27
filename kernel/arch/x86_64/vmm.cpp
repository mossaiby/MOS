// x86-64 4-level paging. The kernel half (PML4 entries 256..511) is created once
// and shared by every address space, so kernel mappings are always coherent.
#include "mm/mm.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "core/log.h"
#include "core/kernel.h"
#include "core/spinlock.h"
#include "mos_common.h"

extern "C" char _start[];
extern "C" char __kaslr_end[];

// tests/kernel_pad.asm: only in the padded test kernel (x86_64-pc `make pad-image`)
extern "C" {
extern const uint64_t kpad_nwords __attribute__((weak));
extern const uint64_t kpad_blob_size __attribute__((weak));
extern const uint64_t kpad_words[] __attribute__((weak));
extern const uint8_t kpad_blob[] __attribute__((weak));
}

namespace mm {

void pmm_relocate_bitmap();

uint64_t g_kernel_slide asm("g_kernel_slide"); // set by entry.asm (KASLR) before kmain

static AddressSpace g_kernel_space;
static kern::IrqSpinlock g_vmm_lock;  // protects kernel-half page-table updates
static uint64_t g_mmio_next = 0xFFFFD00000000000ull;
static uint64_t g_stack_next = KERNEL_STACKS_BASE;

static inline uint64_t* table(uint64_t phys) { return phys_to_virt<uint64_t>(phys & PTE_ADDR_MASK); }

// Walk to the PTE for va, optionally creating intermediate tables.
static uint64_t* walk(uint64_t pml4, uint64_t va, bool create, bool user) {
    uint64_t* t = table(pml4);
    for (int level = 3; level > 0; level--) {
        int idx = (va >> (12 + 9 * level)) & 0x1FF;
        uint64_t e = t[idx];
        if (!(e & PTE_PRESENT)) {
            if (!create) return nullptr;
            uint64_t np = alloc_page();
            if (!np) return nullptr;
            e = np | PTE_PRESENT | PTE_WRITE | (user ? (uint64_t)PTE_USER : 0ull);
            t[idx] = e;
        } else if (e & PTE_HUGE) {
            return nullptr; // 2 MiB / 1 GiB mapping, not splittable here
        } else if (user && !(e & PTE_USER)) {
            t[idx] = e | PTE_USER;
        }
        t = table(e);
    }
    return &t[(va >> 12) & 0x1FF];
}

// Size of the hole at va when a whole page table above it is missing (0 if one covers va).
static uint64_t hole_size(uint64_t pml4, uint64_t va) {
    uint64_t* t = table(pml4);
    for (int level = 3; level > 0; level--) {
        uint64_t e = t[(va >> (12 + 9 * level)) & 0x1FF];
        if (!(e & PTE_PRESENT)) return 1ull << (12 + 9 * level);
        if (e & PTE_HUGE) return 0;
        t = table(e);
    }
    return 0;
}

// Is [pa, pa + len) entirely RAM according to the firmware?
static bool is_ram(uint64_t pa, uint64_t len) {
    for (uint32_t i = 0; i < kern::g_bootinfo.mmap_count; i++) {
        auto& e = kern::g_mmap[i];
        if (e.type == MOS_E820_USABLE && pa >= e.base && pa + len <= e.base + e.length) return true;
    }
    return false;
}

void vmm_init() {
    uint64_t pml4 = alloc_page();
    if (!pml4) kern::panic("vmm: no memory for PML4");
    uint64_t* p4 = table(pml4);
    // Pre-create all kernel-half PDPTs so they can be shared.
    for (int i = 256; i < 512; i++) {
        uint64_t pdpt = alloc_page();
        if (!pdpt) kern::panic("vmm: out of memory");
        p4[i] = pdpt | PTE_PRESENT | PTE_WRITE;
    }
    // Direct map: max(4 GiB, top of RAM) with 2 MiB pages. What is not RAM
    // in 3..4 GiB is MMIO -> uncached.
    uint64_t top = max_phys_addr();
    if (top < 0x100000000ull) top = 0x100000000ull;
    top = align_up(top, 0x40000000ull);
    for (uint64_t pa = 0; pa < top; pa += 0x200000) {
        uint64_t va = DIRECT_MAP_BASE + pa;
        uint64_t* pdpt = table(p4[(va >> 39) & 0x1FF]);
        uint64_t& pdpte = pdpt[(va >> 30) & 0x1FF];
        if (!(pdpte & PTE_PRESENT)) pdpte = alloc_page() | PTE_PRESENT | PTE_WRITE;
        uint64_t* pd = table(pdpte);
        uint64_t fl = PTE_PRESENT | PTE_WRITE | PTE_HUGE | PTE_GLOBAL | PTE_NX;
        if (pa >= 0xC0000000ull && pa < 0x100000000ull && !is_ram(pa, 0x200000)) fl |= PTE_PCD | PTE_PWT;
        pd[(va >> 21) & 0x1FF] = pa | fl;
    }
    // The loaders' window: 0xFFFFFFFF80000000 -> phys 0 (first GiB), 2 MiB pages. Once the
    // kernel runs at a randomized address (entry.asm) nothing executes here: no-execute.
    {
        uint64_t va = KERNEL_VMA;
        uint64_t* pdpt = table(p4[511]);
        uint64_t pd = alloc_page();
        if (!pd) kern::panic("vmm: out of memory");
        pdpt[(va >> 30) & 0x1FF] = pd | PTE_PRESENT | PTE_WRITE;
        uint64_t* pdv = table(pd);
        uint64_t nx = g_kernel_slide ? (uint64_t)PTE_NX : 0;
        for (int i = 0; i < 512; i++) pdv[i] = ((uint64_t)i << 21) | PTE_PRESENT | PTE_WRITE | PTE_HUGE | PTE_GLOBAL | nx;
    }
    // Kernel image at KERNEL_VMA + slide (in the top GiB): 2 MiB slot k maps phys 0 onward.
    if (g_kernel_slide) {
        uint64_t* pdpt = table(p4[511]);
        uint64_t pd = alloc_page();
        if (!pd) kern::panic("vmm: out of memory");
        pdpt[511] = pd | PTE_PRESENT | PTE_WRITE;
        uint64_t* pdv = table(pd);
        int k = (int)((g_kernel_slide >> 21) - 512);
        for (int j = k; j < 512; j++)
            pdv[j] = ((uint64_t)(j - k) << 21) | PTE_PRESENT | PTE_WRITE | PTE_HUGE | PTE_GLOBAL;
    }
    g_kernel_space.pml4_phys = pml4;
    // Enable global pages and write-protect in ring 0.
    arch::write_cr4(arch::read_cr4() | (1 << 7));
    arch::write_cr0(arch::read_cr0() | (1 << 16));
    arch::write_cr3(pml4);
    pmm_relocate_bitmap();
    LOG("vmm", "kernel page tables active, direct map %lu MiB", top >> 20);
    if (g_kernel_slide) LOG("kaslr", "kernel at %lx (slide %lx)", (uint64_t)_start, g_kernel_slide);
    else LOG("kaslr", "off: kernel at its link address %lx", (uint64_t)_start);
    if (&kpad_nwords) {   // the padded test kernel: every relocated word and filler byte
        uint64_t n = kpad_nwords, size = kpad_blob_size, bad = 0;
        for (uint64_t i = 0; i < n; i++)
            if (kpad_words[i] != (uint64_t)(kpad_blob + (i % 4096) * 8)) bad++;
        for (uint64_t i = 0; i < size; i++)
            if (kpad_blob[i] != 0x5A) bad++;
        uint64_t kib = (uint64_t)(__kaslr_end - _start) / 1024;
        if (bad) LOG("kpad", "FAILED: %lu wrong words or filler bytes (of %lu words, %lu KiB of filler)", bad, n, size / 1024);
        else LOG("kpad", "%lu relocated words and %lu KiB of filler OK, image %lu KiB", n, size / 1024, kib);
    }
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
    for (int i = 256; i < 512; i++) dst[i] = src[i];
    return as;
}

static void free_level(uint64_t tphys, int level) {
    uint64_t* t = table(tphys);
    for (int i = 0; i < 512; i++) {
        uint64_t e = t[i];
        if (!(e & PTE_PRESENT)) {
            if (level == 1 && is_swap_entry(e)) swap_put(swap_slot(e));
            continue;
        }
        if (level == 1) {
            if (!(e & PTE_SHARED)) free_page(e & PTE_ADDR_MASK);
        } else if (!(e & PTE_HUGE)) {
            free_level(e & PTE_ADDR_MASK, level - 1);
        }
    }
    free_page(tphys);
}

void destroy_address_space(AddressSpace* as) {
    if (!as || as == &g_kernel_space) return;
    if (arch::read_cr3() == as->pml4_phys) arch::write_cr3(g_kernel_space.pml4_phys);
    uint64_t* p4 = table(as->pml4_phys);
    for (int i = 0; i < 256; i++)
        if (p4[i] & PTE_PRESENT) free_level(p4[i] & PTE_ADDR_MASK, 3);
    free_page(as->pml4_phys);
    kfree(as);
}

// User-half updates take the space's lock, kernel-half ones the global lock.
static kern::IrqSpinlock& lock_for(AddressSpace* as, uint64_t va) {
    return va < 0x800000000000ull ? as->lock : g_vmm_lock;
}

static bool map_locked(AddressSpace* as, uint64_t va, uint64_t pa, uint64_t flags) {
    uint64_t* pte = walk(as->pml4_phys, va, true, va < 0x800000000000ull);
    if (!pte) return false;
    *pte = (pa & PTE_ADDR_MASK) | flags | PTE_PRESENT;
    arch::invlpg(va);
    return true;
}

bool map_page(AddressSpace* as, uint64_t va, uint64_t pa, uint64_t flags) {
    kern::IrqLockGuard g(lock_for(as, va));
    return map_locked(as, va, pa, flags);
}

static uint64_t unmap_locked(AddressSpace* as, uint64_t va, uint64_t* flags_out = nullptr) {
    uint64_t* pte = walk(as->pml4_phys, va, false, false);
    if (pte && is_swap_entry(*pte)) { // a swapped-out page: its slot goes
        swap_put(swap_slot(*pte));
        *pte = 0;
        return 0;
    }
    if (!pte || !(*pte & PTE_PRESENT)) return 0;
    uint64_t pa = *pte & PTE_ADDR_MASK;
    if (flags_out) *flags_out = *pte & ~PTE_ADDR_MASK;
    *pte = 0;
    arch::invlpg(va);
    return pa;
}

uint64_t unmap_page(AddressSpace* as, uint64_t va) {
    kern::IrqLockGuard g(lock_for(as, va));
    return unmap_locked(as, va);
}

uint64_t translate(AddressSpace* as, uint64_t va, uint64_t* flags_out) {
    uint64_t* t = table(as->pml4_phys);
    for (int level = 3; level >= 0; level--) {
        uint64_t e = t[(va >> (12 + 9 * level)) & 0x1FF];
        if (!(e & PTE_PRESENT)) return 0;
        if (level == 0 || (e & PTE_HUGE)) {
            uint64_t page = 1ull << (12 + 9 * level);
            if (flags_out) *flags_out = e & ~PTE_ADDR_MASK;
            return (e & PTE_ADDR_MASK & ~(page - 1)) | (va & (page - 1));
        }
        t = table(e);
    }
    return 0;
}

int walk_entries(AddressSpace* as, uint64_t va, uint64_t out[4]) {
    uint64_t* t = table(as->pml4_phys);
    int n = 0;
    for (int level = 3; level >= 0; level--) {
        uint64_t e = t[(va >> (12 + 9 * level)) & 0x1FF];
        out[n++] = e;
        if (!(e & PTE_PRESENT) || (e & PTE_HUGE)) break;
        t = table(e);
    }
    return n;
}

// A page or a swapped-out page at user va (callers hold the space's lock).
static bool occupied(AddressSpace* as, uint64_t va) {
    if (translate(as, va)) return true;
    uint64_t* pte = walk(as->pml4_phys, va, false, false);
    return pte && is_swap_entry(*pte);
}

bool map_user_range(AddressSpace* as, uint64_t va, uint64_t len, uint64_t flags) {
    uint64_t s = align_down(va, PAGE_SIZE), e = align_up(va + len, PAGE_SIZE);
    for (uint64_t p = s; p < e; p += PAGE_SIZE) {
        kern::IrqLockGuard g(as->lock); // per page: a large range must not keep interrupts off
        if (occupied(as, p)) continue; // already mapped (overlapping segments)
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
    bool stale = false; // entries removed since the last remote flush
    while (p < e) {
        int n = 0;
        {
            kern::IrqLockGuard g(as->lock);
            for (; p < e && n < BATCH; p += PAGE_SIZE) {
                uint64_t fl = 0;
                uint64_t pa = unmap_locked(as, p, &fl);
                if (pa) stale = true;
                else if (uint64_t h = hole_size(as->pml4_phys, p)) p = align_down(p, h) + h - PAGE_SIZE; // skip it
                // PTE_SHARED frames (shm objects, the framebuffer) belong to their owner, not this space
                if (pa && free_frames && !(fl & PTE_SHARED)) frames[n++] = pa;
            }
        }
        // other CPUs must drop the old entries before the frames can be reused
        if (remote_flush && n) {
            arch::tlb_shootdown();
            stale = false;
        }
        for (int i = 0; i < n; i++) free_page(frames[i]);
    }
    if (remote_flush && stale) arch::tlb_shootdown();
}

void switch_space(AddressSpace* as) {
    if (arch::read_cr3() != as->pml4_phys) arch::write_cr3(as->pml4_phys);
}

// Device memory gets its own uncached (or write-combining) mapping: MMIO can sit anywhere,
// also inside the cached direct map (holes below the top of RAM, 64-bit BARs above 4 GiB).
static void* map_device(uint64_t phys, uint64_t len, uint64_t cache) {
    kern::IrqLockGuard g(g_vmm_lock);
    uint64_t base = g_mmio_next;
    uint64_t off = phys & (PAGE_SIZE - 1);
    uint64_t pages = align_up(len + off, PAGE_SIZE) / PAGE_SIZE;
    g_mmio_next += (pages + 1) * PAGE_SIZE;
    for (uint64_t i = 0; i < pages; i++) {
        uint64_t* pte = walk(g_kernel_space.pml4_phys, base + i * PAGE_SIZE, true, false);
        *pte = (align_down(phys, PAGE_SIZE) + i * PAGE_SIZE) | PTE_PRESENT | PTE_WRITE | cache | PTE_NX;
    }
    return reinterpret_cast<void*>(base + off);
}

void* map_mmio(uint64_t phys, uint64_t len) { return map_device(phys, len, PTE_PCD | PTE_PWT); }

void* map_framebuffer(uint64_t phys, uint64_t len) { return map_device(phys, len, framebuffer_cache_bits()); }

uint64_t framebuffer_cache_bits() { return arch::g_pat_wc ? PTE_WC : PTE_PCD | PTE_PWT; }

AddressSpace* clone_address_space(AddressSpace* src) {
    AddressSpace* as = create_address_space();
    if (!as) return nullptr;
    kern::IrqLockGuard g(src->lock); // other threads of the source may fault or map meanwhile
    uint64_t* p4 = table(src->pml4_phys);
    for (int i4 = 0; i4 < 256; i4++) {
        if (!(p4[i4] & PTE_PRESENT)) continue;
        uint64_t* p3 = table(p4[i4]);
        for (int i3 = 0; i3 < 512; i3++) {
            if (!(p3[i3] & PTE_PRESENT)) continue;
            uint64_t* p2 = table(p3[i3]);
            for (int i2 = 0; i2 < 512; i2++) {
                if (!(p2[i2] & PTE_PRESENT)) continue;
                uint64_t* p1 = table(p2[i2]);
                for (int i1 = 0; i1 < 512; i1++) {
                    uint64_t e = p1[i1];
                    uint64_t va = ((uint64_t)i4 << 39) | ((uint64_t)i3 << 30) | ((uint64_t)i2 << 21) | ((uint64_t)i1 << 12);
                    if (is_swap_entry(e)) { // both spaces refer to the slot
                        uint64_t* cpte = walk(as->pml4_phys, va, true, true);
                        if (!cpte || !swap_dup(swap_slot(e))) {
                            destroy_address_space(as);
                            return nullptr;
                        }
                        *cpte = e;
                        continue;
                    }
                    if (!(e & PTE_PRESENT)) continue;
                    if (e & PTE_SHARED) continue;
                    uint64_t pa = e & PTE_ADDR_MASK;
                    uint64_t ce = e;
                    if ((e & (PTE_WRITE | PTE_COW)) && !(e & PTE_PCACHE)) ce = (e & ~PTE_WRITE) | PTE_COW;
                    uint64_t* cpte = walk(as->pml4_phys, va, true, true);
                    if (!cpte || !page_ref(pa)) {
                        destroy_address_space(as);
                        return nullptr;
                    }
                    p1[i1] = ce;   // source loses write access too (TLB flushed by the caller)
                    *cpte = ce & ~(PTE_ACCESSED | PTE_DIRTY);
                }
            }
        }
    }
    return as;
}

bool cow_fault(AddressSpace* as, uint64_t va, uint64_t* old_frame) {
    va = align_down(va, PAGE_SIZE);
    if (old_frame) *old_frame = 0;
    kern::IrqLockGuard g(as->lock);  // serialises COW resolution between threads of the space
    uint64_t* pte = walk(as->pml4_phys, va, false, false);
    if (!pte || !(*pte & PTE_PRESENT)) return false;
    uint64_t e = *pte;
    if (e & PTE_WRITE) return true;          // another thread resolved it already
    if (!(e & PTE_COW)) return false;        // genuinely read-only
    uint64_t pa = e & PTE_ADDR_MASK;
    uint64_t flags = (e & ~PTE_ADDR_MASK & ~PTE_COW) | PTE_WRITE;
    if (page_owners(pa) == 1) {               // last owner: take the frame over
        *pte = pa | flags;
    } else {
        uint64_t np = alloc_user_page();
        if (!np) return false;
        memcpy(phys_to_virt(np), phys_to_virt(pa), PAGE_SIZE);
        *pte = np | flags;
        if (old_frame) *old_frame = pa;      // the caller drops our share after flushing
        else free_page(pa);                  // drop our share of the old frame
    }
    arch::invlpg(va);
    return true;
}

bool unshare_page(AddressSpace* as, uint64_t va, uint64_t* old_frame) {
    va = align_down(va, PAGE_SIZE);
    *old_frame = 0;
    kern::IrqLockGuard g(as->lock);
    uint64_t* pte = walk(as->pml4_phys, va, false, false);
    if (!pte || !(*pte & PTE_PRESENT) || !(*pte & PTE_USER) || (*pte & (PTE_SHARED | PTE_PCACHE))) return false;
    uint64_t e = *pte, pa = e & PTE_ADDR_MASK;
    if (page_owners(pa) <= 1) return true;
    uint64_t np = alloc_user_page();
    if (!np) return false;
    memcpy(phys_to_virt(np), phys_to_virt(pa), PAGE_SIZE);
    *pte = np | (e & ~PTE_ADDR_MASK);    // a copy-on-write page stays so (now its only owner)
    *old_frame = pa;
    arch::invlpg(va);
    return true;
}

void walk_user_pages(AddressSpace* as, void (*fn)(void* ctx, uint64_t va, uint64_t pte), void* ctx) {
    kern::IrqLockGuard g(as->lock);
    uint64_t* p4 = table(as->pml4_phys);
    for (int i4 = 0; i4 < 256; i4++) {
        if (!(p4[i4] & PTE_PRESENT)) continue;
        uint64_t* p3 = table(p4[i4]);
        for (int i3 = 0; i3 < 512; i3++) {
            if (!(p3[i3] & PTE_PRESENT) || (p3[i3] & PTE_HUGE)) continue;
            uint64_t* p2 = table(p3[i3]);
            for (int i2 = 0; i2 < 512; i2++) {
                if (!(p2[i2] & PTE_PRESENT) || (p2[i2] & PTE_HUGE)) continue;
                uint64_t* p1 = table(p2[i2]);
                for (int i1 = 0; i1 < 512; i1++) {
                    if (!(p1[i1] & PTE_PRESENT)) continue;
                    fn(ctx, ((uint64_t)i4 << 39) | ((uint64_t)i3 << 30) | ((uint64_t)i2 << 21) | ((uint64_t)i1 << 12),
                       p1[i1]);
                }
            }
        }
    }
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
    uint64_t* pte = walk(as->pml4_phys, va, false, false);
    if (!pte || !(*pte & PTE_PRESENT)) return false;
    if (pa) *pa = *pte & PTE_ADDR_MASK;
    if (!(*pte & PTE_DIRTY)) return false;
    *pte &= ~PTE_DIRTY;
    arch::invlpg(va);
    return true;
}

bool is_dirty(AddressSpace* as, uint64_t va, uint64_t* pa) {
    kern::IrqLockGuard g(as->lock);
    uint64_t* pte = walk(as->pml4_phys, va, false, false);
    if (!pte || !(*pte & PTE_PRESENT)) return false;
    if (pa) *pa = *pte & PTE_ADDR_MASK;
    return (*pte & PTE_DIRTY) != 0;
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
        uint64_t* pte = walk(as->pml4_phys, p, false, false);
        if (pte && is_swap_entry(*pte)) { // the page comes back with the new protection
            *pte = (*pte & ~SWAP_KEEP) | (protect_entry(*pte & SWAP_KEEP, access, write, exec) & SWAP_KEEP);
            continue;
        }
        if (!pte || !(*pte & PTE_PRESENT)) {
            if (uint64_t h = hole_size(as->pml4_phys, p)) p = align_down(p, h) + h - PAGE_SIZE; // skip it
            continue;
        }
        uint64_t pa = *pte & PTE_ADDR_MASK;
        *pte = pa | protect_entry(*pte & ~PTE_ADDR_MASK, access, write, exec);
        arch::invlpg(p);
    }
}

uint64_t alloc_kernel_stack(size_t pages, uint64_t* base_out) {
    uint64_t base;
    {
        kern::IrqLockGuard g(g_vmm_lock);
        base = g_stack_next + PAGE_SIZE; // guard page below
        g_stack_next += (pages + 1) * PAGE_SIZE;
    }
    for (size_t i = 0; i < pages; i++) {
        uint64_t f = alloc_page();
        if (!f) kern::panic("out of memory allocating kernel stack");
        map_page(&g_kernel_space, base + i * PAGE_SIZE, f, PTE_WRITE | PTE_NX | PTE_GLOBAL);
    }
    if (base_out) *base_out = base;
    return base + pages * PAGE_SIZE;
}

void free_kernel_stack(uint64_t base, size_t pages) {
    // Virtual range is not reused (bump allocator); frames are returned.
    for (size_t i = 0; i < pages; i++) {
        uint64_t pa = unmap_page(&g_kernel_space, base + i * PAGE_SIZE);
        if (pa) free_page(pa);
    }
}

uint64_t user_entry(AddressSpace* as, uint64_t va) {
    kern::IrqLockGuard g(as->lock);
    uint64_t* pte = walk(as->pml4_phys, align_down(va, PAGE_SIZE), false, false);
    if (!pte) return 0;
    uint64_t e = *pte;
    return (e & PTE_PRESENT) || is_swap_entry(e) ? e : 0;
}

int swap_out_page(AddressSpace* as, uint64_t va, uint64_t slot, bool age, uint64_t* pa, uint64_t* entry) {
    kern::IrqLockGuard g(as->lock);
    uint64_t* pte = walk(as->pml4_phys, va, false, false);
    if (!pte) return 0;
    uint64_t e = *pte;
    if (!(e & PTE_PRESENT) || (e & (PTE_HUGE | PTE_SHARED | PTE_PCACHE))) return 0;
    if (age && (e & PTE_ACCESSED)) { // second chance (stale TLB entries only delay the next mark)
        __atomic_fetch_and(pte, ~(uint64_t)PTE_ACCESSED, __ATOMIC_RELAXED);
        arch::invlpg(va);
        return 2;
    }
    uint64_t f = e & PTE_ADDR_MASK;
    if (page_owners(f) != 1) return 0;
    *entry = make_swap_entry(slot, e);
    __atomic_store_n(pte, *entry, __ATOMIC_RELAXED);
    arch::invlpg(va);
    *pa = f;
    return 1;
}

bool swap_in_page(AddressSpace* as, uint64_t va, uint64_t entry, uint64_t pa) {
    kern::IrqLockGuard g(as->lock);
    uint64_t* pte = walk(as->pml4_phys, va, false, false);
    if (!pte || *pte != entry) return false;
    *pte = (pa & PTE_ADDR_MASK) | (entry & SWAP_KEEP) | PTE_PRESENT | PTE_ACCESSED;
    arch::invlpg(va);
    return true;
}

int scan_user_entries(AddressSpace* as, uint64_t from, bool swapped, uint64_t* out, int max) {
    kern::IrqLockGuard g(as->lock);
    uint64_t* p4 = table(as->pml4_phys);
    int n = 0;
    for (int i4 = (int)((from >> 39) & 511); i4 < 256; i4++) {
        if (!(p4[i4] & PTE_PRESENT)) continue;
        uint64_t* p3 = table(p4[i4]);
        for (int i3 = 0; i3 < 512; i3++) {
            uint64_t b3 = ((uint64_t)i4 << 39) | ((uint64_t)i3 << 30);
            if (b3 + (1ull << 30) <= from || !(p3[i3] & PTE_PRESENT) || (p3[i3] & PTE_HUGE)) continue;
            uint64_t* p2 = table(p3[i3]);
            for (int i2 = 0; i2 < 512; i2++) {
                uint64_t b2 = b3 | ((uint64_t)i2 << 21);
                if (b2 + (1ull << 21) <= from || !(p2[i2] & PTE_PRESENT) || (p2[i2] & PTE_HUGE)) continue;
                uint64_t* p1 = table(p2[i2]);
                for (int i1 = 0; i1 < 512; i1++) {
                    uint64_t va = b2 | ((uint64_t)i1 << 12), e = p1[i1];
                    if (va < from || !(swapped ? is_swap_entry(e) : (e & PTE_PRESENT) != 0)) continue;
                    out[n++] = va;
                    if (n == max) return n;
                }
            }
        }
    }
    return n;
}

} // namespace mm
