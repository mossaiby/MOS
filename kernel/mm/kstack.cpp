// Kernel stacks: a virtual range from g_stacks_base, each stack with an unmapped guard
// page below it. Freed ranges are reused: free_kernel_stack unmaps the pages, flushes every
// CPU's TLB (other CPUs may still cache the old entries, and the next owner of the range must
// not reach the old frames through them), and only then frees the frames and offers the range
// to the next allocation of the same size.
#include "mm/mm.h"
#include "arch/arch.h"
#include "core/kernel.h"
#include "core/log.h"
#include "core/spinlock.h"

namespace mm {

namespace {

struct Slot {
    uint64_t base;
    size_t pages;
    Slot* next;
};

kern::IrqSpinlock g_lock;
uint64_t g_next; // 0 until the first stack: then g_stacks_base (KASLR, regions.cpp)
Slot* g_free;            // reusable ranges (their pages unmapped, TLBs flushed)
KstackStats g_stats;

// A range for a stack of this size; *node is the free-list entry it came from (to kfree
// outside the lock) or null for a new range.
uint64_t take(size_t pages, Slot** node) {
    kern::IrqLockGuard g(g_lock);
    g_stats.in_use++;
    for (Slot** p = &g_free; *p; p = &(*p)->next) {
        Slot* s = *p;
        if (s->pages != pages) continue;
        *p = s->next;
        *node = s;
        g_stats.reused++;
        g_stats.cached--;
        return s->base;
    }
    *node = nullptr;
    if (!g_next) g_next = g_stacks_base;
    uint64_t base = g_next + PAGE_SIZE; // guard page below
    g_next += (pages + 1) * PAGE_SIZE;
    g_stats.span = g_next - g_stacks_base;
    return base;
}

} // namespace

uint64_t alloc_kernel_stack(size_t pages, uint64_t* base_out) {
    Slot* node;
    uint64_t base = take(pages, &node);
    if (node) kfree(node);
    for (size_t i = 0; i < pages; i++) {
        uint64_t f = alloc_page();
        if (!f) kern::panic("out of memory allocating kernel stack");
        map_page(kernel_space(), base + i * PAGE_SIZE, f, PTE_WRITE | PTE_NX | PTE_GLOBAL);
    }
    if (base_out) *base_out = base;
    return base + pages * PAGE_SIZE;
}

// Called with interrupts enabled (the TLB shootdown waits for the other CPUs).
void free_kernel_stack(uint64_t base, size_t pages) {
    uint64_t frames[16];
    size_t n = 0;
    for (size_t i = 0; i < pages; i++) {
        uint64_t pa = unmap_page(kernel_space(), base + i * PAGE_SIZE);
        if (pa) frames[n++] = pa;
        if (n == 16 || (i + 1 == pages && n)) {
            arch::tlb_shootdown();
            for (size_t j = 0; j < n; j++) free_page(frames[j]);
            n = 0;
        }
    }
    Slot* s = (Slot*)kmalloc(sizeof(Slot));
    kern::IrqLockGuard g(g_lock);
    g_stats.in_use--;
    if (!s) return; // the range is lost, the frames are not
    s->base = base;
    s->pages = pages;
    s->next = g_free;
    g_free = s;
    g_stats.cached++;
}

KstackStats kstack_stats() {
    kern::IrqLockGuard g(g_lock);
    return g_stats;
}

} // namespace mm
