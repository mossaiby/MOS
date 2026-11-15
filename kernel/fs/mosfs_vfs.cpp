// MOSFS volumes in the VFS: block cache, locking and File objects around common/mosfs_core.
//
// The block cache is write-back. Every dirty block carries a stamp; blocks are written to
// disk in stamp order, which is what the journal needs (mosfs_core.h): a metadata write
// takes a new stamp, a file-data write keeps the stamp of its first unflushed write, so
// data always reaches the disk before the commit that exposes it, and home locations
// after their commit block. Dirty blocks are flushed by mosfs_sync (journal checkpoints),
// when the cache runs out of clean blocks, and every FLUSH_INTERVAL_MS by the "fsflush"
// thread; consecutive blocks are merged into larger device writes.
#include "fs/vfs.h"
#include "fs/file.h"
#include "drivers/block.h"
#include "drivers/rtc.h"
#include "sched/sync.h"
#include "core/log.h"
#include "core/list.h"
#include "mm/mm.h"
#include "mos_common.h"
#include "mosfs_core.h"
#include "core/new.h"

namespace fs {

// ---- write-back block cache (per volume, protected by the volume lock)
static constexpr int CACHE_BLOCKS = 1024; // 4 MiB per volume
static constexpr int HASH = 256;
static constexpr int MERGE_BLOCKS = 16;   // up to 64 KiB per device write
static constexpr uint64_t FLUSH_INTERVAL_MS = 5000;

struct CacheEntry {
    uint32_t block;
    bool valid;
    bool dirty;
    uint64_t stamp;
    uint8_t* data;
    CacheEntry* hnext;
    ListNode lru;
};

struct Volume {
    mosfs fs;
    sched::Mutex lock;
    dev::BlockDevice* bd;
    CacheEntry* entries;
    CacheEntry* hash[HASH];
    List lru; // front = most recent
    CacheEntry** sortbuf;   // flush order scratch
    uint8_t* mergebuf;
    uint64_t clock;
    int dirty;
    uint64_t hits, misses, flushes, block_writes, device_writes;
};

static Volume* g_volumes[8];
static int g_nvolumes;

static CacheEntry* cache_lookup(Volume* v, uint32_t b) {
    for (CacheEntry* e = v->hash[b % HASH]; e; e = e->hnext)
        if (e->valid && e->block == b) return e;
    return nullptr;
}

static void cache_unhash(Volume* v, CacheEntry* e) {
    CacheEntry** pp = &v->hash[e->block % HASH];
    while (*pp && *pp != e) pp = &(*pp)->hnext;
    if (*pp) *pp = e->hnext;
    e->valid = false;
}

// Write all dirty blocks in stamp order, merging runs of consecutive block numbers.
static int cache_flush(Volume* v) {
    if (!v->dirty) return 0;
    int n = 0;
    for (int i = 0; i < CACHE_BLOCKS; i++)
        if (v->entries[i].dirty) v->sortbuf[n++] = &v->entries[i];
    for (int gap = n / 2; gap > 0; gap /= 2) // shell sort by stamp
        for (int i = gap; i < n; i++) {
            CacheEntry* t = v->sortbuf[i];
            int j = i;
            for (; j >= gap && v->sortbuf[j - gap]->stamp > t->stamp; j -= gap) v->sortbuf[j] = v->sortbuf[j - gap];
            v->sortbuf[j] = t;
        }
    v->flushes++;
    for (int i = 0; i < n;) {
        int run = 1;
        while (i + run < n && run < MERGE_BLOCKS && v->sortbuf[i + run]->block == v->sortbuf[i]->block + (uint32_t)run)
            run++;
        const void* src = v->sortbuf[i]->data;
        if (run > 1) {
            for (int k = 0; k < run; k++)
                memcpy(v->mergebuf + (size_t)k * MOSFS_BLOCK_SIZE, v->sortbuf[i + k]->data, MOSFS_BLOCK_SIZE);
            src = v->mergebuf;
        }
        int r = dev::block_write(v->bd, (uint64_t)v->sortbuf[i]->block * 8, 8 * run, src);
        if (r) return r; // remaining blocks stay dirty (and in order)
        for (int k = 0; k < run; k++) v->sortbuf[i + k]->dirty = false;
        v->dirty -= run;
        v->block_writes += run;
        v->device_writes++;
        i += run;
    }
    return 0;
}

// Least recently used clean entry; if every entry is dirty, flush first.
static CacheEntry* cache_victim(Volume* v) {
    for (ListNode* n = v->lru.head.prev; n != &v->lru.head; n = n->prev) {
        CacheEntry* e = container_of(n, CacheEntry, lru);
        if (!e->dirty) {
            if (e->valid) cache_unhash(v, e);
            return e;
        }
    }
    if (cache_flush(v)) return nullptr;
    CacheEntry* e = container_of(v->lru.head.prev, CacheEntry, lru);
    if (e->valid) cache_unhash(v, e);
    return e;
}

static void cache_touch(Volume* v, CacheEntry* e) {
    v->lru.remove(&e->lru);
    v->lru.push_front(&e->lru);
}

static void cache_insert(Volume* v, CacheEntry* e, uint32_t b) {
    e->block = b;
    e->valid = true;
    e->hnext = v->hash[b % HASH];
    v->hash[b % HASH] = e;
    cache_touch(v, e);
}

static int vol_read(void* ctx, uint32_t b, void* buf) {
    Volume* v = (Volume*)ctx;
    if (CacheEntry* e = cache_lookup(v, b)) {
        v->hits++;
        memcpy(buf, e->data, MOSFS_BLOCK_SIZE);
        cache_touch(v, e);
        return 0;
    }
    v->misses++;
    CacheEntry* e = cache_victim(v);
    if (!e) return -MOS_EIO;
    int r = dev::block_read(v->bd, (uint64_t)b * 8, 8, e->data);
    if (r) return r;
    cache_insert(v, e, b);
    memcpy(buf, e->data, MOSFS_BLOCK_SIZE);
    return 0;
}

static int cache_write(Volume* v, uint32_t b, const void* buf, bool data) {
    CacheEntry* e = cache_lookup(v, b);
    if (!e) {
        e = cache_victim(v);
        if (!e) return -MOS_EIO;
        cache_insert(v, e, b);
    } else {
        cache_touch(v, e);
    }
    memcpy(e->data, buf, MOSFS_BLOCK_SIZE);
    if (!(data && e->dirty)) e->stamp = ++v->clock; // file data keeps its first position
    if (!e->dirty) {
        e->dirty = true;
        v->dirty++;
    }
    return 0;
}

static int vol_write(void* ctx, uint32_t b, const void* buf) { return cache_write((Volume*)ctx, b, buf, false); }
static int vol_write_data(void* ctx, uint32_t b, const void* buf) { return cache_write((Volume*)ctx, b, buf, true); }
static int vol_sync(void* ctx) { return cache_flush((Volume*)ctx); }

static uint64_t vol_now(void*) { return dev::rtc::now(); }

// ---- open files
struct MFile {
    Volume* v;
    uint32_t ino;
    bool dir;
    uint32_t cookie;
};

static Volume* vol(Mount* m) { return (Volume*)m->priv; }

static void fill_stat(const mosfs_inode& in, uint32_t ino, mos_stat* st) {
    memset(st, 0, sizeof *st);
    st->size = in.size;
    st->type = (in.mode & MOSFS_TYPE_MASK) == MOSFS_TYPE_DIR ? MOS_FT_DIR : MOS_FT_FILE;
    st->mode = in.mode & MOSFS_PERM_MASK;
    st->inode = ino;
    st->links = in.links;
    st->mtime = in.mtime;
    st->ctime = in.ctime;
}

static int64_t mf_read(File* f, void* buf, size_t n) {
    auto* mf = (MFile*)f->priv;
    if (mf->dir) return -MOS_EISDIR;
    sched::MutexGuard g(mf->v->lock);
    int64_t r = mosfs_read(&mf->v->fs, mf->ino, f->offset, buf, n);
    if (r > 0) f->offset += r;
    return r;
}

static int64_t mf_write(File* f, const void* buf, size_t n) {
    auto* mf = (MFile*)f->priv;
    if (mf->dir) return -MOS_EISDIR;
    sched::MutexGuard g(mf->v->lock);
    if (f->flags & MOS_O_APPEND) {
        mosfs_inode in;
        if (mosfs_read_inode(&mf->v->fs, mf->ino, &in) == 0) f->offset = in.size;
    }
    int64_t r = mosfs_write(&mf->v->fs, mf->ino, f->offset, buf, n);
    if (r > 0) f->offset += r;
    return r;
}

static int64_t mf_seek(File* f, int64_t off, int whence) {
    auto* mf = (MFile*)f->priv;
    int64_t base = 0;
    if (whence == 1) base = (int64_t)f->offset;
    else if (whence == 2) {
        sched::MutexGuard g(mf->v->lock);
        mosfs_inode in;
        if (mosfs_read_inode(&mf->v->fs, mf->ino, &in)) return -MOS_EIO;
        base = (int64_t)in.size;
    } else if (whence != 0) return -MOS_EINVAL;
    if (base + off < 0) return -MOS_EINVAL;
    f->offset = (uint64_t)(base + off);
    if (mf->dir && whence == 0 && off == 0) mf->cookie = 0;
    return (int64_t)f->offset;
}

static int mf_readdir(File* f, mos_dirent* out, int max) {
    auto* mf = (MFile*)f->priv;
    if (!mf->dir) return -MOS_ENOTDIR;
    sched::MutexGuard g(mf->v->lock);
    int n = 0;
    while (n < max) {
        mosfs_dirent e;
        int r = mosfs_readdir(&mf->v->fs, mf->ino, &mf->cookie, &e);
        if (r < 0) return n ? n : r;
        if (r == 0) break;
        out[n].inode = e.inode;
        out[n].type = e.type;
        strlcpy(out[n].name, e.name, sizeof out[n].name);
        n++;
    }
    return n;
}

static int mf_stat(File* f, mos_stat* st) {
    auto* mf = (MFile*)f->priv;
    sched::MutexGuard g(mf->v->lock);
    mosfs_inode in;
    int r = mosfs_read_inode(&mf->v->fs, mf->ino, &in);
    if (!r) fill_stat(in, mf->ino, st);
    return r;
}

static void mf_close(File* f) { mm::kfree(f->priv); }

static const FileOps g_file_ops = {mf_read, mf_write, mf_seek, mf_readdir, mf_stat, nullptr, mf_close};

// ---- FsOps
static int m_open(Mount* m, const char* rel, uint32_t flags, uint32_t mode, File** out) {
    Volume* v = vol(m);
    sched::MutexGuard g(v->lock);
    uint32_t ino;
    int r = mosfs_lookup(&v->fs, rel, &ino);
    if (r == -MOS_ENOENT && (flags & MOS_O_CREAT)) {
        r = mosfs_create(&v->fs, rel, MOSFS_TYPE_FILE | (mode & 0777 ? mode & 0777 : 0644), &ino);
    } else if (r == 0 && (flags & MOS_O_CREAT) && (flags & MOS_O_EXCL)) {
        return -MOS_EEXIST;
    }
    if (r) return r;
    mosfs_inode in;
    if ((r = mosfs_read_inode(&v->fs, ino, &in))) return r;
    bool dir = (in.mode & MOSFS_TYPE_MASK) == MOSFS_TYPE_DIR;
    if (dir && (flags & MOS_O_ACCMODE) != MOS_O_RDONLY) return -MOS_EISDIR;
    if (!dir && (flags & MOS_O_DIRECTORY)) return -MOS_ENOTDIR;
    if (!dir && (flags & MOS_O_TRUNC) && (flags & MOS_O_ACCMODE) != MOS_O_RDONLY) {
        if ((r = mosfs_truncate(&v->fs, ino, 0))) return r;
    }
    auto* mf = (MFile*)mm::kcalloc(1, sizeof(MFile));
    if (!mf) return -MOS_ENOMEM;
    mf->v = v;
    mf->ino = ino;
    mf->dir = dir;
    File* f = file_new(&g_file_ops, mf, flags, dir ? MOS_FT_DIR : MOS_FT_FILE);
    if (!f) {
        mm::kfree(mf);
        return -MOS_ENOMEM;
    }
    *out = f;
    return 0;
}

static int m_stat(Mount* m, const char* rel, mos_stat* st) {
    Volume* v = vol(m);
    sched::MutexGuard g(v->lock);
    uint32_t ino;
    int r = mosfs_lookup(&v->fs, rel, &ino);
    mosfs_inode in;
    if (!r) r = mosfs_read_inode(&v->fs, ino, &in);
    if (!r) fill_stat(in, ino, st);
    return r;
}

static int m_mkdir(Mount* m, const char* rel, uint32_t mode) {
    Volume* v = vol(m);
    sched::MutexGuard g(v->lock);
    return mosfs_create(&v->fs, rel, MOSFS_TYPE_DIR | (mode & 0777 ? mode & 0777 : 0755), nullptr);
}

static int m_unlink(Mount* m, const char* rel) {
    Volume* v = vol(m);
    sched::MutexGuard g(v->lock);
    return mosfs_unlink(&v->fs, rel);
}

static int m_rmdir(Mount* m, const char* rel) {
    Volume* v = vol(m);
    sched::MutexGuard g(v->lock);
    return mosfs_rmdir(&v->fs, rel);
}

static int m_rename(Mount* m, const char* a, const char* b) {
    Volume* v = vol(m);
    sched::MutexGuard g(v->lock);
    return mosfs_rename(&v->fs, a, b);
}

static int m_truncate(Mount* m, const char* rel, uint64_t len) {
    Volume* v = vol(m);
    sched::MutexGuard g(v->lock);
    uint32_t ino;
    int r = mosfs_lookup(&v->fs, rel, &ino);
    return r ? r : mosfs_truncate(&v->fs, ino, len);
}

static int m_sync(Mount* m) {
    Volume* v = vol(m);
    sched::MutexGuard g(v->lock);
    return mosfs_sync(&v->fs, 1); // everything on disk, superblock marked clean; stays usable
}

static bool flush_paused();
// Periodic write-back: journal checkpoint + flush of every dirty block.
static void flush_thread(void*) {
    for (;;) {
        sched::sleep_ms(FLUSH_INTERVAL_MS);
        if (flush_paused()) continue;
        for (int i = 0; i < g_nvolumes; i++) {
            Volume* v = g_volumes[i];
            sched::MutexGuard g(v->lock);
            if (v->dirty) {
                int r = mosfs_sync(&v->fs, 0);
                if (r) kern::kprintf("[mosfs] write-back failed: %d\n", r);
            }
        }
    }
}

int mosfs_cache_info(int i, mosfs_cache_stats* out) {
    if (i < 0 || i >= g_nvolumes) return -MOS_ENODEV;
    Volume* v = g_volumes[i];
    sched::MutexGuard g(v->lock);
    out->dirty = (uint32_t)v->dirty;
    out->hits = v->hits;
    out->misses = v->misses;
    out->flushes = v->flushes;
    out->block_writes = v->block_writes;
    out->device_writes = v->device_writes;
    out->commits = v->fs.commits;
    out->checkpoints = v->fs.checkpoints;
    out->replayed = v->fs.replayed;
    out->journal = v->fs.journal;
    return 0;
}

static const FsOps g_ops = {m_open, m_stat, m_mkdir, m_unlink, m_rmdir, m_rename, m_truncate, m_sync};

static void report(void*, const char* msg) { kern::kprintf("[mosfs] check: %s\n", msg); }

int mosfs_mount_device(const char* prefix, const char* blockdev) {
    dev::BlockDevice* bd = dev::block_find(blockdev);
    if (!bd) return -MOS_ENODEV;
    void* mem = mm::kcalloc(1, sizeof(Volume));
    if (!mem) return -MOS_ENOMEM;
    Volume* v = new (mem) Volume();
    v->bd = bd;
    v->lru.init();
    v->entries = (CacheEntry*)mm::kcalloc(CACHE_BLOCKS, sizeof(CacheEntry));
    for (int i = 0; i < CACHE_BLOCKS; i++) {
        v->entries[i].data = (uint8_t*)mm::kmalloc_aligned(MOSFS_BLOCK_SIZE, 16);
        v->lru.push_back(&v->entries[i].lru);
    }
    v->sortbuf = (CacheEntry**)mm::kcalloc(CACHE_BLOCKS, sizeof(CacheEntry*));
    v->mergebuf = (uint8_t*)mm::kmalloc_aligned(MERGE_BLOCKS * MOSFS_BLOCK_SIZE, 16);
    if (!v->sortbuf || !v->mergebuf) return -MOS_ENOMEM;
    mosfs_dev d = {v, vol_read, vol_write, vol_now, mm::kmalloc, mm::kfree, vol_write_data, vol_sync};
    bool was_clean;
    {
        mosfs_super sb;
        if (vol_read(v, 0, &sb)) return -MOS_EIO;
        was_clean = sb.state == MOSFS_STATE_CLEAN;
    }
    int r = mosfs_mount(&v->fs, &d);
    if (r) {
        kern::kprintf("[mosfs] %s: not a MOSFS volume (%d)\n", blockdev, r);
        return r;
    }
    if (v->fs.replayed) kern::kprintf("[mosfs] %s: journal replayed %lu transaction(s)\n", blockdev, v->fs.replayed);
    if (!was_clean || v->fs.replayed) {
        int problems = mosfs_check(&v->fs, report, nullptr);
        kern::kprintf("[mosfs] %s: check after unclean shutdown: %d problem(s)\n", blockdev, problems);
    }
    mosfs_statfs s;
    mosfs_statfs_get(&v->fs, &s);
    LOG("mosfs", "%s: label '%s', %u/%u blocks free, %u/%u inodes free, %s", blockdev, s.label, s.free_blocks,
        s.total_blocks, s.free_inodes, s.inode_count,
        v->fs.journal ? "journaled, write-back cache" : "no journal, write-back cache");
    if (g_nvolumes < 8) g_volumes[g_nvolumes++] = v;
    if (g_nvolumes == 1) sched::start(sched::create_kernel_thread("fsflush", flush_thread, nullptr, sched::PRIO_LOW));
    return mount(prefix, &g_ops, v);
}

} // namespace fs

