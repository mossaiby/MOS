// mmap regions and demand paging. mmap only records a region; the first touch of each page
// faults, and vma_fault fills it (zeroed, or read from the file) and maps it. Regions are
// cut by munmap and MAP_FIXED, split by mprotect, copied by fork and dropped at exec and exit.
//
// The list is guarded by an interrupt-safe spinlock (procfs reads it under the scheduler lock).
// A fault copies its region out, reads the file without the lock, and maps the page only if
// no region shrank or changed meanwhile (vma_gen): a page never appears in a hole munmap made.
#include "proc/process.h"
#include "fs/file.h"
#include "fs/pcache.h"
#include "arch/arch.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace proc {

struct Vma {
    uint64_t va, len;
    uint64_t flags;      // mm::PTE_USER (any access), mm::PTE_WRITE, mm::PTE_NX
    fs::File* file;      // null: anonymous (zero-filled)
    uint64_t off;        // file offset of va
    bool shared, maywrite;
    Vma* next;           // address order
};

static Vma* vma_find_locked(Process* p, uint64_t va) {
    for (Vma* v = p->vmas; v && v->va <= va; v = v->next)
        if (va < v->va + v->len) return v;
    return nullptr;
}

static void free_list(Vma* v) {
    while (v) {
        Vma* n = v->next;
        fs::file_unref(v->file);
        mm::kfree(v);
        v = n;
    }
}

// Join neighbours in [s, e] that continue each other with the same protection, so mprotect
// back and forth does not leave the range in pieces. The nodes taken out go to *freed.
static void merge_locked(Process* p, uint64_t s, uint64_t e, Vma** freed) {
    for (Vma* v = p->vmas; v && v->va <= e; ) {
        Vma* n = v->next;
        if (n && v->va + v->len >= s && v->va + v->len == n->va && v->flags == n->flags &&
            v->file == n->file && v->shared == n->shared && v->maywrite == n->maywrite &&
            (!v->file || v->off + v->len == n->off)) {
            v->len += n->len;
            v->next = n->next;
            n->next = *freed;
            *freed = n;
            continue; // v may join its new neighbour too
        }
        v = n;
    }
}

// A copy of v for [va, v->va + v->len), linked after v; v keeps the part below va.
static void split_locked(Vma* v, uint64_t va, Vma* r) {
    *r = *v;
    r->va = va;
    r->len = v->va + v->len - va;
    r->off = v->off + (va - v->va);
    if (r->file) fs::file_ref(r->file);
    v->len = va - v->va;
    v->next = r;
}

int vma_add(Process* p, uint64_t va, uint64_t len, uint64_t flags, fs::File* f, uint64_t off, bool shared,
            bool maywrite) {
    Vma* v = (Vma*)mm::kcalloc(1, sizeof(Vma));
    if (!v) return -MOS_ENOMEM;
    if (f) fs::file_ref(f);
    v->va = va;
    v->len = len;
    v->flags = flags & (mm::PTE_USER | mm::PTE_WRITE | mm::PTE_NX);
    v->file = f;
    v->off = off;
    v->shared = shared;
    v->maywrite = maywrite;
    kern::IrqLockGuard g(p->vma_lock);
    Vma** pp = &p->vmas;
    while (*pp && (*pp)->va < va) pp = &(*pp)->next;
    v->next = *pp;
    *pp = v;
    return 0;
}

int vma_remove(Process* p, uint64_t va, uint64_t len) {
    uint64_t s = va, e = va + len;
    Vma* spare = (Vma*)mm::kcalloc(1, sizeof(Vma));
    Vma* dead = nullptr;
    {
        kern::IrqLockGuard g(p->vma_lock);
        for (Vma** pp = &p->vmas; *pp;) {
            Vma* v = *pp;
            uint64_t vs = v->va, ve = v->va + v->len;
            if (ve <= s || vs >= e) {
                pp = &v->next;
            } else if (vs < s && ve > e) { // a hole in the middle
                if (!spare) return -MOS_ENOMEM;
                split_locked(v, s, spare);
                Vma* r = spare;
                spare = nullptr;
                r->off += e - s;
                r->va = e;
                r->len = ve - e;
                break;
            } else if (vs < s) {
                v->len = s - vs;
                pp = &v->next;
            } else if (ve > e) {
                v->off += e - vs;
                v->va = e;
                v->len = ve - e;
                pp = &v->next;
            } else {
                *pp = v->next;
                v->next = dead;
                dead = v;
            }
        }
        p->vma_gen++;
    }
    mm::kfree(spare);
    free_list(dead);
    return 0;
}

