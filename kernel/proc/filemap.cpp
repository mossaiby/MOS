// MAP_SHARED, writable file mappings: remember which file each range came from, and write the
// pages the process changed (the CPU's dirty bit) back to it.
#include "proc/process.h"
#include "fs/file.h"
#include "fs/pcache.h"
#include "arch/arch.h"
#include "mm/mm.h"
#include "mos_common.h"
#include "core/log.h"

namespace proc {

struct FileMap {
    uint64_t va, len;
    fs::File* file;
    uint64_t off;        // file offset of va
    FileMap* next;
};

// The file's size, or a negative error (nothing is written back then: no page is cleaned).
static int64_t file_size(fs::File* f) {
    mos_stat st;
    if (!f->ops->stat) return 0;
    int r = f->ops->stat(f, &st);
    return r < 0 ? r : (int64_t)st.size;
}

int filemap_add(Process* p, uint64_t va, uint64_t len, fs::File* f, uint64_t off) {
    FileMap* m = (FileMap*)mm::kcalloc(1, sizeof(FileMap));
    if (!m) return -MOS_ENOMEM;
    fs::file_ref(f);
    m->va = va;
    m->len = len;
    m->file = f;
    m->off = off;
    sched::MutexGuard g(p->filemap_lock);
    m->next = p->filemaps;
    p->filemaps = m;
    return 0;
}

uint64_t g_bg_written; // pages kpaged wrote back (swap.cpp reports it)

// How kpaged writes back (filemap_writeback): pages changed at least expire_ms ago; young
// counts the dirty pages left for later.
struct Aging {
    uint64_t now, expire_ms;
    uint64_t* young;
};

// Write back the dirty pages of m inside [s, e). Pages past the end of the file are not
// written (the file does not grow). Returns 0 or the first error. foreign: p's threads may be
// running elsewhere (kpaged), so every CPU drops the dirty entries before the copy. With
// aging, pages of a cached file changed less than expire_ms ago stay dirty (a file without
// a page cache has no age: it is written at once).
static int sync_one(Process* p, FileMap* m, uint64_t s, uint64_t e, bool foreign = false,
                    uint64_t* written = nullptr, const Aging* age = nullptr) {
    if (s < m->va) s = m->va;
    if (e > m->va + m->len) e = m->va + m->len;
    if (s >= e) return 0;
    int64_t fsize = file_size(m->file);
    if (fsize < 0) return (int)fsize;
    uint64_t size = (uint64_t)fsize;
    void* cdev = m->file->cache_dev;
    uint64_t cino = m->file->cache_ino;
    int err = 0;
    constexpr int BATCH = 32;
    uint64_t vas[BATCH];
    uint8_t* buf = nullptr; // for runs of pages, made when first needed (none: a page at a time)
    bool no_buf = false;
    for (uint64_t va = s; va < e;) {
        int n = 0;
        for (; va < e && n < BATCH; va += mm::PAGE_SIZE) {
            if (age && cdev) {
                if (!mm::is_dirty(p->as, va, nullptr)) continue;
                uint64_t idx = (m->off + (va - m->va)) / mm::PAGE_SIZE;
                uint64_t since = fs::pcache_dirty_since(cdev, cino, idx, age->now);
                if (age->now - since < age->expire_ms) {
                    ++*age->young;
                    continue;
                }
            }
            if (mm::test_and_clear_dirty(p->as, va, nullptr)) vas[n++] = va;
        }
        if (!n) continue;
        // other threads' CPUs must see the clean bit before the copy, so a write that races
        // with it marks the page dirty again
        if (foreign || p->live_threads > 1) arch::tlb_shootdown();
        if (n > 1 && !buf && !no_buf) no_buf = !(buf = (uint8_t*)mm::kmalloc(BATCH * mm::PAGE_SIZE));
        // a run of consecutive pages goes out in one write (one file system transaction):
        // a write per page costs a journal commit each, seconds per megabyte on slow disks
        for (int i = 0; i < n;) {
            uint64_t fo = m->off + (vas[i] - m->va);
            if (fo >= size) break; // the rest are past the end too
            int j = i + 1;
            if (buf)
                while (j < n && vas[j] == vas[j - 1] + mm::PAGE_SIZE && fo + (j - i) * mm::PAGE_SIZE < size) j++;
            size_t k = 0;
            const uint8_t* src = nullptr;
            int got = 0;
            for (int q = i; q < j; q++) {
                uint64_t pa = mm::translate(p->as, vas[q]);
                if (!pa) break; // gone meanwhile: stop the run before it
                uint64_t po = fo + (q - i) * mm::PAGE_SIZE;
                size_t c = size - po < mm::PAGE_SIZE ? (size_t)(size - po) : mm::PAGE_SIZE;
                const uint8_t* pg = mm::phys_to_virt<uint8_t>(pa & mm::PTE_ADDR_MASK);
                if (j - i == 1) src = pg;
                else memcpy(buf + k, pg, c);
                k += c;
                got++;
            }
            if (!got) { // the first page is gone: skip it
                i++;
                continue;
            }
            int64_t w = fs::file_pwrite(m->file, src ? src : buf, k, fo);
            if (w < 0) { // the pages stay dirty, so a later write-back tries them again
                for (int q = i; q < i + got; q++) mm::set_dirty(p->as, vas[q]);
                if (!err) err = (int)w;
                static int reported;
                if (reported < 8 && __atomic_fetch_add(&reported, 1, __ATOMIC_RELAXED) < 8)
                    LOG("filemap", "pid %d: writing back %d page(s) at offset %lu failed (error %d)", p->pid, got,
                        (unsigned long)fo, (int)w);
            }
            for (int q = 0; w >= 0 && q < got; q++) {
                if (written) ++*written;
                if (cdev) fs::pcache_cleaned(cdev, cino, fo / mm::PAGE_SIZE + q);
            }
            i += got;
        }
    }
    if (buf) mm::kfree(buf);
    return err;
}

int filemap_sync(Process* p, uint64_t va, uint64_t len) {
    sched::MutexGuard g(p->filemap_lock);
    int err = 0;
    for (FileMap* m = p->filemaps; m; m = m->next) {
        int r = sync_one(p, m, va, va + len);
        if (r && !err) err = r;
    }
    return err;
}

uint64_t filemap_writeback(Process* p, uint64_t now, uint64_t expire_ms, uint64_t* young) {
    sched::MutexGuard g(p->filemap_lock);
    uint64_t n = 0;
    Aging a = {now, expire_ms, young};
    for (FileMap* m = p->filemaps; m; m = m->next)
        sync_one(p, m, m->va, m->va + m->len, true, &n, expire_ms ? &a : nullptr);
    g_bg_written += n;
    return n;
}

void filemap_remove(Process* p, uint64_t va, uint64_t len) {
    uint64_t s = va, e = va + len;
    sched::MutexGuard g(p->filemap_lock);
    FileMap** link = &p->filemaps;
    while (FileMap* m = *link) {
        uint64_t ms = m->va, me = m->va + m->len;
        if (e <= ms || s >= me) {
            link = &m->next;
            continue;
        }
        sync_one(p, m, s, e);
        if (s <= ms && e >= me) { // all of it
            *link = m->next;
            fs::file_unref(m->file);
            mm::kfree(m);
            continue;
        }
        if (s > ms && e < me) { // a hole in the middle: split
            FileMap* t = (FileMap*)mm::kcalloc(1, sizeof(FileMap));
            if (t) {
                fs::file_ref(m->file);
                t->file = m->file;
                t->va = e;
                t->len = me - e;
                t->off = m->off + (e - ms);
                t->next = m->next;
                m->next = t;
            } // out of memory: the tail is no longer written back
            m->len = s - ms;
        } else if (s <= ms) { // the head
            m->off += e - ms;
            m->va = e;
            m->len = me - e;
        } else { // the tail
            m->len = s - ms;
        }
        link = &m->next;
    }
}

int filemap_copy(Process* c, Process* p) {
    sched::MutexGuard g(p->filemap_lock);
    FileMap** tail = &c->filemaps;
    for (FileMap* m = p->filemaps; m; m = m->next) {
        FileMap* d = (FileMap*)mm::kcalloc(1, sizeof(FileMap));
        if (!d) return -MOS_ENOMEM; // the caller discards what was copied
        *d = *m;
        d->next = nullptr;
        fs::file_ref(d->file);
        *tail = d;
        tail = &d->next;
    }
    return 0;
}

void filemap_discard(Process* p) {
    sched::MutexGuard g(p->filemap_lock);
    while (FileMap* m = p->filemaps) {
        p->filemaps = m->next;
        fs::file_unref(m->file);
        mm::kfree(m);
    }
}

void filemap_release_all(Process* p) {
    sched::MutexGuard g(p->filemap_lock);
    while (FileMap* m = p->filemaps) {
        p->filemaps = m->next;
        sync_one(p, m, m->va, m->va + m->len);
        fs::file_unref(m->file);
        mm::kfree(m);
    }
}

} // namespace proc