// ---- tests
#include "core/ktest.h"

namespace {
bool g_flush_paused; // keeps the periodic flusher out of the write-back test
dev::BlockDevice* g_raw_bd;
int raw_read(void*, uint32_t b, void* buf) { return dev::block_read(g_raw_bd, (uint64_t)b * 8, 8, buf); }
int raw_drop(void*, uint32_t, const void*) { return 0; } // read-only view: writes are discarded
uint64_t raw_now(void*) { return 0; }

// Is `path` present with `len` bytes of `data` in what is on the disk right now (no cache)?
int on_disk(const char* path, const void* data, size_t len) {
    mosfs view;
    mosfs_dev d = {nullptr, raw_read, raw_drop, raw_now, mm::kmalloc, mm::kfree, nullptr, nullptr};
    if (mosfs_mount(&view, &d)) return -1;
    uint32_t ino;
    int r = mosfs_lookup(&view, path, &ino);
    if (r == 0) {
        uint8_t* back = (uint8_t*)mm::kmalloc(len + 1);
        r = mosfs_read(&view, ino, 0, back, len + 1) == (int64_t)len && !memcmp(back, data, len) ? 1 : -2;
        mm::kfree(back);
    } else {
        r = 0;
    }
    mosfs_unmount(&view);
    return r;
}
} // namespace