void vma_release_all(Process* p) {
    Vma* all;
    {
        kern::IrqLockGuard g(p->vma_lock);
        all = p->vmas;
        p->vmas = nullptr;
        p->vma_gen++;
    }
    free_list(all);
}

int vma_copy(Process* c, Process* p) {
    for (;;) {
        int n = 0;
        {
            kern::IrqLockGuard g(p->vma_lock);
            for (Vma* v = p->vmas; v; v = v->next) n++;
        }
        Vma* pool = nullptr;
        for (int i = 0; i < n; i++) {
            Vma* v = (Vma*)mm::kcalloc(1, sizeof(Vma));
            if (!v) {
                free_list(pool);
                return -MOS_ENOMEM;
            }
            v->next = pool;
            pool = v;
        }
        bool done = false;
        {
            kern::IrqLockGuard g(p->vma_lock);
            int now = 0;
            for (Vma* v = p->vmas; v; v = v->next) now++;
            if (now == n) { // else another thread mapped or unmapped meanwhile: count again
                Vma** tail = &c->vmas;
                for (Vma* v = p->vmas; v; v = v->next) {
                    Vma* d = pool;
                    pool = pool->next;
                    *d = *v;
                    d->next = nullptr;
                    if (d->file) fs::file_ref(d->file);
                    *tail = d;
                    tail = &d->next;
                }
                done = true;
            }
        }
        free_list(pool); // what is left (all of it after a change)
        if (done) return 0;
    }
}

int vma_fault(Process* p, uint64_t addr, bool write) {
    uint64_t pg = mm::align_down(addr, mm::PAGE_SIZE);
    if (int s = swap_in(p, pg)) return s; // written to swap space: read it back
    for (;;) {
        Vma v;
        uint64_t gen;
        {
            kern::IrqLockGuard g(p->vma_lock);
            Vma* r = vma_find_locked(p, pg);
            if (!r) return 0;
            v = *r;
            gen = p->vma_gen;
            if (!(v.flags & mm::PTE_USER) || (write && !(v.flags & mm::PTE_WRITE))) return -1; // PROT_NONE
            if (v.file) fs::file_ref(v.file);
        }
        // allocating (the OOM killer) and reading the file may sleep
        if (!arch::irqs_enabled()) {
            fs::file_unref(v.file);
            return -1;
        }
        uint64_t frame = 0;
        uint64_t extra = 0;
        if (v.shared) extra = mm::PTE_PCACHE; // one frame for every process that shares the mapping
        if (v.file && v.shared && v.file->cache_dev) {
            int r = fs::pcache_get(v.file, (v.off + (pg - v.va)) / mm::PAGE_SIZE, &frame);
            fs::file_unref(v.file);
            if (r == -MOS_ENOMEM) {
                if (!oom_recover(p)) return -1;
                continue;
            }
            if (r < 0) return -1;
            if (!(v.flags & mm::PTE_NX)) arch::sync_icache((uint64_t)mm::phys_to_virt<uint8_t>(frame), mm::PAGE_SIZE);
            v.file = nullptr; // filled
        } else if (v.file && v.shared) {
            extra = 0; // a file without a page cache: a copy per process, written back on sync
        }
        if (!frame) frame = mm::alloc_user_page(); // zeroed
        if (!frame) {
            fs::file_unref(v.file);
            if (!oom_recover(p)) return -1;
            continue;
        }
        if (v.file) {
            uint8_t* k = mm::phys_to_virt<uint8_t>(frame);
            int64_t r = fs::file_pread(v.file, k, mm::PAGE_SIZE, v.off + (pg - v.va)); // past the end: zeros
            fs::file_unref(v.file);
            if (r < 0) {
                mm::free_page(frame);
                return -1;
            }
            if (r > 0 && !(v.flags & mm::PTE_NX)) arch::sync_icache((uint64_t)k, (size_t)r);
        }
        // a write fault dirties the page at once: no second fault to set the dirty state
        uint64_t fl = v.flags | extra | (write ? (uint64_t)mm::PTE_DIRTY : 0);
        int m = -2;
        {
            kern::IrqLockGuard g(p->vma_lock);
            if (gen == p->vma_gen) m = mm::map_user_page_new(p->as, pg, frame, fl);
        }
        if (m == 1) return 1;
        mm::free_page(frame);
        if (extra) fs::pcache_prune();             // the page may have no mapping left
        if (m == 0) return 1;                      // another thread filled it first
        if (m == -1 && !oom_recover(p)) return -1; // no memory for a page table
    }
}

