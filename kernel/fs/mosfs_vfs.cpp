// MOSFS volumes in the VFS: block cache, locking and File objects around common/mosfs_core.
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

// ---- write-through block cache (per volume, protected by the volume lock)
static constexpr int CACHE_BLOCKS = 1024; // 4 MiB per volume
static constexpr int HASH = 256;

struct CacheEntry {
    uint32_t block;
    bool valid;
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
    uint64_t hits, misses;
};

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

static CacheEntry* cache_victim(Volume* v) {
    CacheEntry* e = container_of(v->lru.head.prev, CacheEntry, lru); // least recent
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
    int r = dev::block_read(v->bd, (uint64_t)b * 8, 8, e->data);
    if (r) return r;
    cache_insert(v, e, b);
    memcpy(buf, e->data, MOSFS_BLOCK_SIZE);
    return 0;
}

static int vol_write(void* ctx, uint32_t b, const void* buf) {
    Volume* v = (Volume*)ctx;
    int r = dev::block_write(v->bd, (uint64_t)b * 8, 8, buf);
    if (r) return r;
    CacheEntry* e = cache_lookup(v, b);
    if (!e) {
        e = cache_victim(v);
        cache_insert(v, e, b);
    } else {
        cache_touch(v, e);
    }
    memcpy(e->data, buf, MOSFS_BLOCK_SIZE);
    return 0;
}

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
    return mosfs_unmount(&v->fs); // writes a clean superblock; the volume stays usable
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
    mosfs_dev d = {v, vol_read, vol_write, vol_now, mm::kmalloc, mm::kfree};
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
    if (!was_clean) {
        int problems = mosfs_check(&v->fs, report, nullptr);
        kern::kprintf("[mosfs] %s was not cleanly unmounted: %d problem(s) found\n", blockdev, problems);
    }
    mosfs_statfs s;
    mosfs_statfs_get(&v->fs, &s);
    LOG("mosfs", "%s: label '%s', %u/%u blocks free, %u/%u inodes free", blockdev, s.label, s.free_blocks,
        s.total_blocks, s.free_inodes, s.inode_count);
    return mount(prefix, &g_ops, v);
}

} // namespace fs
