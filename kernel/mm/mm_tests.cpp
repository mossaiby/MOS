// Kernel integration tests for memory management.
#include "core/ktest.h"
#include "core/time.h"
#include "core/kernel.h"
#include "mm/mm.h"
#include "arch/arch.h"
#include "mos_common.h"

using namespace mm;

KTEST("early", pmm_alloc_free) {
    uint64_t before = free_page_count();
    uint64_t pages[128];
    for (int i = 0; i < 128; i++) {
        pages[i] = alloc_page();
        KEXPECT(pages[i] && (pages[i] & 0xFFF) == 0);
        KEXPECT(*phys_to_virt<uint64_t>(pages[i]) == 0); // zeroed
        *phys_to_virt<uint64_t>(pages[i]) = 0xABCD0000 + i;
    }
    for (int i = 0; i < 128; i++)
        for (int j = i + 1; j < 128; j++) KEXPECT(pages[i] != pages[j]);
    for (int i = 0; i < 128; i++) KEXPECT(*phys_to_virt<uint64_t>(pages[i]) == 0xABCD0000ull + i);
    KEXPECT(free_page_count() == before - 128);
    for (int i = 0; i < 128; i++) free_page(pages[i]);
    KEXPECT(free_page_count() == before);
    return true;
}

KTEST("early", pmm_contiguous) {
    uint64_t before = free_page_count();
    uint64_t p = alloc_pages(64);
    KEXPECT(p != 0);
    memset(phys_to_virt(p), 0x5A, 64 * PAGE_SIZE);
    free_pages(p, 64);
    KEXPECT(free_page_count() == before);
    return true;
}

KTEST("early", pmm_low_and_high_memory) {
    constexpr uint64_t LOW_END = 0x100000000ull;
    uint64_t low = alloc_pages_low(4), any = alloc_page(), high_ram = 0, uncached = 0, cached = 0;
    KEXPECT(low && low + 4 * PAGE_SIZE <= LOW_END && any);
    for (uint32_t i = 0; i < kern::g_bootinfo.mmap_count; i++) {
        auto& e = kern::g_mmap[i];
        if (e.type != MOS_E820_USABLE) continue;
        if (e.base >= LOW_END) high_ram += e.length;
        for (uint64_t pa = align_up(e.base, 0x200000); pa + 0x200000 <= e.base + e.length; pa += 0x200000) {
            uint64_t ent[4]; // every 2 MiB of RAM is in the direct map, with caching
            int n = walk_entries(kernel_space(), (uintptr_t)phys_to_virt(pa), ent);
#if defined(__arm__)
            constexpr int BLOCK_LEVELS = 2; // LPAE: level 1, then the 2 MiB block
#else
            constexpr int BLOCK_LEVELS = 3;
#endif
            KEXPECT(n == BLOCK_LEVELS && (ent[n - 1] & PTE_PRESENT) && (ent[n - 1] & PTE_HUGE));
            (ent[n - 1] & PTE_PCD ? uncached : cached)++;
        }
    }
    KEXPECT(!high_ram || any >= LOW_END); // general allocations leave the low memory to devices
    kern::kprintf("  %lu MiB of RAM above 4 GiB, %lu MiB mapped cached, %lu MiB uncached\n", high_ram >> 20, cached * 2,
                  uncached * 2);
    KEXPECT(uncached == 0);
    free_pages(low, 4);
    free_page(any);
    return true;
}

// Every free page can be allocated, above and below 4 GiB, and comes back.
KTEST("early", pmm_exhaustion) {
    uint64_t before = free_page_count();
    if (before > 0x40000000 / PAGE_SIZE) {
        kern::kprintf("  more than 1 GiB free: skipped\n");
        return true;
    }
    uint64_t n = 0, list = 0;
    while (uint64_t p = alloc_page()) {
        *phys_to_virt<uint64_t>(p) = list;
        list = p;
        n++;
    }
    uint64_t left = free_page_count();
    while (list) {
        uint64_t next = *phys_to_virt<uint64_t>(list);
        free_page(list);
        list = next;
    }
    kern::kprintf("  allocated %lu of %lu free pages\n", n, before);
    KEXPECT(n == before && left == 0 && free_page_count() == before);
    return true;
}

KTEST("early", vmm_map_translate) {
#if defined(__arm__)
    uint64_t va = KERNEL_STACKS_BASE - REGION_ALIGN;   // the top of the MMIO region, past its slide window
#else
    uint64_t va = 0xFFFFD80000000000ull;
#endif
    uint64_t pa = alloc_page();
    KEXPECT(map_page(kernel_space(), va, pa, PTE_WRITE | PTE_NX));
    KEXPECT(translate(kernel_space(), va + 0x123) == pa + 0x123);
    *(volatile uint64_t*)va = 0x1122334455667788ull;
    KEXPECT(*phys_to_virt<uint64_t>(pa) == 0x1122334455667788ull);
    KEXPECT(unmap_page(kernel_space(), va) == pa);
    KEXPECT(translate(kernel_space(), va) == 0);
    free_page(pa);
    return true;
}