namespace fs {
static bool flush_paused() { return g_flush_paused; }
} // namespace fs

KTEST("late", mosfs_writeback_and_journal) {
    if (!fs::g_nvolumes) return true;
    fs::Volume* v = fs::g_volumes[0];
    g_raw_bd = v->bd;
    g_flush_paused = true;
    fs::sync_all();
    fs::mosfs_cache_stats s0, s1, s2;
    KEXPECT(fs::mosfs_cache_info(0, &s0) == 0 && s0.dirty == 0 && s0.journal);
    static char data[30000];
    for (size_t i = 0; i < sizeof data; i++) data[i] = (char)(i * 13 + 7);
    KEXPECT(fs::write_whole_file("/tmp/wb.dat", data, sizeof data) == 0);
    KEXPECT(fs::mosfs_cache_info(0, &s1) == 0);
    kern::kprintf("  after write: %u dirty blocks, %lu commits\n", s1.dirty, s1.commits - s0.commits);
    KEXPECT(s1.dirty > 0 && s1.commits > s0.commits);
    {
        sched::MutexGuard g(v->lock);
        KEXPECT(on_disk("/tmp/wb.dat", data, sizeof data) == 0); // only in the cache so far
    }
    fs::sync_all();
    KEXPECT(fs::mosfs_cache_info(0, &s2) == 0 && s2.dirty == 0 && s2.device_writes < s2.block_writes);
    {
        sched::MutexGuard g(v->lock);
        KEXPECT(on_disk("/tmp/wb.dat", data, sizeof data) == 1); // durable and readable without the cache
    }
    kern::kprintf("  cache: %lu block writes in %lu device writes, %lu checkpoints\n", s2.block_writes,
                  s2.device_writes, s2.checkpoints);
    KEXPECT(fs::unlink("/tmp/wb.dat") == 0);
    g_flush_paused = false;
    return true;
}
