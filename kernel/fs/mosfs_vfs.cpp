// MOSFS volumes in the VFS: block cache, locking and File objects around common/mosfs_core.
//
// The block cache is write-back. Every dirty block carries a stamp; blocks are written to
// disk in stamp order, which is what the journal needs (mosfs_core.h): a metadata write
// takes a new stamp, a file-data write keeps the stamp of its first unflushed write, so
// data always reaches the disk before the commit that exposes it, and home locations
// after their commit block. Dirty blocks are flushed by mosfs_sync (journal checkpoints),
// when the cache runs out of clean blocks, and every FLUSH_INTERVAL_MS by the "fsflush"
// thread; consecutive blocks are merged into larger device writes.
//
// Read-ahead is asynchronous: vol_readahead queues runs of uncached blocks in a few request
// slots per volume and the "mosfs-ra" thread reads them while the reader goes on with what
// is cached. A reader that misses a block of a pending request takes the request over if
// the thread has not started it, or waits for it. Finished requests enter the cache under
// the volume lock (the thread takes it if it is free, else the next caller does); blocks
// written while their request was pending are skipped, so a read from before a write never
// replaces it.
#include "fs/vfs.h"
#include "fs/pcache.h"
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
#include "proc/cred.h"

namespace fs {

// ---- write-back block cache (per volume, protected by the volume lock)
static constexpr int CACHE_BLOCKS = 1024; // 4 MiB per volume
static constexpr int HASH = 256;
static constexpr int MERGE_BLOCKS = 16;   // up to 64 KiB per device write
static constexpr int RA_BLOCKS = 32;      // up to 128 KiB per read-ahead device read
static constexpr uint64_t FLUSH_INTERVAL_MS = 5000;
static constexpr int RA_SLOTS = 4;        // read-ahead requests in flight per volume

struct CacheEntry {
    uint32_t block;
    bool valid;
    bool dirty;
    uint64_t stamp;
    uint8_t* data;
    CacheEntry* hnext;
    ListNode lru;
};

// A read-ahead request. State changes under the sched lock; the reader side (queue, reap,
// skip marks) also holds the volume lock.
struct RaReq {
    enum : uint8_t { FREE, QUEUED, READING, DONE, FAILED };
    uint8_t state;
    bool waited;   // a reader waited for it or read it itself
    uint32_t b, n;
    uint32_t skip; // bit k: block b + k was written while pending
    uint8_t* buf;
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
    RaReq ra[RA_SLOTS];
    sched::WaitQueue ra_done; // readers waiting for a request the thread is reading
    uint64_t ra_waits, ra_taken, ra_background; // requests waited for, read by the reader, done unwaited
    uint64_t clock;
    int dirty;
    uint64_t hits, misses, flushes, block_writes, device_writes, readaheads, readahead_blocks;
    // open inodes with their open counts: an open file keeps its inode after unlink
    // gone: lost a name while open; swap: an active swap file (proc/swap.cpp)
    struct OpenIno { uint32_t ino, count; bool gone, swap; };
    OpenIno* open;
    int nopen, capopen;
    // fsync: the cache stamp of each inode's last change, in a small table by inode number
    // (a slot taken by another inode means "unknown": everything up to now is written)
    struct Changed { uint32_t ino; uint64_t stamp; };
    static constexpr int CHANGED = 128;
    Changed changed[CHANGED];
    uint64_t fsyncs, fsync_kept; // fsync calls; dirty blocks they left in the cache
    // quotas: the users with a limit, with their usage (counted at mount and kept up to date
    // by the core's quota hook); blocks and inodes
    struct Quota { uint32_t uid, blim, ilim, blocks, inodes; };
    Quota quota[MOSFS_QUOTA_MAX];
    int nquota;
};

static Volume::Quota* quota_find(Volume* v, uint32_t uid) {
    for (int i = 0; i < v->nquota; i++)
        if (v->quota[i].uid == uid) return &v->quota[i];
    return nullptr;
}

static int quota_hook(void* ctx, uint32_t uid, int32_t blocks, int32_t inodes, int mode) {
    Volume::Quota* q = quota_find((Volume*)ctx, uid);
    if (!q) return 0;
    if (mode != MOSFS_Q_FORCE && (blocks > 0 || inodes > 0) && !proc::capable(MOS_CAP_SYS_RESOURCE)) {
        if (blocks > 0 && q->blim && q->blocks + (uint32_t)blocks > q->blim) return -MOS_EDQUOT;
        if (inodes > 0 && q->ilim && q->inodes + (uint32_t)inodes > q->ilim) return -MOS_EDQUOT;
    }
    if (mode == MOSFS_Q_CHECK) return 0;
    q->blocks = blocks < 0 && (uint32_t)-blocks > q->blocks ? 0 : q->blocks + blocks;
    q->inodes = inodes < 0 && (uint32_t)-inodes > q->inodes ? 0 : q->inodes + inodes;
    return 0;
}

// usage of one user (uid) or of every user with a quota (uid ~0u)
struct UsageScan { Volume* v; uint32_t uid, blocks, inodes; };
static void usage_add(void* ctx, uint32_t uid, uint32_t blocks) {
    UsageScan* s = (UsageScan*)ctx;
    if (s->uid == ~0u) {
        if (Volume::Quota* q = quota_find(s->v, uid)) {
            q->blocks += blocks;
            q->inodes++;
        }
    } else if (uid == s->uid) {
        s->blocks += blocks;
        s->inodes++;
    }
}

static int quota_load(Volume* v) {
    mosfs_quota_entry* e = (mosfs_quota_entry*)mm::kcalloc(MOSFS_QUOTA_MAX, sizeof *e);
    if (!e) return -MOS_ENOMEM;
    int n = mosfs_quota_read(&v->fs, e, MOSFS_QUOTA_MAX);
    v->nquota = 0;
    for (int i = 0; i < n; i++) v->quota[v->nquota++] = {e[i].uid, e[i].block_limit, e[i].inode_limit, 0, 0};
    mm::kfree(e);
    UsageScan s = {v, ~0u, 0, 0};
    int r = n > 0 ? mosfs_scan_usage(&v->fs, usage_add, &s) : 0;
    return n < 0 ? n : r;
}

static void note_change(Volume* v, uint32_t ino) {
    v->changed[ino % Volume::CHANGED] = {ino, v->clock};
}
static uint64_t last_change(Volume* v, uint32_t ino) {
    const Volume::Changed& c = v->changed[ino % Volume::CHANGED];
    return c.ino == ino ? c.stamp : v->clock;
}

static Volume::OpenIno* open_find(Volume* v, uint32_t ino) {
    for (int i = 0; i < v->nopen; i++)
        if (v->open[i].ino == ino) return &v->open[i];
    return nullptr;
}

static bool open_ref(Volume* v, uint32_t ino) {
    if (auto* o = open_find(v, ino)) {
        o->count++;
        return true;
    }
    if (v->nopen == v->capopen) {
        int cap = v->capopen ? v->capopen * 2 : 32;
        auto* n = (Volume::OpenIno*)mm::krealloc(v->open, cap * sizeof(Volume::OpenIno));
        if (!n) return false;
        v->open = n;
        v->capopen = cap;
    }
    v->open[v->nopen++] = {ino, 1, false, false};
    return true;
}

// Returns true when this was the last open of the inode.
static bool open_unref(Volume* v, uint32_t ino) {
    auto* o = open_find(v, ino);
    if (!o || --o->count) return false;
    bool gone = o->gone;
    *o = v->open[--v->nopen];
    if (gone) pcache_forget(v, ino); // the inode may be freed now and its number reused
    return true;
}

// ino lost a name: its page-cache pages must not outlive it (the number may be reused).
static void forget_ino(Volume* v, uint32_t ino) {
    pcache_forget(v, ino);
    if (auto* o = open_find(v, ino)) o->gone = true;
}

// An active swap file: the kernel writes its blocks directly, so nothing else may touch it.
static bool swap_busy(Volume* v, uint32_t ino) {
    auto* o = open_find(v, ino);
    return o && o->swap;
}

static int vol_in_use(void* ctx, uint32_t ino) { return open_find((Volume*)ctx, ino) != nullptr; }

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

// Write the dirty blocks stamped up to `upto` in stamp order, merging runs of consecutive
// block numbers. Any such prefix of the write order is a state the journal recovers from.
static int cache_flush_upto(Volume* v, uint64_t upto) {
    if (!v->dirty) return 0;
    int n = 0;
    for (int i = 0; i < CACHE_BLOCKS; i++)
        if (v->entries[i].dirty && v->entries[i].stamp <= upto) v->sortbuf[n++] = &v->entries[i];
    if (!n) return 0;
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
static int cache_flush(Volume* v) { return cache_flush_upto(v, ~0ull); }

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

// ---- asynchronous read-ahead
static Volume* g_ra_vols[8];
static int g_ra_nvols;
static sched::WaitQueue g_ra_wq; // the read-ahead thread waits here for queued requests

static int ra_find(Volume* v, uint32_t b) {
    for (int i = 0; i < RA_SLOTS; i++) {
        const RaReq& q = v->ra[i];
        if (q.state != RaReq::FREE && b >= q.b && b < q.b + q.n) return i;
    }
    return -1;
}

// With the volume lock: put finished requests into the cache, except blocks cached since
// (they may be newer) and blocks written while the request was pending.
static void ra_reap(Volume* v) {
    for (int i = 0; i < RA_SLOTS; i++) {
        RaReq& q = v->ra[i];
        uint8_t st = __atomic_load_n(&q.state, __ATOMIC_ACQUIRE);
        if (st != RaReq::DONE && st != RaReq::FAILED) continue;
        if (st == RaReq::DONE) {
            for (uint32_t k = 0; k < q.n; k++) {
                if ((q.skip >> k) & 1 || cache_lookup(v, q.b + k)) continue;
                CacheEntry* e = cache_victim(v);
                if (!e) break;
                memcpy(e->data, q.buf + (size_t)k * MOSFS_BLOCK_SIZE, MOSFS_BLOCK_SIZE);
                cache_insert(v, e, q.b + k);
            }
            v->readaheads++;
            v->readahead_blocks += q.n;
            if (!q.waited) v->ra_background++;
        }
        uint64_t f = sched::lock();
        q.state = RaReq::FREE;
        sched::unlock(f);
    }
}

// With the volume lock: a reader needs a block of request i. Read it here if the thread has
// not started it, else wait for the thread; then reap.
static void ra_wait(Volume* v, int i) {
    RaReq& q = v->ra[i];
    q.waited = true;
    uint64_t f = sched::lock();
    if (q.state == RaReq::QUEUED) {
        q.state = RaReq::READING;
        sched::unlock(f);
        v->ra_taken++;
        int r = dev::block_read(v->bd, (uint64_t)q.b * 8, 8 * q.n, q.buf);
        f = sched::lock();
        q.state = r ? RaReq::FAILED : RaReq::DONE;
    } else {
        if (q.state == RaReq::READING) v->ra_waits++;
        while (q.state == RaReq::READING) sched::block_locked(&v->ra_done);
    }
    sched::unlock(f);
    ra_reap(v);
}

// With the volume lock: block b is being written into the cache.
static void ra_note_write(Volume* v, uint32_t b) {
    for (int i = 0; i < RA_SLOTS; i++) {
        RaReq& q = v->ra[i];
        if (q.state != RaReq::FREE && b >= q.b && b < q.b + q.n) {
            uint64_t f = sched::lock();
            q.skip |= 1u << (b - q.b);
            sched::unlock(f);
        }
    }
}

static void ra_thread(void*) {
    for (;;) {
        Volume* v = nullptr;
        RaReq* q = nullptr;
        uint64_t f = sched::lock();
        for (;;) {
            for (int j = 0; j < g_ra_nvols && !q; j++)
                for (int i = 0; i < RA_SLOTS && !q; i++)
                    if (g_ra_vols[j]->ra[i].state == RaReq::QUEUED) {
                        v = g_ra_vols[j];
                        q = &v->ra[i];
                    }
            if (q) break;
            sched::block_locked(&g_ra_wq);
        }
        q->state = RaReq::READING;
        sched::unlock(f);
        int r = dev::block_read(v->bd, (uint64_t)q->b * 8, 8 * q->n, q->buf);
        f = sched::lock();
        __atomic_store_n(&q->state, r ? RaReq::FAILED : RaReq::DONE, __ATOMIC_RELEASE);
        sched::wake_all_locked(&v->ra_done);
        sched::unlock(f);
        if (v->lock.try_lock()) {
            ra_reap(v);
            v->lock.unlock();
        }
    }
}

static int vol_read(void* ctx, uint32_t b, void* buf) {
    Volume* v = (Volume*)ctx;
    ra_reap(v);
    CacheEntry* e = cache_lookup(v, b);
    if (!e) {
        int i = ra_find(v, b);
        if (i >= 0) {
            ra_wait(v, i);
            e = cache_lookup(v, b);
        }
    }
    if (e) {
        v->hits++;
        memcpy(buf, e->data, MOSFS_BLOCK_SIZE);
        cache_touch(v, e);
        return 0;
    }
    v->misses++;
    e = cache_victim(v);
    if (!e) return -MOS_EIO;
    int r = dev::block_read(v->bd, (uint64_t)b * 8, 8, e->data);
    if (r) return r;
    cache_insert(v, e, b);
    memcpy(buf, e->data, MOSFS_BLOCK_SIZE);
    return 0;
}

// Queue the blocks the cache does not hold in requests of up to RA_BLOCKS; cached blocks
// (which may be newer than the disk) and blocks already requested are left alone. At most
// half the cache is used, so read-ahead never pushes out what the reader is working on. With
// every slot busy the rest is not read ahead. Not for a thread reading pages of a
// MADV_RANDOM mapping.
static void vol_readahead(void* ctx, uint32_t b, uint32_t count) {
    Volume* v = (Volume*)ctx;
    if (sched::Thread* t = sched::current(); t && t->no_readahead) return;
    ra_reap(v);
    if (count > CACHE_BLOCKS / 2) count = CACHE_BLOCKS / 2;
    if (b >= v->fs.sb.total_blocks) return;
    if (count > v->fs.sb.total_blocks - b) count = v->fs.sb.total_blocks - b;
    while (count) {
        while (count && (cache_lookup(v, b) || ra_find(v, b) >= 0)) {
            b++;
            count--;
        }
        uint32_t n = 0;
        while (n < count && n < (uint32_t)RA_BLOCKS && !cache_lookup(v, b + n) && ra_find(v, b + n) < 0) n++;
        if (!n) break;
        int slot = -1;
        for (int i = 0; i < RA_SLOTS && slot < 0; i++)
            if (v->ra[i].state == RaReq::FREE) slot = i;
        if (slot < 0) return; // just a hint
        RaReq& q = v->ra[slot];
        q.b = b;
        q.n = n;
        q.skip = 0;
        q.waited = false;
        uint64_t f = sched::lock();
        q.state = RaReq::QUEUED;
        sched::wake_one_locked(&g_ra_wq);
        sched::unlock(f);
        b += n;
        count -= n;
    }
}

static int cache_write(Volume* v, uint32_t b, const void* buf, bool data) {
    ra_note_write(v, b);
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
    st->uid = in.uid;
    st->gid = in.gid;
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
    if (r > 0) {
        pcache_read(mf->v, mf->ino, f->offset, buf, (size_t)r); // stores into shared mappings
        f->offset += r;
    }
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
    note_change(mf->v, mf->ino); // also after an error: earlier blocks may be written
    if (r > 0) {
        pcache_write(mf->v, mf->ino, f->offset, buf, (size_t)r);
        f->offset += r;
    }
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

static void mf_close(File* f) {
    auto* mf = (MFile*)f->priv;
    {
        sched::MutexGuard g(mf->v->lock);
        // the last close of a file that lost all its names frees it
        if (open_unref(mf->v, mf->ino)) mosfs_release(&mf->v->fs, mf->ino);
    }
    mm::kfree(mf);
}

// The cache is written in stamp order up to the file's last change: its data, the journal
// commits of its metadata and everything written before them, a state the journal recovers
// from. Later changes of other files stay cached, and there is no checkpoint. A directory
// writes everything (its entries change with the files in it). datasync: the same.
static int mf_fsync(File* f, bool) {
    auto* mf = (MFile*)f->priv;
    Volume* v = mf->v;
    sched::MutexGuard g(v->lock);
    int r = cache_flush_upto(v, mf->dir ? v->clock : last_change(v, mf->ino));
    v->fsyncs++;
    v->fsync_kept += (uint64_t)v->dirty;
    return r;
}

static int mf_swap_file(File* f, bool on, uint64_t npages, void** bd, SwapExtent* out, int max) {
    auto* mf = (MFile*)f->priv;
    Volume* v = mf->v;
    sched::MutexGuard g(v->lock);
    auto* o = open_find(v, mf->ino);
    if (!o || mf->dir) return -MOS_EINVAL;
    if (!on) {
        o->swap = false;
        return 0;
    }
    if (o->swap || o->count != 1) return -MOS_EBUSY; // open elsewhere: it could still be written
    mosfs_inode in;
    int r = mosfs_read_inode(&v->fs, mf->ino, &in);
    if (r) return r;
    if (in.size < npages * MOSFS_BLOCK_SIZE) return -MOS_EINVAL;
    int n = 0;
    for (uint64_t p = 0; p < npages; p++) {
        uint32_t b;
        if ((r = mosfs_bmap(&v->fs, &in, (uint32_t)p, &b))) return r;
        if (!b) return -MOS_EINVAL; // a hole: pages must have their blocks
        uint64_t sec = (uint64_t)b * 8;
        SwapExtent* last = n ? &out[n - 1] : nullptr;
        if (last && last->page + last->count == p && last->sector + last->count * 8 == sec) {
            last->count++;
            continue;
        }
        if (n == max) return -MOS_EFBIG; // too fragmented
        out[n++] = {p, sec, 1};
    }
    if ((r = cache_flush(v))) return r; // the header, and data still in the cache
    pcache_forget(v, mf->ino);
    o->swap = true;
    *bd = v->bd;
    return n;
}

// ftruncate: the open mode stands for the write permission (checked at open).
static int mf_truncate(File* f, uint64_t len) {
    auto* mf = (MFile*)f->priv;
    if (mf->dir) return -MOS_EISDIR;
    Volume* v = mf->v;
    sched::MutexGuard g(v->lock);
    if (swap_busy(v, mf->ino)) return -MOS_ETXTBSY;
    int r = mosfs_truncate(&v->fs, mf->ino, len);
    note_change(v, mf->ino);
    if (!r) pcache_truncate(v, mf->ino, len);
    return r;
}

static int mf_chmod(File* f, uint32_t mode);
static int mf_utime(File* f, const uint64_t* times);
static const FileOps g_file_ops = {mf_read, mf_write, mf_seek, mf_readdir, mf_stat, nullptr, mf_close, nullptr,
                                   mf_fsync, nullptr, mf_swap_file, nullptr, mf_truncate, mf_chmod, mf_utime};

// ---- FsOps (with Unix permission checks for the calling process's credentials)
static bool is_dir(const mosfs_inode& in) { return (in.mode & MOSFS_TYPE_MASK) == MOSFS_TYPE_DIR; }

static_assert(sizeof(mosfs_acl_entry) == sizeof(mos_acl_entry) && MOSFS_ACL_MAX == MOS_ACL_NAMED_MAX + 1,
              "on-disk and system call ACL entries match");

// Unix permissions, with the file's access control list if it has one (volume locked).
static int may(Volume* v, const mosfs_inode& in, int want, bool real = false) {
    const proc::Cred* c = proc::current_cred();
    if (!in.acl) return proc::check_access(c, in.mode & MOSFS_PERM_MASK, in.uid, in.gid, want, is_dir(in), real);
    mosfs_acl_entry e[MOSFS_ACL_MAX];
    int n = mosfs_acl_read(&v->fs, &in, e, MOSFS_ACL_MAX);
    if (n < 0) return n;
    return proc::check_access_acl(c, in.mode & MOSFS_PERM_MASK, in.uid, in.gid, (const mos_acl_entry*)e, n, want,
                                  is_dir(in), real);
}

static int get(Volume* v, const char* rel, uint32_t* ino, mosfs_inode* in) {
    int r = mosfs_lookup(&v->fs, rel, ino);
    return r ? r : mosfs_read_inode(&v->fs, *ino, in);
}

// Search (execute) permission on every directory on the way to the last component of rel.
static int search(Volume* v, const char* rel, bool real = false) {
    const proc::Cred* c = proc::current_cred();
    if (proc::search_override(c, real)) return 0;
    char prefix[256];
    size_t plen = 0;
    uint32_t ino;
    mosfs_inode in; // the directory that contains the current component
    int r = get(v, "/", &ino, &in);
    if (r) return r;
    const char* p = rel;
    for (;;) {
        while (*p == '/') p++;
        if (!*p) return 0;                       // the root itself
        const char* e = p;
        while (*e && *e != '/') e++;
        if (!is_dir(in)) return -MOS_ENOTDIR;
        if ((r = may(v, in, MOS_X_OK, real))) return r;
        const char* n = e;
        while (*n == '/') n++;
        if (!*n) return 0;                       // p..e is the last component
        size_t len = (size_t)(e - p);
        if (plen + len + 2 > sizeof prefix) return -MOS_ENAMETOOLONG;
        prefix[plen++] = '/';
        memcpy(prefix + plen, p, len);
        plen += len;
        prefix[plen] = 0;
        if ((r = get(v, prefix, &ino, &in))) return r;
        p = e;
    }
}

// The parent directory of rel (for create/delete): must be writable and searchable.
static int parent_dir(Volume* v, const char* rel, mosfs_inode* parent) {
    char buf[256];
    strlcpy(buf, rel, sizeof buf);
    size_t n = strlen(buf);
    while (n > 1 && buf[n - 1] == '/') buf[--n] = 0;
    char* slash = strrchr(buf, '/');
    if (slash) *(slash == buf ? slash + 1 : slash) = 0;
    else strlcpy(buf, "/", sizeof buf);
    uint32_t ino;
    int r = get(v, buf[0] ? buf : "/", &ino, parent);
    if (r) return r;
    if (!is_dir(*parent)) return -MOS_ENOTDIR;
    return may(v, *parent, MOS_W_OK | MOS_X_OK);
}

// Sticky directories: only the owner of the entry or of the directory (or CAP_FOWNER) may remove it.
static int sticky_ok(const mosfs_inode& dir, const mosfs_inode& victim) {
    const proc::Cred* c = proc::current_cred();
    if (!(dir.mode & MOS_S_ISVTX) || proc::capable(c, MOS_CAP_FOWNER) || c->euid == victim.uid || c->euid == dir.uid) return 0;
    return -MOS_EPERM;
}

// owner (and quota) of the next inode the core makes
static void new_owner_ids(Volume* v) {
    const proc::Cred* c = proc::current_cred();
    v->fs.new_uid = c->euid;
    v->fs.new_gid = c->egid;
}

static void set_new_owner(Volume* v, uint32_t ino, uint32_t mode) {
    const proc::Cred* c = proc::current_cred();
    mosfs_inode in;
    if (mosfs_read_inode(&v->fs, ino, &in)) return;
    in.uid = (uint16_t)c->euid;
    in.gid = (uint16_t)c->egid;
    in.mode = (uint16_t)((in.mode & MOSFS_TYPE_MASK) | (mode & ~c->umask & MOSFS_PERM_MASK));
    mosfs_write_inode(&v->fs, ino, &in);
    note_change(v, ino);
}

static int m_open(Mount* m, const char* rel, uint32_t flags, uint32_t mode, File** out) {
    Volume* v = vol(m);
    sched::MutexGuard g(v->lock);
    int r = search(v, rel);
    if (r) return r;
    uint32_t ino;
    mosfs_inode in;
    r = get(v, rel, &ino, &in);
    uint32_t acc = flags & MOS_O_ACCMODE;
    if (r == -MOS_ENOENT && (flags & MOS_O_CREAT)) {
        mosfs_inode parent;
        if ((r = parent_dir(v, rel, &parent))) return r;
        new_owner_ids(v);
        r = mosfs_create(&v->fs, rel, MOSFS_TYPE_FILE | 0600, &ino);
        if (r) return r;
        set_new_owner(v, ino, mode & 07777 ? mode : 0666);
        r = mosfs_read_inode(&v->fs, ino, &in);
    } else if (r == 0) {
        if ((flags & MOS_O_CREAT) && (flags & MOS_O_EXCL)) return -MOS_EEXIST;
        if (swap_busy(v, ino)) return -MOS_ETXTBSY;
        int want = 0;
        if (flags & O_EXEC_CHECK) want |= MOS_X_OK;
        else if (acc != MOS_O_WRONLY) want |= MOS_R_OK;
        if (acc != MOS_O_RDONLY || (flags & MOS_O_TRUNC)) want |= MOS_W_OK;
        if ((r = may(v, in, want))) return r;
        if ((flags & O_EXEC_CHECK) && is_dir(in)) return -MOS_EACCES;
    }
    if (r) return r;
    bool dir = is_dir(in);
    if (dir && acc != MOS_O_RDONLY) return -MOS_EISDIR;
    if (!dir && (flags & MOS_O_DIRECTORY)) return -MOS_ENOTDIR;
    if (!dir && (flags & MOS_O_TRUNC) && acc != MOS_O_RDONLY) {
        r = mosfs_truncate(&v->fs, ino, 0);
        note_change(v, ino);
        if (r) return r;
        pcache_truncate(v, ino, 0);
    }
    auto* mf = (MFile*)mm::kcalloc(1, sizeof(MFile));
    if (!mf) return -MOS_ENOMEM;
    if (!open_ref(v, ino)) {
        mm::kfree(mf);
        return -MOS_ENOMEM;
    }
    mf->v = v;
    mf->ino = ino;
    mf->dir = dir;
    File* f = file_new(&g_file_ops, mf, flags & ~O_EXEC_CHECK, dir ? MOS_FT_DIR : MOS_FT_FILE);
    if (!f) {
        open_unref(v, ino);
        mm::kfree(mf);
        return -MOS_ENOMEM;
    }
    if (!dir) {
        f->cache_dev = v;
        f->cache_ino = ino;
    }
    *out = f;
    return 0;
}

static int m_stat(Mount* m, const char* rel, mos_stat* st) {
    Volume* v = vol(m);
    sched::MutexGuard g(v->lock);
    int r = search(v, rel);
    uint32_t ino;
    mosfs_inode in;
    if (!r) r = get(v, rel, &ino, &in);
    if (!r) fill_stat(in, ino, st);
    return r;
}

static int m_mkdir(Mount* m, const char* rel, uint32_t mode) {
    Volume* v = vol(m);
    sched::MutexGuard g(v->lock);
    mosfs_inode parent;
    int r = search(v, rel);
    if (!r) r = parent_dir(v, rel, &parent);
    if (r) return r;
    uint32_t ino;
    new_owner_ids(v);
    r = mosfs_create(&v->fs, rel, MOSFS_TYPE_DIR | 0700, &ino);
    if (!r) set_new_owner(v, ino, mode & 07777 ? mode : 0777);
    return r;
}

static int remove_check(Volume* v, const char* rel) {
    mosfs_inode parent, victim;
    uint32_t ino;
    int r = search(v, rel);
    if (!r) r = parent_dir(v, rel, &parent);
    if (!r) r = get(v, rel, &ino, &victim);
    if (!r) r = sticky_ok(parent, victim);
    return r;
}

static int m_unlink(Mount* m, const char* rel) {
    Volume* v = vol(m);
    sched::MutexGuard g(v->lock);
    int r = remove_check(v, rel);
    uint32_t ino = 0;
    mosfs_inode in;
    if (!r && get(v, rel, &ino, &in)) ino = 0;
    if (!r && ino && swap_busy(v, ino)) r = -MOS_ETXTBSY;
    if (!r) r = mosfs_unlink(&v->fs, rel);
    if (!r && ino) forget_ino(v, ino);
    return r;
}

static int m_rmdir(Mount* m, const char* rel) {
    Volume* v = vol(m);
    sched::MutexGuard g(v->lock);
    int r = remove_check(v, rel);
    return r ? r : mosfs_rmdir(&v->fs, rel);
}

static int m_rename(Mount* m, const char* a, const char* b) {
    Volume* v = vol(m);
    sched::MutexGuard g(v->lock);
    int r = remove_check(v, a);
    if (r) return r;
    mosfs_inode parent, existing;
    uint32_t ino;
    if ((r = search(v, b)) || (r = parent_dir(v, b, &parent))) return r;
    bool replaces = get(v, b, &ino, &existing) == 0;
    if (replaces && (r = sticky_ok(parent, existing))) return r;
    uint32_t src;
    mosfs_inode src_in;
    if ((replaces && swap_busy(v, ino)) || (get(v, a, &src, &src_in) == 0 && swap_busy(v, src)))
        return -MOS_ETXTBSY;
    bool has_src = get(v, a, &src, &src_in) == 0;
    r = mosfs_rename(&v->fs, a, b);
    if (has_src) note_change(v, src); // its change time
    if (!r && replaces) forget_ino(v, ino); // the file that had name b
    return r;
}

static int m_truncate(Mount* m, const char* rel, uint64_t len) {
    Volume* v = vol(m);
    sched::MutexGuard g(v->lock);
    uint32_t ino;
    mosfs_inode in;
    int r = search(v, rel);
    if (!r) r = get(v, rel, &ino, &in);
    if (!r) r = may(v, in, MOS_W_OK);
    if (!r && swap_busy(v, ino)) r = -MOS_ETXTBSY;
    if (!r) {
        r = mosfs_truncate(&v->fs, ino, len);
        note_change(v, ino);
    }
    if (!r) pcache_truncate(v, ino, len);
    return r;
}

// chmod and utime of one inode, for the path-based and the open-file calls (volume locked).
static int chmod_ino(Volume* v, uint32_t ino, mosfs_inode& in, uint32_t mode) {
    const proc::Cred* c = proc::current_cred();
    if (!proc::capable(c, MOS_CAP_FOWNER) && c->euid != in.uid) return -MOS_EPERM;
    mode &= MOSFS_PERM_MASK;
    if (!proc::capable(c, MOS_CAP_FSETID) && !proc::in_group(c, in.gid)) mode &= ~(uint32_t)MOS_S_ISGID;
    in.mode = (uint16_t)((in.mode & MOSFS_TYPE_MASK) | mode);
    int r = mosfs_write_inode(&v->fs, ino, &in);
    note_change(v, ino);
    return r;
}

// POSIX utime: explicit times need the owner (or CAP_FOWNER); "now" also write permission.
static int utime_ino(Volume* v, uint32_t ino, mosfs_inode& in, const uint64_t* times) {
    const proc::Cred* c = proc::current_cred();
    bool owner = proc::capable(c, MOS_CAP_FOWNER) || c->euid == in.uid;
    if (times && !owner) return -MOS_EPERM;
    if (!times && !owner && may(v, in, MOS_W_OK)) return -MOS_EACCES;
    uint64_t now = v->fs.dev.now ? v->fs.dev.now(v->fs.dev.ctx) : 0;
    in.atime = times ? times[0] : now;
    in.mtime = times ? times[1] : now;
    in.ctime = now;
    int r = mosfs_write_inode(&v->fs, ino, &in);
    note_change(v, ino);
    return r;
}

static int m_chmod(Mount* m, const char* rel, uint32_t mode) {
    Volume* v = vol(m);
    sched::MutexGuard g(v->lock);
    uint32_t ino;
    mosfs_inode in;
    int r = search(v, rel);
    if (!r) r = get(v, rel, &ino, &in);
    return r ? r : chmod_ino(v, ino, in, mode);
}

static int m_utime(Mount* m, const char* rel, const uint64_t* times) {
    Volume* v = vol(m);
    sched::MutexGuard g(v->lock);
    uint32_t ino;
    mosfs_inode in;
    int r = search(v, rel);
    if (!r) r = get(v, rel, &ino, &in);
    return r ? r : utime_ino(v, ino, in, times);
}

static int mf_chmod(File* f, uint32_t mode) {
    auto* mf = (MFile*)f->priv;
    sched::MutexGuard g(mf->v->lock);
    mosfs_inode in;
    if (mosfs_read_inode(&mf->v->fs, mf->ino, &in)) return -MOS_EIO;
    return chmod_ino(mf->v, mf->ino, in, mode);
}

static int mf_utime(File* f, const uint64_t* times) {
    auto* mf = (MFile*)f->priv;
    sched::MutexGuard g(mf->v->lock);
    mosfs_inode in;
    if (mosfs_read_inode(&mf->v->fs, mf->ino, &in)) return -MOS_EIO;
    return utime_ino(mf->v, mf->ino, in, times);
}

static int m_chown(Mount* m, const char* rel, uint32_t uid, uint32_t gid) {
    Volume* v = vol(m);
    sched::MutexGuard g(v->lock);
    const proc::Cred* c = proc::current_cred();
    uint32_t ino;
    mosfs_inode in;
    int r = search(v, rel);
    if (!r) r = get(v, rel, &ino, &in);
    if (r) return r;
    if ((uid != ~0u && uid > 0xFFFF) || (gid != ~0u && gid > 0xFFFF)) return -MOS_EINVAL;
    if (!proc::capable(c, MOS_CAP_CHOWN)) {
        // the owner may only change the group, and only to one of its own groups
        if (c->euid != in.uid || (uid != ~0u && uid != in.uid) || (gid != ~0u && !proc::in_group(c, gid)))
            return -MOS_EPERM;
        if (!is_dir(in)) in.mode &= (uint16_t)~(MOS_S_ISUID | MOS_S_ISGID);
    }
    if (uid != ~0u && uid != in.uid) { // the file's blocks and inode move to the new owner's quota
        if ((r = quota_hook(v, uid, (int32_t)in.blocks, 1, MOSFS_Q_ENFORCE))) return r;
        quota_hook(v, in.uid, -(int32_t)in.blocks, -1, MOSFS_Q_FORCE);
    }
    if (uid != ~0u) in.uid = (uint16_t)uid;
    if (gid != ~0u) in.gid = (uint16_t)gid;
    r = mosfs_write_inode(&v->fs, ino, &in);
    note_change(v, ino);
    return r;
}

static int m_access(Mount* m, const char* rel, int want, bool real) {
    Volume* v = vol(m);
    sched::MutexGuard g(v->lock);
    uint32_t ino;
    mosfs_inode in;
    int r = search(v, rel, real);
    if (!r) r = get(v, rel, &ino, &in);
    if (!r && want) r = may(v, in, want, real);
    return r;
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
    ra_reap(v); // requests the read-ahead thread finished while the lock was taken count too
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
    out->readaheads = v->readaheads;
    out->readahead_blocks = v->readahead_blocks;
    out->ra_waits = v->ra_waits;
    out->ra_taken = v->ra_taken;
    out->ra_background = v->ra_background;
    out->fsyncs = v->fsyncs;
    out->fsync_kept = v->fsync_kept;
    return 0;
}

// Access control lists: the full list as the system calls see it (owner, mask and other entries
// come from the mode; mosfs keeps the owning group's entry and the named ones).
static int m_acl_get(Mount* m, const char* rel, mos_acl_entry* out, int max) {
    Volume* v = vol(m);
    sched::MutexGuard g(v->lock);
    uint32_t ino;
    mosfs_inode in;
    int r = search(v, rel);
    if (!r) r = get(v, rel, &ino, &in);
    if (r) return r;
    mosfs_acl_entry e[MOSFS_ACL_MAX];
    int n = mosfs_acl_read(&v->fs, &in, e, MOSFS_ACL_MAX);
    if (n < 0) return n;
    uint16_t mode = in.mode;
    mos_acl_entry all[MOS_ACL_MAX];
    int k = 0;
    all[k++] = {MOS_ACL_USER_OBJ, (uint16_t)((mode >> 6) & 7), in.uid};
    uint16_t gobj = (uint16_t)((mode >> 3) & 7);
    for (int i = 0; i < n; i++)
        if (e[i].tag == MOS_ACL_GROUP_OBJ) gobj = e[i].perm;
    for (int i = 0; i < n; i++)
        if (e[i].tag == MOS_ACL_USER) all[k++] = {e[i].tag, e[i].perm, e[i].id};
    all[k++] = {MOS_ACL_GROUP_OBJ, gobj, in.gid};
    for (int i = 0; i < n; i++)
        if (e[i].tag == MOS_ACL_GROUP) all[k++] = {e[i].tag, e[i].perm, e[i].id};
    if (n) all[k++] = {MOS_ACL_MASK, (uint16_t)((mode >> 3) & 7), 0};
    all[k++] = {MOS_ACL_OTHER, (uint16_t)(mode & 7), 0};
    if (k > max) return -MOS_ERANGE;
    memcpy(out, all, (size_t)k * sizeof all[0]);
    return k;
}

static int m_acl_set(Mount* m, const char* rel, const mos_acl_entry* e, int n) {
    if (n < 3 || n > MOS_ACL_MAX) return -MOS_EINVAL;
    int user_obj = -1, group_obj = -1, other = -1, mask = -1, named = 0;
    for (int i = 0; i < n; i++) {
        if (e[i].perm > 7) return -MOS_EINVAL;
        switch (e[i].tag) {
        case MOS_ACL_USER_OBJ: if (user_obj >= 0) return -MOS_EINVAL; user_obj = e[i].perm; break;
        case MOS_ACL_GROUP_OBJ: if (group_obj >= 0) return -MOS_EINVAL; group_obj = e[i].perm; break;
        case MOS_ACL_OTHER: if (other >= 0) return -MOS_EINVAL; other = e[i].perm; break;
        case MOS_ACL_MASK: if (mask >= 0) return -MOS_EINVAL; mask = e[i].perm; break;
        case MOS_ACL_USER:
        case MOS_ACL_GROUP:
            if (e[i].id > 0xFFFF) return -MOS_EINVAL;
            for (int j = 0; j < i; j++)
                if (e[j].tag == e[i].tag && e[j].id == e[i].id) return -MOS_EINVAL;
            named++;
            break;
        default: return -MOS_EINVAL;
        }
    }
    if (user_obj < 0 || group_obj < 0 || other < 0 || (named && mask < 0)) return -MOS_EINVAL;
    // stored: the owning group, then named users and groups, each sorted by id
    mosfs_acl_entry st[MOSFS_ACL_MAX];
    int k = 0;
    if (named) {
        st[k++] = {MOS_ACL_GROUP_OBJ, (uint16_t)group_obj, 0};
        static const uint16_t tags[2] = {MOS_ACL_USER, MOS_ACL_GROUP};
        for (uint16_t tag : tags) {
            int first = k;
            for (int i = 0; i < n; i++) {
                if (e[i].tag != tag) continue;
                int j = k++;
                while (j > first && st[j - 1].id > e[i].id) { st[j] = st[j - 1]; j--; }
                st[j] = {e[i].tag, e[i].perm, e[i].id};
            }
        }
    }
    uint32_t group_bits = (uint32_t)(named ? mask : group_obj);
    Volume* v = vol(m);
    sched::MutexGuard g(v->lock);
    const proc::Cred* c = proc::current_cred();
    uint32_t ino;
    mosfs_inode in;
    int r = search(v, rel);
    if (!r) r = get(v, rel, &ino, &in);
    if (r) return r;
    if (!proc::capable(c, MOS_CAP_FOWNER) && c->euid != in.uid) return -MOS_EPERM;
    uint16_t perm = (uint16_t)((in.mode & 07000) | (uint32_t)user_obj << 6 | group_bits << 3 | (uint32_t)other);
    r = mosfs_acl_write(&v->fs, ino, perm, st, k);
    note_change(v, ino);
    return r;
}

static void quota_out(const Volume::Quota& q, mos_quota* out) {
    *out = {};
    out->uid = q.uid;
    out->space = (uint64_t)q.blocks * (MOSFS_BLOCK_SIZE / 1024);
    out->space_limit = (uint64_t)q.blim * (MOSFS_BLOCK_SIZE / 1024);
    out->inodes = q.inodes;
    out->inode_limit = q.ilim;
}

static int m_quota(Mount* m, int op, mos_quota* q, int n) {
    Volume* v = vol(m);
    sched::MutexGuard g(v->lock);
    if (op == MOS_QUOTA_LIST) {
        if (v->nquota > n) return -MOS_ERANGE;
        for (int i = 0; i < v->nquota; i++) quota_out(v->quota[i], &q[i]);
        return v->nquota;
    }
    if (q->uid > 0xFFFF) return -MOS_EINVAL;
    Volume::Quota* e = quota_find(v, q->uid);
    if (op == MOS_QUOTA_GET) {
        if (e) {
            quota_out(*e, q);
        } else {
            UsageScan s = {v, q->uid, 0, 0};
            int r = mosfs_scan_usage(&v->fs, usage_add, &s);
            if (r) return r;
            quota_out({q->uid, 0, 0, s.blocks, s.inodes}, q);
        }
        return 0;
    }
    // MOS_QUOTA_SET: limits in whole blocks, rounded up
    const uint64_t kb = MOSFS_BLOCK_SIZE / 1024;
    uint64_t blim = (q->space_limit + kb - 1) / kb;
    if (blim > 0xFFFFFFFFu || q->inode_limit > 0xFFFFFFFFu) return -MOS_EINVAL;
    bool drop = blim == 0 && q->inode_limit == 0;
    if (!e && drop) return 0;
    if (!e && v->nquota >= MOSFS_QUOTA_MAX) return -MOS_ENOSPC;
    Volume::Quota old = e ? *e : Volume::Quota{q->uid, 0, 0, 0, 0};
    if (!e) {
        UsageScan s = {v, q->uid, 0, 0};
        int r = mosfs_scan_usage(&v->fs, usage_add, &s);
        if (r) return r;
        old.blocks = s.blocks;
        old.inodes = s.inodes;
        e = &v->quota[v->nquota++];
    }
    *e = {q->uid, (uint32_t)blim, (uint32_t)q->inode_limit, old.blocks, old.inodes};
    if (drop) *e = v->quota[--v->nquota];
    mosfs_quota_entry* list = (mosfs_quota_entry*)mm::kcalloc(MOSFS_QUOTA_MAX, sizeof *list);
    if (!list) return -MOS_ENOMEM;
    for (int i = 0; i < v->nquota; i++) list[i] = {v->quota[i].uid, v->quota[i].blim, v->quota[i].ilim, 0};
    int r = mosfs_quota_write(&v->fs, list, v->nquota);
    mm::kfree(list);
    if (r) quota_load(v); // back to what the volume says
    return r;
}

static const FsOps g_ops = {m_open, m_stat, m_mkdir, m_unlink, m_rmdir, m_rename, m_truncate, m_sync,
                            m_chmod, m_chown, m_access, m_acl_get, m_acl_set, m_quota, m_utime};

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
    for (int i = 0; i < RA_SLOTS; i++) {
        v->ra[i].buf = (uint8_t*)mm::kmalloc_aligned(RA_BLOCKS * MOSFS_BLOCK_SIZE, 16);
        if (!v->ra[i].buf) return -MOS_ENOMEM;
    }
    if (!v->sortbuf || !v->mergebuf) return -MOS_ENOMEM;
    if (!g_ra_nvols) sched::start(sched::create_kernel_thread("mosfs-ra", ra_thread, nullptr));
    if (g_ra_nvols < 8) {
        uint64_t f = sched::lock();
        g_ra_vols[g_ra_nvols++] = v;
        sched::unlock(f);
    }
    mosfs_dev d = {v,        vol_read,   vol_write,    vol_now, mm::kmalloc, mm::kfree, vol_write_data,
                   vol_sync, vol_in_use, vol_readahead};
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
        int orphans = mosfs_reclaim_orphans(&v->fs); // files that were open (unlinked) at the crash
        if (orphans > 0) kern::kprintf("[mosfs] %s: freed %d orphaned inode(s)\n", blockdev, orphans);
        int problems = mosfs_check(&v->fs, report, nullptr);
        kern::kprintf("[mosfs] %s: check after unclean shutdown: %d problem(s)\n", blockdev, problems);
    }
    v->fs.quota = quota_hook;
    v->fs.qctx = v;
    if (int qr = quota_load(v)) kern::kprintf("[mosfs] %s: quotas not loaded (%d)\n", blockdev, qr);
    else if (v->nquota) LOG("mosfs", "%s: quotas for %d user(s)", blockdev, v->nquota);
    mosfs_statfs s;
    mosfs_statfs_get(&v->fs, &s);
    LOG("mosfs", "%s: label '%s', %u/%u blocks free, %u/%u inodes free, %s", blockdev, s.label, s.free_blocks,
        s.total_blocks, s.free_inodes, s.inode_count,
        v->fs.journal ? "journaled, write-back cache" : "no journal, write-back cache");
    if (g_nvolumes < 8) g_volumes[g_nvolumes++] = v;
    if (g_nvolumes == 1) sched::start(sched::create_kernel_thread("fsflush", flush_thread, nullptr, sched::PRIO_LOW));
    return mount(prefix, &g_ops, v, "mosfs");
}

} // namespace fs