KTEST("early", vmm_user_space_lifecycle) {
    uint64_t before = free_page_count();
    AddressSpace* as = create_address_space();
    KEXPECT(as);
    KEXPECT(map_user_range(as, 0x400000, 5 * PAGE_SIZE + 10, PTE_WRITE));
    uint64_t fl = 0;
    uint64_t pa = translate(as, 0x401000, &fl);
    KEXPECT(pa && (fl & PTE_USER) && (fl & PTE_WRITE));
    KEXPECT(translate(as, 0x406000) == 0);
    // kernel half is shared
    KEXPECT(translate(as, (uint64_t)&before) == translate(kernel_space(), (uint64_t)&before));
    // copy-on-write clone: same frame, read-only + COW in both; a write fault splits them
    *phys_to_virt<uint32_t>(pa) = 0x1234;
    AddressSpace* c = clone_address_space(as);
    uint64_t cfl = 0, pfl = 0;
    KEXPECT(c && translate(c, 0x401000, &cfl) == pa);
    KEXPECT(translate(as, 0x401000, &pfl) == pa);
    KEXPECT((cfl & PTE_COW) && !(cfl & PTE_WRITE) && (pfl & PTE_COW) && !(pfl & PTE_WRITE));
    KEXPECT(page_owners(pa) == 2);
    KEXPECT(cow_fault(c, 0x401000));
    uint64_t cpa = translate(c, 0x401000, &cfl);
    KEXPECT(cpa && cpa != pa && (cfl & PTE_WRITE) && !(cfl & PTE_COW));
    KEXPECT(*phys_to_virt<uint32_t>(cpa) == 0x1234);
    KEXPECT(page_owners(pa) == 1);
    KEXPECT(cow_fault(as, 0x401000));         // sole owner again: no copy
    KEXPECT(translate(as, 0x401000, &pfl) == pa && (pfl & PTE_WRITE));
    KEXPECT(!cow_fault(as, 0x406000));
    destroy_address_space(c);
    destroy_address_space(as);
    KEXPECT(free_page_count() == before);
    return true;
}

KTEST("early", heap_stress) {
    HeapStats s0 = heap_stats();
    static void* ptrs[512];
    static size_t sizes[512];
    uint32_t seed = 12345;
    for (int round = 0; round < 4; round++) {
        for (int i = 0; i < 512; i++) {
            seed = seed * 1103515245 + 12345;
            sizes[i] = 1 + (seed >> 8) % (i % 16 == 0 ? 20000 : 300);
            ptrs[i] = kmalloc(sizes[i]);
            KEXPECT(ptrs[i] && ((uint64_t)ptrs[i] & 15) == 0);
            memset(ptrs[i], i & 0xFF, sizes[i]);
        }
        for (int i = 0; i < 512; i += 2) kfree(ptrs[i]);
        KEXPECT(heap_check());
        for (int i = 1; i < 512; i += 2) {
            uint8_t* p = (uint8_t*)ptrs[i];
            for (size_t k = 0; k < sizes[i]; k++) KEXPECT(p[k] == (i & 0xFF));
            kfree(p);
        }
        KEXPECT(heap_check());
    }
    HeapStats s1 = heap_stats();
    KEXPECT(s1.live_allocations == s0.live_allocations);
    KEXPECT(s1.used_bytes == s0.used_bytes);
    return true;
}

KTEST("early", heap_aligned_realloc) {
    void* a = kmalloc_aligned(100, 4096);
    KEXPECT(a && ((uint64_t)a & 4095) == 0);
    memset(a, 1, 100);
    char* r = (char*)kmalloc(10);
    memcpy(r, "123456789", 10);
    r = (char*)krealloc(r, 5000);
    KEXPECT(r && !strcmp(r, "123456789"));
    kfree(r);
    kfree(a);
    KEXPECT(heap_check());
    struct Obj { int x; Obj() : x(42) {} };
    Obj* o = new Obj;
    KEXPECT(o->x == 42);
    delete o;
    return true;
}

KTEST("early", format_strings) {
    char b[96];
    kern::ksnprintf(b, sizeof b, "%d|%5d|%-4d|%05d|%x|%#X|%s|%.2s|%c|%llu|%%", -42, 7, 3, 42, 0xbeef, 0xab, "hi",
                    "abc", 'z', 18446744073709551615ull);
    KEXPECT(!strcmp(b, "-42|    7|3   |00042|beef|0XAB|hi|ab|z|18446744073709551615|%"));
    KEXPECT(kern::ksnprintf(b, 4, "abcdef") == 6 && !strcmp(b, "abc"));
    return true;
}

KTEST("early", timer_ticks) {
    uint64_t t0 = kern::ticks();
    uint64_t start = kern::uptime_ms();
    while (kern::ticks() < t0 + 20) {
        if (kern::uptime_ms() - start > 5000) return false; // the clock may not tick at all
        arch::hlt();
    }
    return true;
}

// KASLR for the dynamic areas: heap blocks, device mappings and kernel stacks lie at the
// randomized bases (regions.cpp), inside their windows.
KTEST("late", kaslr_regions) {
    void* p = kmalloc(64);
    KEXPECT(p);
    uint64_t h = (uint64_t)p;
    KEXPECT(h >= g_heap_base && h < g_heap_base + KERNEL_HEAP_MAX);
    kfree(p);
    uint64_t base = 0;
    uint64_t top = alloc_kernel_stack(2, &base);
    KEXPECT(base >= g_stacks_base && top <= g_stacks_base + STACKS_SLIDE_WINDOW);
    free_kernel_stack(base, 2);
    KEXPECT(g_heap_base % REGION_ALIGN == 0 && g_mmio_base % REGION_ALIGN == 0 && g_stacks_base % REGION_ALIGN == 0);
    KEXPECT(g_heap_base - KERNEL_HEAP_BASE < HEAP_SLIDE_WINDOW);
    KEXPECT(g_mmio_base - KERNEL_MMIO_BASE < MMIO_SLIDE_WINDOW);
    KEXPECT(g_stacks_base - KERNEL_STACKS_BASE < STACKS_SLIDE_WINDOW);
    if (g_kernel_slide)
        KEXPECT(g_heap_base != KERNEL_HEAP_BASE || g_mmio_base != KERNEL_MMIO_BASE || g_stacks_base != KERNEL_STACKS_BASE);
    return true;
}
