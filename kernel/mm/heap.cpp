// Kernel heap: boundary-tag allocator with an explicit free list, growing a
// dedicated virtual arena at g_heap_base (KASLR, regions.cpp) page by page.
// Every block: [Header 16B][payload][Footer 16B]; sizes are multiples of 16.
#include "mm/mm.h"
#include "core/log.h"
#include "core/spinlock.h"
#include "mos_common.h"

namespace mm {

static constexpr uint32_t HDR_MAGIC = 0x4B48454Du;   // "MEHK"
static constexpr uint32_t ALN_MAGIC = 0x4E4C4141u;   // aligned-allocation marker
static constexpr uint64_t MIN_BLOCK = 48;
static constexpr uint64_t GROW_MIN = 64 * 1024;

struct Header {
    uint32_t magic;
    uint32_t used;
    uint64_t size; // whole block including header and footer
};
struct Footer {
    uint64_t size;
    uint32_t magic;
    uint32_t used;
};
struct FreeLinks {
    Header* next;
    Header* prev;
};

static uint64_t g_start, g_end; // arena [start, end)
static Header* g_free_list;
static kern::IrqSpinlock g_lock;
static HeapStats g_stats;

static inline Footer* footer_of(Header* h) { return (Footer*)((uint8_t*)h + h->size - sizeof(Footer)); }
static inline FreeLinks* links(Header* h) { return (FreeLinks*)(h + 1); }
static inline Header* next_block(Header* h) { return (Header*)((uint8_t*)h + h->size); }
static inline Header* prev_block(Header* h) {
    Footer* f = (Footer*)((uint8_t*)h - sizeof(Footer));
    return (Header*)((uint8_t*)h - f->size);
}

static void set_block(Header* h, uint64_t size, bool used) {
    h->magic = HDR_MAGIC;
    h->used = used;
    h->size = size;
    Footer* f = footer_of(h);
    f->size = size;
    f->magic = HDR_MAGIC;
    f->used = used;
}

static void list_insert(Header* h) {
    links(h)->prev = nullptr;
    links(h)->next = g_free_list;
    if (g_free_list) links(g_free_list)->prev = h;
    g_free_list = h;
}

static void list_remove(Header* h) {
    FreeLinks* l = links(h);
    if (l->prev) links(l->prev)->next = l->next;
    else g_free_list = l->next;
    if (l->next) links(l->next)->prev = l->prev;
}

static Header* coalesce(Header* h) {
    Header* n = next_block(h);
    if (n->size && !n->used) {
        list_remove(n);
        set_block(h, h->size + n->size, false);
    }
    Footer* pf = (Footer*)((uint8_t*)h - sizeof(Footer));
    if (!pf->used) {
        Header* p = prev_block(h);
        list_remove(p);
        set_block(p, p->size + h->size, false);
        h = p;
    }
    return h;
}

static bool grow(uint64_t need) {
    uint64_t bytes = align_up(need + sizeof(Header), PAGE_SIZE);
    if (bytes < GROW_MIN) bytes = GROW_MIN;
    if (g_end + bytes > g_start + KERNEL_HEAP_MAX) return false;
    for (uint64_t off = 0; off < bytes; off += PAGE_SIZE) {
        uint64_t f = alloc_page();
        if (f && map_page(kernel_space(), g_end + off, f, PTE_WRITE | PTE_NX | PTE_GLOBAL)) continue;
        // out of memory part-way: give back what this attempt took, or it leaks and a
        // later grow would try to map over it
        if (f) free_page(f);
        while (off) {
            off -= PAGE_SIZE;
            if (uint64_t pa = unmap_page(kernel_space(), g_end + off)) free_page(pa);
        }
        return false;
    }
    // old epilogue (16 bytes at g_end - 16) becomes the header of the new free block
    Header* h = (Header*)(g_end - sizeof(Header));
    g_end += bytes;
    set_block(h, bytes, false);
    Header* epi = (Header*)(g_end - sizeof(Header));
    epi->magic = HDR_MAGIC;
    epi->used = 1;
    epi->size = 0;
    g_stats.arena_bytes += bytes;
    h = coalesce(h);
    list_insert(h);
    return true;
}

void heap_init() {
    g_start = g_heap_base;
    uint64_t f = alloc_page();
    map_page(kernel_space(), g_start, f, PTE_WRITE | PTE_NX | PTE_GLOBAL);
    g_end = g_start + PAGE_SIZE;
    // prologue: a used 32-byte block, then one free block, then epilogue
    Header* pro = (Header*)g_start;
    set_block(pro, 32, true);
    Header* h = next_block(pro);
    uint64_t fsize = PAGE_SIZE - 32 - sizeof(Header);
    set_block(h, fsize, false);
    Header* epi = next_block(h);
    epi->magic = HDR_MAGIC;
    epi->used = 1;
    epi->size = 0;
    g_free_list = nullptr;
    list_insert(h);
    g_stats.arena_bytes = PAGE_SIZE;
    LOG("heap", "kernel heap at %lx", g_start);
}

void* kmalloc(size_t size) {
    if (size == 0) size = 1;
    if (size > KERNEL_HEAP_MAX) return nullptr; // also keeps the size arithmetic from wrapping
    uint64_t need = align_up(size, 16) + sizeof(Header) + sizeof(Footer);
    if (need < MIN_BLOCK) need = MIN_BLOCK;
    kern::IrqLockGuard g(g_lock);
    for (int attempt = 0; attempt < 2; attempt++) {
        for (Header* h = g_free_list; h; h = links(h)->next) {
            if (h->magic != HDR_MAGIC) kern::panic("heap: corrupted free block %p", h);
            if (h->size < need) continue;
            list_remove(h);
            if (h->size - need >= MIN_BLOCK) {
                uint64_t rest = h->size - need;
                set_block(h, need, true);
                Header* r = next_block(h);
                set_block(r, rest, false);
                list_insert(r);
            } else {
                set_block(h, h->size, true);
            }
            g_stats.used_bytes += h->size;
            g_stats.allocations++;
            g_stats.live_allocations++;
            return h + 1;
        }
        if (!grow(need)) break;
    }
    kern::kprintf("[heap] out of memory (request %lu bytes)\n", (uint64_t)size);
    return nullptr;
}

void kfree(void* p) {
    if (!p) return;
    Header* h = (Header*)p - 1;
    if (h->magic == ALN_MAGIC) { // aligned allocation marker: size field holds offset
        p = (uint8_t*)p - h->size;
        h = (Header*)p - 1;
    }
    kern::IrqLockGuard g(g_lock);
    if ((uint64_t)h < g_start || (uint64_t)h >= g_end || h->magic != HDR_MAGIC)
        kern::panic("kfree: invalid pointer %p", p);
    if (!h->used) kern::panic("kfree: double free of %p", p);
    Footer* f = footer_of(h);
    if (f->magic != HDR_MAGIC || f->size != h->size) kern::panic("kfree: heap overflow detected at %p", p);
    g_stats.used_bytes -= h->size;
    g_stats.live_allocations--;
#ifdef MOS_DEBUG
    memset(h + 1, 0xDD, h->size - sizeof(Header) - sizeof(Footer));
#endif
    set_block(h, h->size, false);
    h = coalesce(h);
    list_insert(h);
}

void* kmalloc_aligned(size_t size, size_t align) {
    if (align <= 16) return kmalloc(size);
    if (size > KERNEL_HEAP_MAX || align > KERNEL_HEAP_MAX) return nullptr;
    uint8_t* raw = (uint8_t*)kmalloc(size + align + sizeof(Header));
    if (!raw) return nullptr;
    uint8_t* aligned = (uint8_t*)align_up((uint64_t)raw + sizeof(Header), align);
    Header* marker = (Header*)aligned - 1;
    marker->magic = ALN_MAGIC;
    marker->used = 1;
    marker->size = aligned - raw;
    return aligned;
}

void* kcalloc(size_t n, size_t size) {
    if (size && n > (size_t)-1 / size) return nullptr;
    void* p = kmalloc(n * size);
    if (p) memset(p, 0, n * size);
    return p;
}

void* krealloc(void* p, size_t size) {
    if (!p) return kmalloc(size);
    Header* h = (Header*)p - 1;
    uint64_t old = h->magic == ALN_MAGIC ? 0 : h->size - sizeof(Header) - sizeof(Footer);
    if (h->magic == ALN_MAGIC) {
        Header* rh = (Header*)((uint8_t*)p - h->size) - 1;
        old = rh->size - sizeof(Header) - sizeof(Footer) - h->size;
    }
    if (size <= old) return p;
    void* n = kmalloc(size);
    if (!n) return nullptr;
    memcpy(n, p, old);
    kfree(p);
    return n;
}

HeapStats heap_stats() {
    kern::IrqLockGuard g(g_lock);
    return g_stats;
}

bool heap_check() {
    kern::IrqLockGuard g(g_lock);
    Header* h = (Header*)g_start;
    while (h->size) {
        if (h->magic != HDR_MAGIC) return false;
        Footer* f = footer_of(h);
        if (f->magic != HDR_MAGIC || f->size != h->size || f->used != h->used) return false;
        h = next_block(h);
        if ((uint64_t)h >= g_end) return false;
    }
    return (uint64_t)h == g_end - sizeof(Header);
}

} // namespace mm

// ---- C++ allocation operators for kernel code
void* operator new(size_t n) { return mm::kmalloc(n); }
void* operator new[](size_t n) { return mm::kmalloc(n); }
void operator delete(void* p) noexcept { mm::kfree(p); }
void operator delete[](void* p) noexcept { mm::kfree(p); }
void operator delete(void* p, size_t) noexcept { mm::kfree(p); }
void operator delete[](void* p, size_t) noexcept { mm::kfree(p); }