// ---- tests
#include "core/ktest.h"

namespace {
bool g_flush_paused; // keeps the periodic flusher out of the write-back test
dev::BlockDevice* g_raw_bd;
// The view's own writes (journal replay at mount) stay in memory, over the disk's blocks.
struct RawBlock { uint32_t b; RawBlock* next; uint8_t data[MOSFS_BLOCK_SIZE]; };
RawBlock* g_raw_over;
RawBlock* raw_find(uint32_t b) {
    for (RawBlock* r = g_raw_over; r; r = r->next)
        if (r->b == b) return r;
    return nullptr;
}
int raw_read(void*, uint32_t b, void* buf) {
    if (RawBlock* r = raw_find(b)) {
        memcpy(buf, r->data, MOSFS_BLOCK_SIZE);
        return 0;
    }
    return dev::block_read(g_raw_bd, (uint64_t)b * 8, 8, buf);
}
int raw_drop(void*, uint32_t b, const void* buf) { // the disk itself is never written
    RawBlock* r = raw_find(b);
    if (!r) {
        r = (RawBlock*)mm::kmalloc(sizeof(RawBlock));
        if (!r) return -MOS_ENOMEM;
        r->b = b;
        r->next = g_raw_over;
        g_raw_over = r;
    }
    memcpy(r->data, buf, MOSFS_BLOCK_SIZE);
    return 0;
}
uint64_t raw_now(void*) { return 0; }

// Is `path` present with `len` bytes of `data` in what is on the disk right now (no cache)?
int on_disk(const char* path, const void* data, size_t len) {
    mosfs view;
    mosfs_dev d = {nullptr, raw_read, raw_drop, raw_now, mm::kmalloc, mm::kfree, nullptr, nullptr, nullptr, nullptr};
    if (mosfs_mount(&view, &d)) return -1;
    uint32_t ino;
    int r = mosfs_lookup(&view, path, &ino);
    if (r == 0) {
        uint8_t* back = (uint8_t*)mm::kmalloc(len + 1);
        if (!back) r = -2;
        else r = mosfs_read(&view, ino, 0, back, len + 1) == (int64_t)len && !memcmp(back, data, len) ? 1 : -2;
        mm::kfree(back);
    } else {
        r = 0;
    }
    mosfs_unmount(&view);
    while (RawBlock* o = g_raw_over) {
        g_raw_over = o->next;
        mm::kfree(o);
    }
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
    static char later[12000];   // written after wb.dat: its fsync leaves this in the cache
    for (size_t i = 0; i < sizeof later; i++) later[i] = (char)(i * 5 + 1);
    KEXPECT(fs::write_whole_file("/tmp/wb2.dat", later, sizeof later) == 0);
    fs::File* f = nullptr;   // fsync of the open file makes it durable
    KEXPECT(fs::open("/tmp/wb.dat", MOS_O_RDONLY, 0, &f) == 0 && f->ops->fsync);
    KEXPECT(f->ops->fsync(f, false) == 0);
    fs::file_unref(f);
    fs::mosfs_cache_stats sf;
    KEXPECT(fs::mosfs_cache_info(0, &sf) == 0);
    kern::kprintf("  fsync of one file: %u dirty blocks left, %lu checkpoints\n", sf.dirty,
                  sf.checkpoints - s1.checkpoints);
    KEXPECT(sf.dirty > 0 && sf.checkpoints == s1.checkpoints && sf.fsyncs == s1.fsyncs + 1);
    {
        sched::MutexGuard g(v->lock);
        KEXPECT(on_disk("/tmp/wb.dat", data, sizeof data) == 1);    // durable (in the journal)
        KEXPECT(on_disk("/tmp/wb2.dat", later, sizeof later) == 0); // still only in the cache
    }
    f = nullptr;
    KEXPECT(fs::open("/tmp/wb2.dat", MOS_O_RDONLY, 0, &f) == 0 && f->ops->fsync(f, true) == 0);
    if (f) fs::file_unref(f);
    {
        sched::MutexGuard g(v->lock);
        KEXPECT(on_disk("/tmp/wb2.dat", later, sizeof later) == 1);
    }
    fs::sync_all();
    KEXPECT(fs::mosfs_cache_info(0, &s2) == 0 && s2.dirty == 0 && s2.device_writes < s2.block_writes);
    {
        sched::MutexGuard g(v->lock);
        KEXPECT(on_disk("/tmp/wb.dat", data, sizeof data) == 1); // durable and readable without the cache
    }
    KEXPECT(fs::unlink("/tmp/wb2.dat") == 0);
    kern::kprintf("  cache: %lu block writes in %lu device writes, %lu checkpoints\n", s2.block_writes,
                  s2.device_writes, s2.checkpoints);
    KEXPECT(fs::unlink("/tmp/wb.dat") == 0);
    g_flush_paused = false;
    return true;
}

namespace fs {
// Test helper: forget every clean cached block, as if the volume had just been mounted.
static void drop_clean(Volume* v) {
    for (int i = 0; i < CACHE_BLOCKS; i++)
        if (v->entries[i].valid && !v->entries[i].dirty) cache_unhash(v, &v->entries[i]);
}
} // namespace fs

KTEST("late", mosfs_readahead) {
    if (!fs::g_nvolumes) return true;
    fs::Volume* v = fs::g_volumes[0];
    const size_t len = 1 << 20; // 256 blocks
    uint8_t* data = (uint8_t*)mm::kmalloc(len);
    uint8_t* back = (uint8_t*)mm::kmalloc(len);
    KEXPECT(data && back);
    if (!data || !back) return false;
    for (size_t i = 0; i < len; i++) data[i] = (uint8_t)(i * 29 + (i >> 12));
    KEXPECT(fs::write_whole_file("/tmp/ra.dat", data, len) == 0);
    fs::sync_all();
    {
        sched::MutexGuard g(v->lock);
        fs::drop_clean(v);
    }
    fs::mosfs_cache_stats s0, s1;
    KEXPECT(fs::mosfs_cache_info(0, &s0) == 0);
    fs::File* f = nullptr;
    bool ok = fs::open("/tmp/ra.dat", MOS_O_RDONLY, 0, &f) == 0;
    for (size_t off = 0; ok && off < len; off += 4096) // the reader asks for one block at a time
        ok = f->ops->read(f, back + off, 4096) == 4096;
    if (f) fs::file_unref(f);
    KEXPECT(ok && !memcmp(back, data, len));
    KEXPECT(fs::mosfs_cache_info(0, &s1) == 0);
    uint64_t reqs = s1.readaheads - s0.readaheads, blocks = s1.readahead_blocks - s0.readahead_blocks;
    uint64_t misses = s1.misses - s0.misses;
    kern::kprintf("  read-ahead: %lu device reads for %lu blocks, %lu misses\n", reqs, blocks, misses);
    KEXPECT(blocks >= 240 && reqs <= 16 && misses < 16);
    // asynchronous: once the reader is half way through the window, the next window is read
    // by the read-ahead thread while the reader does something else
    {
        sched::MutexGuard g(v->lock);
        fs::drop_clean(v);
    }
    fs::mosfs_cache_stats a0, a1, a2;
    KEXPECT(fs::mosfs_cache_info(0, &a0) == 0);
    f = nullptr;
    ok = fs::open("/tmp/ra.dat", MOS_O_RDONLY, 0, &f) == 0;
    for (size_t off = 0; ok && off < 24 * 4096; off += 4096) ok = f->ops->read(f, back + off, 4096) == 4096;
    for (int i = 0; i < 500; i++) { // up to 5 s (a loaded host)
        KEXPECT(fs::mosfs_cache_info(0, &a1) == 0);
        if (a1.ra_background > a0.ra_background) break;
        sched::sleep_ms(10);
    }
    for (size_t off = 24 * 4096; ok && off < 48 * 4096; off += 4096)
        ok = f->ops->read(f, back + off, 4096) == 4096;
    if (f) fs::file_unref(f);
    KEXPECT(ok && !memcmp(back, data, 48 * 4096));
    KEXPECT(fs::mosfs_cache_info(0, &a2) == 0);
    kern::kprintf("  read-ahead: %lu requests done in the background, %lu read by the reader, %lu waited for; "
                  "%lu misses after the pause\n", a1.ra_background - a0.ra_background, a2.ra_taken - a0.ra_taken,
                  a2.ra_waits - a0.ra_waits, a2.misses - a1.misses);
    KEXPECT(a1.ra_background > a0.ra_background && a2.misses - a1.misses < 4);
    // a thread reading for a MADV_RANDOM mapping gets no read-ahead
    for (int tries = 0; tries < 100; tries++) { // let the requests still pending finish
        bool busy = false;
        {
            sched::MutexGuard g(v->lock);
            fs::ra_reap(v);
            for (int i = 0; i < fs::RA_SLOTS; i++) busy |= v->ra[i].state != fs::RaReq::FREE;
            if (!busy) fs::drop_clean(v);
        }
        if (!busy) break;
        sched::sleep_ms(10);
    }
    KEXPECT(fs::mosfs_cache_info(0, &s1) == 0);
    sched::Thread* t = sched::current();
    t->no_readahead = true;
    f = nullptr;
    ok = fs::open("/tmp/ra.dat", MOS_O_RDONLY, 0, &f) == 0;
    for (size_t off = 0; ok && off < 64 * 4096; off += 4096) ok = f->ops->read(f, back + off, 4096) == 4096;
    if (f) fs::file_unref(f);
    t->no_readahead = false;
    fs::mosfs_cache_stats s2;
    KEXPECT(ok && !memcmp(back, data, 64 * 4096));
    KEXPECT(fs::mosfs_cache_info(0, &s2) == 0 && s2.readahead_blocks == s1.readahead_blocks);
    KEXPECT(fs::unlink("/tmp/ra.dat") == 0);
    mm::kfree(data);
    mm::kfree(back);
    return true;
}
