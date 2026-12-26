// The page cache behind MAP_SHARED file mappings: one frame per (file, page) that every shared
// mapping of the page maps (PTE_PCACHE), so all processes see each other's stores at once.
// read() and write() on the file stay coherent with it: a write copies its bytes into the
// cached pages, a read takes cached pages over what the file system returned (they may hold
// stores not yet written back). The cache holds one reference to each frame and every mapping
// one more; a page that no mapping holds any more is dropped by pcache_prune (after munmap,
// exit and exec), so a page only lives while it is mapped and an inode number cannot be
// reused under it (an open file keeps its inode).
#include "fs/pcache.h"
#include "fs/file.h"
#include "mm/mm.h"
#include "core/spinlock.h"
#include "mos_common.h"

namespace fs {

namespace {

struct Page {
    void* dev;
    uint64_t ino, idx;
    uint64_t frame;
    Page* next;
};

constexpr int BUCKETS = 1024;
constexpr int KEYS = 256;

kern::IrqSpinlock g_lock;
Page* g_hash[BUCKETS];
uint32_t g_key_pages[KEYS]; // cached pages per file hash: reads of other files skip the lock
uint32_t g_key_gen[KEYS];   // bumped by every write or truncate of a file with this hash
pcache_stats g_stats;

inline uint32_t key_hash(void* dev, uint64_t ino) {
    uint64_t h = ((uint64_t)(uintptr_t)dev >> 4) * 0x9E3779B97F4A7C15ull ^ ino * 0xC2B2AE3D27D4EB4Full;
    return (uint32_t)(h >> 40) % KEYS;
}
inline uint32_t page_hash(void* dev, uint64_t ino, uint64_t idx) {
    return (key_hash(dev, ino) * 31 + (uint32_t)idx * 0x9E3779B1u) % BUCKETS;
}

Page* find_locked(void* dev, uint64_t ino, uint64_t idx) {
    for (Page* p = g_hash[page_hash(dev, ino, idx)]; p; p = p->next)
        if (p->dev == dev && p->ino == ino && p->idx == idx) return p;
    return nullptr;
}

// Call fn(page, page_offset, buf_offset, len) for every cached page in [off, off + n).
template <class Fn> void each_page_locked(void* dev, uint64_t ino, uint64_t off, uint64_t n, Fn fn) {
    uint64_t end = off + n;
    for (uint64_t idx = off / mm::PAGE_SIZE; idx * mm::PAGE_SIZE < end; idx++) {
        Page* p = find_locked(dev, ino, idx);
        if (!p) continue;
        uint64_t ps = idx * mm::PAGE_SIZE, s = off > ps ? off : ps, e = end < ps + mm::PAGE_SIZE ? end : ps + mm::PAGE_SIZE;
        fn(p, s - ps, s - off, e - s);
    }
}

} // namespace

int pcache_get(File* f, uint64_t idx, uint64_t* frame) {
    void* dev = f->cache_dev;
    uint64_t ino = f->cache_ino;
    uint32_t k = key_hash(dev, ino);
    for (;;) {
        uint32_t gen;
        {
            kern::IrqLockGuard g(g_lock);
            if (Page* p = find_locked(dev, ino, idx)) {
                if (!mm::page_ref(p->frame)) return -MOS_ENOMEM;
                g_stats.hits++;
                *frame = p->frame;
                return 0;
            }
            gen = g_key_gen[k];
        }
        Page* np = (Page*)mm::kmalloc(sizeof(Page));
        uint64_t fr = np ? mm::alloc_user_page() : 0; // zeroed: past the end of the file reads as zeros
        if (!fr) {
            mm::kfree(np);
            return -MOS_ENOMEM;
        }
        int64_t r = file_pread(f, mm::phys_to_virt<uint8_t>(fr), mm::PAGE_SIZE, idx * mm::PAGE_SIZE);
        if (r < 0) {
            mm::free_page(fr);
            mm::kfree(np);
            return (int)r;
        }
        bool raced = false;
        {
            kern::IrqLockGuard g(g_lock);
            // the file changed while it was read, or another fault filled the page first
            if (g_key_gen[k] != gen || find_locked(dev, ino, idx)) {
                raced = true;
            } else if (mm::page_ref(fr)) { // the cache's reference and the caller's
                *np = {dev, ino, idx, fr, nullptr};
                uint32_t h = page_hash(dev, ino, idx);
                np->next = g_hash[h];
                g_hash[h] = np;
                g_key_pages[k]++;
                g_stats.pages++;
                g_stats.fills++;
                *frame = fr;
                return 0;
            }
        }
        mm::free_page(fr);
        mm::kfree(np);
        if (!raced) return -MOS_ENOMEM;
    }
}

void pcache_write(void* dev, uint64_t ino, uint64_t off, const void* buf, size_t n) {
    uint32_t k = key_hash(dev, ino);
    kern::IrqLockGuard g(g_lock);
    g_key_gen[k]++;
    if (!g_key_pages[k] || !n) return;
    each_page_locked(dev, ino, off, n, [&](Page* p, uint64_t po, uint64_t bo, uint64_t len) {
        // write-back of a mapped page writes the frame itself: memmove copes with that
        memmove(mm::phys_to_virt<uint8_t>(p->frame) + po, (const uint8_t*)buf + bo, len);
    });
}

void pcache_read(void* dev, uint64_t ino, uint64_t off, void* buf, size_t n) {
    uint32_t k = key_hash(dev, ino);
    if (!n || !__atomic_load_n(&g_key_pages[k], __ATOMIC_ACQUIRE)) return;
    kern::IrqLockGuard g(g_lock);
    each_page_locked(dev, ino, off, n, [&](Page* p, uint64_t po, uint64_t bo, uint64_t len) {
        memcpy((uint8_t*)buf + bo, mm::phys_to_virt<uint8_t>(p->frame) + po, len);
    });
}

void pcache_truncate(void* dev, uint64_t ino, uint64_t size) {
    uint32_t k = key_hash(dev, ino);
    kern::IrqLockGuard g(g_lock);
    g_key_gen[k]++;
    if (!g_key_pages[k]) return;
    // what lies past the new end reads as zeros, in the mappings as in the file
    for (int b = 0; b < BUCKETS; b++)
        for (Page* p = g_hash[b]; p; p = p->next) {
            if (p->dev != dev || p->ino != ino) continue;
            uint64_t ps = p->idx * mm::PAGE_SIZE;
            if (ps + mm::PAGE_SIZE <= size) continue;
            uint64_t from = size > ps ? size - ps : 0;
            memset(mm::phys_to_virt<uint8_t>(p->frame) + from, 0, mm::PAGE_SIZE - from);
        }
}

void pcache_prune() {
    Page* dead = nullptr;
    {
        kern::IrqLockGuard g(g_lock);
        if (!g_stats.pages) return;
        for (int b = 0; b < BUCKETS; b++)
            for (Page** pp = &g_hash[b]; *pp;) {
                Page* p = *pp;
                if (mm::page_owners(p->frame) > 1) { // still mapped somewhere
                    pp = &p->next;
                    continue;
                }
                *pp = p->next;
                g_key_pages[key_hash(p->dev, p->ino)]--;
                g_stats.pages--;
                p->next = dead;
                dead = p;
            }
    }
    while (dead) {
        Page* n = dead->next;
        mm::free_page(dead->frame);
        mm::kfree(dead);
        dead = n;
    }
}

void pcache_info(pcache_stats* out) {
    kern::IrqLockGuard g(g_lock);
    *out = g_stats;
}

} // namespace fs