bool vma_write_ok(Process* p, uint64_t addr) {
    kern::IrqLockGuard g(p->vma_lock);
    Vma* v = vma_find_locked(p, addr);
    return !v || (v->flags & mm::PTE_WRITE);
}

bool vma_covers(Process* p, uint64_t va, uint64_t len) {
    uint64_t at = va, e = va + len;
    kern::IrqLockGuard g(p->vma_lock);
    for (Vma* v = p->vmas; v && at < e; v = v->next) {
        if (v->va + v->len <= at) continue;
        if (v->va > at) return false;
        at = v->va + v->len;
    }
    return at >= e;
}

int vma_protect(Process* p, uint64_t va, uint64_t len, uint64_t flags) {
    flags &= mm::PTE_USER | mm::PTE_WRITE | mm::PTE_NX;
    uint64_t s = va, e = va + len;
    Vma* spare[2] = {(Vma*)mm::kcalloc(1, sizeof(Vma)), (Vma*)mm::kcalloc(1, sizeof(Vma))};
    int err = 0;
    Vma* freed = nullptr;
    {
        kern::IrqLockGuard g(p->vma_lock);
        uint64_t at = s;
        for (Vma* v = p->vmas; v && at < e; v = v->next) {
            if (v->va + v->len <= at) continue;
            if (v->va > at) break;
            if ((flags & mm::PTE_WRITE) && !v->maywrite) err = -MOS_EACCES;
            at = v->va + v->len;
        }
        if (!err && at < e) err = -MOS_ENOMEM; // not all mapped
        if (!err && (!spare[0] || !spare[1])) err = -MOS_ENOMEM;
        int used = 0;
        for (Vma* v = p->vmas; !err && v && v->va < e; v = v->next) {
            if (v->va + v->len <= s) continue;
            if (v->va < s) { // keep the part below s; the rest is handled next round
                split_locked(v, s, spare[used++]);
                continue;
            }
            if (v->va + v->len > e) split_locked(v, e, spare[used++]);
            v->flags = flags;
        }
        if (!err) {
            for (int i = 0; i < used; i++) spare[i] = nullptr;
            merge_locked(p, s, e, &freed);
            p->vma_gen++;
        }
    }
    free_list(freed); // the merged nodes' file references: the kept node holds one
    mm::kfree(spare[0]);
    mm::kfree(spare[1]);
    return err;
}

bool vma_swappable_locked(Process* p, uint64_t va) {
    Vma* v = vma_find_locked(p, va);
    return !v || !v->file || !v->shared; // shared file pages are written back from their frames
}

int vma_list(Process* p, VmaInfo* out, int max) {
    kern::IrqLockGuard g(p->vma_lock);
    int n = 0;
    for (Vma* v = p->vmas; v && n < max; v = v->next)
        out[n++] = {v->va, v->len, v->flags, v->file != nullptr, v->shared};
    return n;
}

} // namespace proc
