// Foreign file systems (FAT12/16/32, ext2/3/4, NTFS) in the VFS: block devices, locking,
// permissions and File objects around the portable drivers in common/fsx*.c.
//
// Every partition (and every unpartitioned disk) that one of the drivers recognises is
// mounted at /mnt/<device> by fsx_automount(). ext keeps Unix owners and modes; FAT and NTFS
// have none, so their files belong to root and everybody gets the owner's permissions
// (like a umask=0 mount on other systems): the read-only attribute still removes write access.
#include "fs/vfs.h"
#include "fs/file.h"
#include "fs/pcache.h"
#include "drivers/block.h"
#include "drivers/rtc.h"
#include "sched/sched.h"
#include "sched/sync.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"
#include "fsx.h"
#include "core/new.h"
#include "proc/cred.h"

namespace fs {

static constexpr uint32_t MAX_IO_SECTORS = 256; // 128 KiB per device request
static constexpr uint64_t FLUSH_INTERVAL_MS = 5000;

struct FsxVolume {
    fsx_volume fv;
    fsx_dev d;
    sched::Mutex lock;
    dev::BlockDevice* bd;
    bool unix_perms; // ext: owners and modes on disk
    bool dirty;      // written since the last sync
    bool down;       // unmounted at shutdown: every operation fails
    char prefix[32];
    struct OpenIno { uint64_t ino; uint32_t count; bool gone; }; // gone: lost a name while open
    OpenIno* open;
    int nopen, capopen;
};

static FsxVolume* g_vols[16];
static int g_nvols;

// ---- device access for the drivers
static int d_read(void* ctx, uint64_t sector, uint32_t count, void* buf) {
    auto* v = (FsxVolume*)ctx;
    uint8_t* p = (uint8_t*)buf;
    while (count) {
        uint32_t n = count < MAX_IO_SECTORS ? count : MAX_IO_SECTORS;
        int r = dev::block_read(v->bd, sector, n, p);
        if (r) return r;
        sector += n;
        count -= n;
        p += (size_t)n * 512;
    }
    return 0;
}

static int d_write(void* ctx, uint64_t sector, uint32_t count, const void* buf) {
    auto* v = (FsxVolume*)ctx;
    const uint8_t* p = (const uint8_t*)buf;
    while (count) {
        uint32_t n = count < MAX_IO_SECTORS ? count : MAX_IO_SECTORS;
        int r = dev::block_write(v->bd, sector, n, p);
        if (r) return r;
        sector += n;
        count -= n;
        p += (size_t)n * 512;
    }
    return 0;
}

static uint64_t d_now(void*) { return dev::rtc::now(); }

static FsxVolume::OpenIno* open_find(FsxVolume* v, uint64_t ino) {
    for (int i = 0; i < v->nopen; i++)
        if (v->open[i].ino == ino) return &v->open[i];
    return nullptr;
}

static int d_in_use(void* ctx, uint64_t ino) { return open_find((FsxVolume*)ctx, ino) != nullptr; }

static bool open_ref(FsxVolume* v, uint64_t ino) {
    if (auto* o = open_find(v, ino)) {
        o->count++;
        return true;
    }
    if (v->nopen == v->capopen) {
        int cap = v->capopen ? v->capopen * 2 : 16;
        auto* n = (FsxVolume::OpenIno*)mm::krealloc(v->open, cap * sizeof(FsxVolume::OpenIno));
        if (!n) return false;
        v->open = n;
        v->capopen = cap;
    }
    v->open[v->nopen++] = {ino, 1, false};
    return true;
}

static bool open_unref(FsxVolume* v, uint64_t ino) {
    auto* o = open_find(v, ino);
    if (!o || --o->count) return false;
    bool gone = o->gone;
    *o = v->open[--v->nopen];
    if (gone) pcache_forget(v, ino); // the inode may be freed now and its number reused
    return true;
}

// ino lost a name: its page-cache pages must not outlive it (the number may be reused).
static void forget_ino(FsxVolume* v, uint64_t ino) {
    pcache_forget(v, ino);
    if (auto* o = open_find(v, ino)) o->gone = true;
}

// ---- attributes
static uint32_t ftype(uint32_t mode) {
    switch (mode & FSX_IFMT) {
    case FSX_IFDIR: return MOS_FT_DIR;
    case FSX_IFLNK: return MOS_FT_LINK;
    default: return MOS_FT_FILE;
    }
}

// Permission bits as the VFS sees them (see the comment at the top for FAT and NTFS).
static uint32_t perms(FsxVolume* v, const fsx_stat& st) {
    if (v->unix_perms) return st.mode & 07777;
    uint32_t p = ((st.mode >> 6) & 7) * 0111;
    if (v->fv.readonly) p &= ~0222u;
    return p;
}

static bool is_dir(const fsx_stat& st) { return (st.mode & FSX_IFMT) == FSX_IFDIR; }

static void fill_stat(FsxVolume* v, const fsx_stat& in, mos_stat* st) {
    memset(st, 0, sizeof *st);
    st->size = in.size;
    st->type = ftype(in.mode);
    st->mode = perms(v, in);
    st->uid = v->unix_perms ? in.uid : 0;
    st->gid = v->unix_perms ? in.gid : 0;
    st->inode = (uint32_t)in.ino;
    st->links = in.links;
    st->mtime = in.mtime;
    st->ctime = in.ctime;
}

static_assert(sizeof(fsx_acl_entry) == sizeof(mos_acl_entry) && FSX_ACL_MAX == MOS_ACL_MAX &&
                  FSX_ACL_USER == MOS_ACL_USER && FSX_ACL_GROUP == MOS_ACL_GROUP && FSX_ACL_MASK == MOS_ACL_MASK &&
                  FSX_ACL_USER_OBJ == MOS_ACL_USER_OBJ && FSX_ACL_GROUP_OBJ == MOS_ACL_GROUP_OBJ &&
                  FSX_ACL_OTHER == MOS_ACL_OTHER,
              "ext ACL entries are passed to the VFS as they are");

static bool has_acls(FsxVolume* v) { return v->unix_perms && v->fv.ops->acl_get && v->fv.ops->acl_set; }

static int may(FsxVolume* v, const fsx_stat& st, int want, bool real = false) {
    if ((want & MOS_W_OK) && v->fv.readonly) return -MOS_EROFS;
    const proc::Cred* c = proc::current_cred();
    if (has_acls(v)) { // ext: POSIX access ACL in the inode's extended attributes
        fsx_acl_entry e[FSX_ACL_MAX];
        int n = v->fv.ops->acl_get(v->fv.fs, st.ino, e, FSX_ACL_MAX);
        if (n < 0) return n;
        if (n > 0)
            return proc::check_access_acl(c, st.mode & 07777, st.uid, st.gid, (const mos_acl_entry*)e, n, want,
                                          is_dir(st), real);
    }
    return proc::check_access(c, perms(v, st), v->unix_perms ? st.uid : 0, v->unix_perms ? st.gid : 0, want,
                              is_dir(st), real);
}

static int get(FsxVolume* v, const char* rel, uint64_t* ino, fsx_stat* st) {
    int r = fsx_lookup(&v->fv, rel, ino);
    return r ? r : v->fv.ops->getattr(v->fv.fs, *ino, st);
}

// Search permission on every directory on the way to the last component of rel.
static int search(FsxVolume* v, const char* rel, bool real = false) {
    const proc::Cred* c = proc::current_cred();
    if (proc::search_override(c, real)) return 0;
    char* prefix = (char*)mm::kmalloc(1024);
    if (!prefix) return -MOS_ENOMEM;
    size_t plen = 0;
    uint64_t ino;
    fsx_stat st;
    int r = get(v, "/", &ino, &st);
    const char* p = rel;
    while (!r) {
        while (*p == '/') p++;
        if (!*p) break;
        const char* e = p;
        while (*e && *e != '/') e++;
        if (!is_dir(st)) {
            r = -MOS_ENOTDIR;
            break;
        }
        if ((r = may(v, st, MOS_X_OK, real))) break;
        const char* n = e;
        while (*n == '/') n++;
        if (!*n) break;
        size_t len = (size_t)(e - p);
        if (plen + len + 2 > 1024) {
            r = -MOS_ENAMETOOLONG;
            break;
        }
        prefix[plen++] = '/';
        memcpy(prefix + plen, p, len);
        plen += len;
        prefix[plen] = 0;
        r = get(v, prefix, &ino, &st);
        p = e;
    }
    mm::kfree(prefix);
    return r;
}

static int parent_dir(FsxVolume* v, const char* rel, fsx_stat* parent) {
    uint64_t dir;
    const char* name;
    size_t len;
    int r = fsx_parent(&v->fv, rel, &dir, &name, &len);
    if (!r) r = v->fv.ops->getattr(v->fv.fs, dir, parent);
    return r ? r : may(v, *parent, MOS_W_OK | MOS_X_OK);
}

static int sticky_ok(FsxVolume* v, const fsx_stat& dir, const fsx_stat& victim) {
    const proc::Cred* c = proc::current_cred();
    if (!v->unix_perms || !(dir.mode & MOS_S_ISVTX) || proc::capable(c, MOS_CAP_FOWNER) || c->euid == victim.uid || c->euid == dir.uid)
        return 0;
    return -MOS_EPERM;
}

static void set_new_owner(FsxVolume* v, uint64_t ino) {
    if (!v->unix_perms) return;
    const proc::Cred* c = proc::current_cred();
    fsx_stat st{};
    st.uid = c->euid;
    st.gid = c->egid;
    v->fv.ops->setattr(v->fv.fs, ino, &st, FSX_SET_UID | FSX_SET_GID);
}

// ---- open files
struct XFile {
    FsxVolume* v;
    uint64_t ino;
    uint64_t cookie;
    uint32_t type; // MOS_FT_*
};

static int64_t xf_read(File* f, void* buf, size_t n) {
    auto* xf = (XFile*)f->priv;
    if (xf->type == MOS_FT_DIR) return -MOS_EISDIR;
    FsxVolume* v = xf->v;
    sched::MutexGuard g(v->lock);
    if (v->down) return -MOS_EIO;
    if (xf->type == MOS_FT_LINK) { // reading a link gives its target
        if (!v->fv.ops->readlink) return -MOS_EINVAL;
        char* t = (char*)mm::kmalloc(4096);
        if (!t) return -MOS_ENOMEM;
        int len = v->fv.ops->readlink(v->fv.fs, xf->ino, t, 4096);
        int64_t r = len;
        if (len >= 0) {
            r = f->offset >= (uint64_t)len ? 0 : (int64_t)((uint64_t)len - f->offset < n ? (uint64_t)len - f->offset : n);
            if (r > 0) memcpy(buf, t + f->offset, (size_t)r);
        }
        mm::kfree(t);
        if (r > 0) f->offset += r;
        return r;
    }
    int64_t r = v->fv.ops->read(v->fv.fs, xf->ino, f->offset, buf, n);
    if (r > 0) {
        pcache_read(v, xf->ino, f->offset, buf, (size_t)r); // stores into shared mappings
        f->offset += r;
    }
    return r;
}

static int64_t xf_write(File* f, const void* buf, size_t n) {
    auto* xf = (XFile*)f->priv;
    if (xf->type == MOS_FT_DIR) return -MOS_EISDIR;
    if (xf->type == MOS_FT_LINK) return -MOS_EINVAL;
    FsxVolume* v = xf->v;
    sched::MutexGuard g(v->lock);
    if (v->down) return -MOS_EIO;
    if (v->fv.readonly) return -MOS_EROFS;
    if (f->flags & MOS_O_APPEND) {
        fsx_stat st;
        if (v->fv.ops->getattr(v->fv.fs, xf->ino, &st) == 0) f->offset = st.size;
    }
    int64_t r = v->fv.ops->write(v->fv.fs, xf->ino, f->offset, buf, n);
    if (r > 0) {
        pcache_write(v, xf->ino, f->offset, buf, (size_t)r);
        f->offset += r;
        v->dirty = true;
    }
    return r;
}

static int64_t xf_seek(File* f, int64_t off, int whence) {
    auto* xf = (XFile*)f->priv;
    int64_t base = 0;
    if (whence == 1) base = (int64_t)f->offset;
    else if (whence == 2) {
        sched::MutexGuard g(xf->v->lock);
        if (xf->v->down) return -MOS_EIO;
        fsx_stat st;
        if (xf->v->fv.ops->getattr(xf->v->fv.fs, xf->ino, &st)) return -MOS_EIO;
        base = (int64_t)st.size;
    } else if (whence != 0) return -MOS_EINVAL;
    if (base + off < 0) return -MOS_EINVAL;
    f->offset = (uint64_t)(base + off);
    if (xf->type == MOS_FT_DIR && whence == 0 && off == 0) xf->cookie = 0;
    return (int64_t)f->offset;
}

static int xf_readdir(File* f, mos_dirent* out, int max) {
    auto* xf = (XFile*)f->priv;
    if (xf->type != MOS_FT_DIR) return -MOS_ENOTDIR;
    FsxVolume* v = xf->v;
    auto* e = (fsx_dirent*)mm::kmalloc(sizeof(fsx_dirent));
    if (!e) return -MOS_ENOMEM;
    sched::MutexGuard g(v->lock);
    if (v->down) return -MOS_EIO;
    int n = 0;
    while (n < max) {
        int r = v->fv.ops->readdir(v->fv.fs, xf->ino, &xf->cookie, e);
        if (r < 0) {
            if (!n) n = r;
            break;
        }
        if (r == 0) break;
        if (strlen(e->name) > MOS_NAME_MAX) continue; // cannot be named through the VFS
        out[n].inode = (uint32_t)e->ino;
        out[n].type = ftype(e->mode);
        strlcpy(out[n].name, e->name, sizeof out[n].name);
        n++;
    }
    mm::kfree(e);
    return n;
}

static int xf_stat(File* f, mos_stat* st) {
    auto* xf = (XFile*)f->priv;
    sched::MutexGuard g(xf->v->lock);
    if (xf->v->down) return -MOS_EIO;
    fsx_stat in;
    int r = xf->v->fv.ops->getattr(xf->v->fv.fs, xf->ino, &in);
    if (!r) fill_stat(xf->v, in, st);
    return r;
}

static void xf_close(File* f) {
    auto* xf = (XFile*)f->priv;
    {
        sched::MutexGuard g(xf->v->lock);
        if (open_unref(xf->v, xf->ino) && xf->v->fv.ops->release && !xf->v->fv.readonly && !xf->v->down)
            xf->v->fv.ops->release(xf->v->fv.fs, xf->ino);
    }
    mm::kfree(xf);
}

// The drivers write back per volume (ext journal commit, FAT tables, NTFS MFT), so fsync
// flushes the file's volume.
static int xf_fsync(File* f, bool) {
    FsxVolume* v = ((XFile*)f->priv)->v;
    sched::MutexGuard g(v->lock);
    if (v->down) return -MOS_EIO;
    if (v->fv.readonly || !v->dirty) return 0;
    v->dirty = false;
    return v->fv.ops->sync(v->fv.fs);
}

// ftruncate: the open mode stands for the write permission (checked at open).
static int xf_truncate(File* f, uint64_t len) {
    auto* xf = (XFile*)f->priv;
    if (xf->type == MOS_FT_DIR) return -MOS_EISDIR;
    FsxVolume* v = xf->v;
    sched::MutexGuard g(v->lock);
    if (v->down) return -MOS_EIO;
    if (v->fv.readonly) return -MOS_EROFS;
    int r = v->fv.ops->truncate(v->fv.fs, xf->ino, len);
    if (!r) {
        pcache_truncate(v, xf->ino, len);
        v->dirty = true;
    }
    return r;
}

// chmod and utime of one file, for the path-based and the open-file calls (volume locked).
static int chmod_st(FsxVolume* v, uint64_t ino, const fsx_stat& st, uint32_t mode) {
    if (v->fv.readonly) return -MOS_EROFS;
    const proc::Cred* c = proc::current_cred();
    uint32_t owner = v->unix_perms ? st.uid : 0;
    if (!proc::capable(c, MOS_CAP_FOWNER) && c->euid != owner) return -MOS_EPERM;
    mode &= 07777;
    if (v->unix_perms && !proc::capable(c, MOS_CAP_FSETID) && !proc::in_group(c, st.gid)) mode &= ~(uint32_t)MOS_S_ISGID;
    fsx_stat ns{};
    ns.mode = (st.mode & FSX_IFMT) | mode; // FAT/NTFS: the owner write bit sets the read-only attribute
    int r = v->fv.ops->setattr(v->fv.fs, ino, &ns, FSX_SET_MODE);
    if (!r) v->dirty = true;
    return r;
}

// POSIX utime: explicit times need the owner (or CAP_FOWNER); "now" also write permission.
static int utime_st(FsxVolume* v, uint64_t ino, const fsx_stat& st, const uint64_t* times) {
    if (v->fv.readonly) return -MOS_EROFS;
    const proc::Cred* c = proc::current_cred();
    bool owner = proc::capable(c, MOS_CAP_FOWNER) || c->euid == (v->unix_perms ? st.uid : 0);
    if (times && !owner) return -MOS_EPERM;
    if (!times && !owner && may(v, st, MOS_W_OK)) return -MOS_EACCES;
    uint64_t now = dev::rtc::now();
    fsx_stat ns{};
    ns.atime = times ? times[0] : now;
    ns.mtime = times ? times[1] : now;
    int r = v->fv.ops->setattr(v->fv.fs, ino, &ns, FSX_SET_MTIME | FSX_SET_ATIME);
    if (!r) v->dirty = true;
    return r;
}

static int xf_chmod(File* f, uint32_t mode) {
    auto* xf = (XFile*)f->priv;
    FsxVolume* v = xf->v;
    sched::MutexGuard g(v->lock);
    if (v->down) return -MOS_EIO;
    fsx_stat st;
    int r = v->fv.ops->getattr(v->fv.fs, xf->ino, &st);
    return r ? r : chmod_st(v, xf->ino, st, mode);
}

static int xf_utime(File* f, const uint64_t* times) {
    auto* xf = (XFile*)f->priv;
    FsxVolume* v = xf->v;
    sched::MutexGuard g(v->lock);
    if (v->down) return -MOS_EIO;
    fsx_stat st;
    int r = v->fv.ops->getattr(v->fv.fs, xf->ino, &st);
    return r ? r : utime_st(v, xf->ino, st, times);
}

static const FileOps g_file_ops = {xf_read, xf_write, xf_seek, xf_readdir, xf_stat, nullptr, xf_close, nullptr,
                                   xf_fsync, nullptr, nullptr, nullptr, xf_truncate, xf_chmod, xf_utime};

// ---- FsOps
static FsxVolume* vol(Mount* m) { return (FsxVolume*)m->priv; }

static int x_open(Mount* m, const char* rel, uint32_t flags, uint32_t mode, File** out) {
    FsxVolume* v = vol(m);
    sched::MutexGuard g(v->lock);
    if (v->down) return -MOS_EIO;
    int r = search(v, rel);
    if (r) return r;
    uint64_t ino;
    fsx_stat st;
    r = get(v, rel, &ino, &st);
    uint32_t acc = flags & MOS_O_ACCMODE;
    if (r == -MOS_ENOENT && (flags & MOS_O_CREAT)) {
        fsx_stat parent;
        if ((r = parent_dir(v, rel, &parent))) return r;
        uint32_t perm = (mode & 07777 ? mode : 0666) & ~proc::current_cred()->umask & 07777;
        if ((r = fsx_create(&v->fv, rel, FSX_IFREG | perm, &ino))) return r;
        v->dirty = true;
        set_new_owner(v, ino);
        r = v->fv.ops->getattr(v->fv.fs, ino, &st);
    } else if (r == 0) {
        if ((flags & MOS_O_CREAT) && (flags & MOS_O_EXCL)) return -MOS_EEXIST;
        int want = 0;
        if (flags & O_EXEC_CHECK) want |= MOS_X_OK;
        else if (acc != MOS_O_WRONLY) want |= MOS_R_OK;
        if (acc != MOS_O_RDONLY || (flags & MOS_O_TRUNC)) want |= MOS_W_OK;
        if ((r = may(v, st, want))) return r;
        if ((flags & O_EXEC_CHECK) && !(ftype(st.mode) == MOS_FT_FILE)) return -MOS_EACCES;
    }
    if (r) return r;
    uint32_t type = ftype(st.mode);
    if (type == MOS_FT_DIR && acc != MOS_O_RDONLY) return -MOS_EISDIR;
    if (type != MOS_FT_DIR && (flags & MOS_O_DIRECTORY)) return -MOS_ENOTDIR;
    if (type == MOS_FT_FILE && (flags & MOS_O_TRUNC) && acc != MOS_O_RDONLY && st.size) {
        if ((r = v->fv.ops->truncate(v->fv.fs, ino, 0))) return r;
        pcache_truncate(v, ino, 0);
        v->dirty = true;
    }
    auto* xf = (XFile*)mm::kcalloc(1, sizeof(XFile));
    if (!xf) return -MOS_ENOMEM;
    if (!open_ref(v, ino)) {
        mm::kfree(xf);
        return -MOS_ENOMEM;
    }
    xf->v = v;
    xf->ino = ino;
    xf->type = type;
    File* f = file_new(&g_file_ops, xf, flags & ~O_EXEC_CHECK, type == MOS_FT_DIR ? MOS_FT_DIR : MOS_FT_FILE);
    if (!f) {
        open_unref(v, ino);
        mm::kfree(xf);
        return -MOS_ENOMEM;
    }
    if (type == MOS_FT_FILE) {
        f->cache_dev = v;
        f->cache_ino = ino;
    }
    *out = f;
    return 0;
}

static int x_stat(Mount* m, const char* rel, mos_stat* st) {
    FsxVolume* v = vol(m);
    sched::MutexGuard g(v->lock);
    if (v->down) return -MOS_EIO;
    uint64_t ino;
    fsx_stat in;
    int r = search(v, rel);
    if (!r) r = get(v, rel, &ino, &in);
    if (!r) fill_stat(v, in, st);
    return r;
}

static int x_mkdir(Mount* m, const char* rel, uint32_t mode) {
    FsxVolume* v = vol(m);
    sched::MutexGuard g(v->lock);
    if (v->down) return -MOS_EIO;
    fsx_stat parent;
    int r = search(v, rel);
    if (!r) r = parent_dir(v, rel, &parent);
    if (r) return r;
    uint64_t ino;
    uint32_t perm = (mode & 07777 ? mode : 0777) & ~proc::current_cred()->umask & 07777;
    r = fsx_create(&v->fv, rel, FSX_IFDIR | perm, &ino);
    if (!r) {
        v->dirty = true;
        set_new_owner(v, ino);
    }
    return r;
}

static int remove_check(FsxVolume* v, const char* rel) {
    fsx_stat parent, victim;
    uint64_t ino;
    int r = search(v, rel);
    if (!r) r = parent_dir(v, rel, &parent);
    if (!r) r = get(v, rel, &ino, &victim);
    if (!r) r = sticky_ok(v, parent, victim);
    return r;
}

static int x_remove(Mount* m, const char* rel, int is_dir_wanted) {
    FsxVolume* v = vol(m);
    sched::MutexGuard g(v->lock);
    if (v->down) return -MOS_EIO;
    int r = remove_check(v, rel);
    uint64_t ino = 0;
    fsx_stat st;
    if (!r && get(v, rel, &ino, &st)) ino = 0;
    if (!r) r = fsx_remove(&v->fv, rel, is_dir_wanted);
    if (!r) v->dirty = true;
    if (!r && ino) forget_ino(v, ino);
    return r;
}

static int x_unlink(Mount* m, const char* rel) { return x_remove(m, rel, 0); }
static int x_rmdir(Mount* m, const char* rel) { return x_remove(m, rel, 1); }

static int x_rename(Mount* m, const char* a, const char* b) {
    FsxVolume* v = vol(m);
    sched::MutexGuard g(v->lock);
    if (v->down) return -MOS_EIO;
    int r = remove_check(v, a);
    if (r) return r;
    fsx_stat parent, existing;
    uint64_t ino;
    if ((r = search(v, b)) || (r = parent_dir(v, b, &parent))) return r;
    bool replaces = get(v, b, &ino, &existing) == 0;
    if (replaces && (r = sticky_ok(v, parent, existing))) return r;
    r = fsx_rename(&v->fv, a, b);
    if (!r) v->dirty = true;
    if (!r && replaces) forget_ino(v, ino); // the file that had name b
    return r;
}

static int x_truncate(Mount* m, const char* rel, uint64_t len) {
    FsxVolume* v = vol(m);
    sched::MutexGuard g(v->lock);
    if (v->down) return -MOS_EIO;
    uint64_t ino;
    fsx_stat st;
    int r = search(v, rel);
    if (!r) r = get(v, rel, &ino, &st);
    if (!r) r = may(v, st, MOS_W_OK);
    if (!r && is_dir(st)) r = -MOS_EISDIR;
    if (!r) r = v->fv.ops->truncate(v->fv.fs, ino, len);
    if (!r) {
        pcache_truncate(v, ino, len);
        v->dirty = true;
    }
    return r;
}

static int x_chmod(Mount* m, const char* rel, uint32_t mode) {
    FsxVolume* v = vol(m);
    sched::MutexGuard g(v->lock);
    if (v->down) return -MOS_EIO;
    uint64_t ino;
    fsx_stat st;
    int r = search(v, rel);
    if (!r) r = get(v, rel, &ino, &st);
    return r ? r : chmod_st(v, ino, st, mode);
}

static int x_utime(Mount* m, const char* rel, const uint64_t* times) {
    FsxVolume* v = vol(m);
    sched::MutexGuard g(v->lock);
    if (v->down) return -MOS_EIO;
    uint64_t ino;
    fsx_stat st;
    int r = search(v, rel);
    if (!r) r = get(v, rel, &ino, &st);
    return r ? r : utime_st(v, ino, st, times);
}

static int x_chown(Mount* m, const char* rel, uint32_t uid, uint32_t gid) {
    FsxVolume* v = vol(m);
    sched::MutexGuard g(v->lock);
    if (v->down) return -MOS_EIO;
    const proc::Cred* c = proc::current_cred();
    uint64_t ino;
    fsx_stat st;
    int r = search(v, rel);
    if (!r) r = get(v, rel, &ino, &st);
    if (r) return r;
    if (!v->unix_perms) return proc::capable(c, MOS_CAP_CHOWN) ? 0 : -MOS_EPERM; // no owners on disk
    if (v->fv.readonly) return -MOS_EROFS;
    if (!proc::capable(c, MOS_CAP_CHOWN)) {
        if (c->euid != st.uid || (uid != ~0u && uid != st.uid) || (gid != ~0u && !proc::in_group(c, gid)))
            return -MOS_EPERM;
    }
    fsx_stat ns{};
    unsigned mask = 0;
    if (uid != ~0u) ns.uid = uid, mask |= FSX_SET_UID;
    if (gid != ~0u) ns.gid = gid, mask |= FSX_SET_GID;
    if (!proc::capable(c, MOS_CAP_CHOWN) && !is_dir(st) && (st.mode & (MOS_S_ISUID | MOS_S_ISGID))) {
        ns.mode = st.mode & ~(uint32_t)(MOS_S_ISUID | MOS_S_ISGID);
        mask |= FSX_SET_MODE;
    }
    r = mask ? v->fv.ops->setattr(v->fv.fs, ino, &ns, mask) : 0;
    if (!r) v->dirty = true;
    return r;
}

static int x_access(Mount* m, const char* rel, int want, bool real) {
    FsxVolume* v = vol(m);
    sched::MutexGuard g(v->lock);
    if (v->down) return -MOS_EIO;
    uint64_t ino;
    fsx_stat st;
    int r = search(v, rel, real);
    if (!r) r = get(v, rel, &ino, &st);
    if (!r && want) r = may(v, st, want, real);
    return r;
}

static int x_sync(Mount* m) {
    FsxVolume* v = vol(m);
    sched::MutexGuard g(v->lock);
    if (v->down) return -MOS_EIO;
    if (v->fv.readonly) return 0;
    v->dirty = false;
    return v->fv.ops->sync(v->fv.fs);
}

// ACLs (ext only). The list returned always has the owner, owning group and others; the mode's
// group bits are the mask when there are named entries, as on MOSFS.
static int x_acl_get(Mount* m, const char* rel, mos_acl_entry* out, int max) {
    FsxVolume* v = vol(m);
    sched::MutexGuard g(v->lock);
    if (v->down) return -MOS_EIO;
    if (!has_acls(v)) return -MOS_EOPNOTSUPP;
    uint64_t ino;
    fsx_stat st;
    int r = search(v, rel);
    if (!r) r = get(v, rel, &ino, &st);
    if (r) return r;
    fsx_acl_entry e[FSX_ACL_MAX];
    int n = v->fv.ops->acl_get(v->fv.fs, ino, e, FSX_ACL_MAX);
    if (n < 0) return n;
    uint16_t mode = (uint16_t)st.mode;
    if (!n) {
        e[n++] = {FSX_ACL_USER_OBJ, 0, 0};
        e[n++] = {FSX_ACL_GROUP_OBJ, 0, 0};
        e[n++] = {FSX_ACL_OTHER, 0, 0};
    }
    bool masked = false;
    for (int i = 0; i < n; i++) masked |= e[i].tag == FSX_ACL_MASK;
    for (int i = 0; i < n; i++) {
        switch (e[i].tag) {
        case FSX_ACL_USER_OBJ: e[i].perm = (mode >> 6) & 7, e[i].id = st.uid; break;
        case FSX_ACL_GROUP_OBJ:
            e[i].id = st.gid;
            if (!masked) e[i].perm = (mode >> 3) & 7;
            break;
        case FSX_ACL_MASK: e[i].perm = (mode >> 3) & 7, e[i].id = 0; break;
        case FSX_ACL_OTHER: e[i].perm = mode & 7, e[i].id = 0; break;
        }
    }
    if (n > max) return -MOS_ERANGE;
    memcpy(out, e, (size_t)n * sizeof e[0]);
    return n;
}

static int x_acl_set(Mount* m, const char* rel, const mos_acl_entry* e, int n) {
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
            if (e[i].id > 0xFFFF) return -MOS_EINVAL; // inode owners are 16-bit
            for (int j = 0; j < i; j++)
                if (e[j].tag == e[i].tag && e[j].id == e[i].id) return -MOS_EINVAL;
            named++;
            break;
        default: return -MOS_EINVAL;
        }
    }
    if (user_obj < 0 || group_obj < 0 || other < 0 || (named && mask < 0)) return -MOS_EINVAL;
    // stored as Linux does: sorted by tag, named entries by id; none at all without named entries
    fsx_acl_entry s[FSX_ACL_MAX];
    int k = 0;
    if (named) {
        s[k++] = {FSX_ACL_USER_OBJ, (uint16_t)user_obj, 0};
        static const uint16_t tags[2] = {MOS_ACL_USER, MOS_ACL_GROUP};
        for (uint16_t tag : tags) {
            if (tag == MOS_ACL_GROUP) s[k++] = {FSX_ACL_GROUP_OBJ, (uint16_t)group_obj, 0};
            int first = k;
            for (int i = 0; i < n; i++) {
                if (e[i].tag != tag) continue;
                int j = k++;
                while (j > first && s[j - 1].id > e[i].id) { s[j] = s[j - 1]; j--; }
                s[j] = {e[i].tag, e[i].perm, e[i].id};
            }
        }
        s[k++] = {FSX_ACL_MASK, (uint16_t)mask, 0};
        s[k++] = {FSX_ACL_OTHER, (uint16_t)other, 0};
    }
    uint32_t group_bits = (uint32_t)(named ? mask : group_obj);
    FsxVolume* v = vol(m);
    sched::MutexGuard g(v->lock);
    if (v->down) return -MOS_EIO;
    if (!has_acls(v)) return -MOS_EOPNOTSUPP;
    const proc::Cred* c = proc::current_cred();
    uint64_t ino;
    fsx_stat st;
    int r = search(v, rel);
    if (!r) r = get(v, rel, &ino, &st);
    if (r) return r;
    if (v->fv.readonly) return -MOS_EROFS;
    if (!proc::capable(c, MOS_CAP_FOWNER) && c->euid != st.uid) return -MOS_EPERM;
    uint32_t perm = (st.mode & 07000) | (uint32_t)user_obj << 6 | group_bits << 3 | (uint32_t)other;
    r = v->fv.ops->acl_set(v->fv.fs, ino, perm, s, k);
    if (!r) v->dirty = true;
    return r;
}

static const FsOps g_ops = {x_open, x_stat, x_mkdir, x_unlink, x_rmdir, x_rename, x_truncate, x_sync,
                            x_chmod, x_chown, x_access, x_acl_get, x_acl_set, nullptr, x_utime};

static void flush_thread(void*) {
    for (;;) {
        sched::sleep_ms(FLUSH_INTERVAL_MS);
        for (int i = 0; i < g_nvols; i++) {
            FsxVolume* v = g_vols[i];
            sched::MutexGuard g(v->lock);
            if (v->down || !v->dirty || v->fv.readonly) continue;
            v->dirty = false;
            int r = v->fv.ops->sync(v->fv.fs);
            if (r) kern::kprintf("[fsx] %s: write-back failed: %d\n", v->prefix, r);
        }
    }
}

int fsx_mount_device(const char* prefix, dev::BlockDevice* bd, bool readonly) {
    if (g_nvols >= 16) return -MOS_ENOMEM;
    void* mem = mm::kcalloc(1, sizeof(FsxVolume));
    if (!mem) return -MOS_ENOMEM;
    FsxVolume* v = new (mem) FsxVolume();
    v->bd = bd;
    v->d = {v, d_read, d_write, d_now, mm::kmalloc, mm::kfree, bd->sectors, d_in_use};
    const fsx_ops* ops = fsx_probe(&v->d);
    if (!ops) {
        mm::kfree(mem);
        return -MOS_EINVAL;
    }
    int r = fsx_mount(&v->fv, ops, &v->d, readonly ? FSX_RDONLY : 0);
    if (r == -MOS_EROFS && !readonly) r = fsx_mount(&v->fv, ops, &v->d, FSX_RDONLY);
    if (r) {
        kern::kprintf("[fsx] %s: %s volume, mount failed (%d)\n", bd->name, ops->name, r);
        mm::kfree(mem);
        return r;
    }
    v->unix_perms = ops == &fsx_ext_ops;
    strlcpy(v->prefix, prefix, sizeof v->prefix);
    fsx_statfs sf{};
    if (ops->statfs) ops->statfs(v->fv.fs, &sf);
    // the driver may have chosen read-only itself (dirty NTFS volume, unknown ext features ...):
    // its statfs type then ends in "(ro)"
    size_t tl = strlen(sf.type);
    if (tl >= 4 && !strcmp(sf.type + tl - 4, "(ro)")) v->fv.readonly = 1;
    LOG("fsx", "%s: %s '%s' at %s, %lu/%lu MiB free%s", bd->name, sf.type[0] ? sf.type : ops->name, sf.label,
        prefix, sf.free_blocks * sf.block_size >> 20, sf.blocks * sf.block_size >> 20,
        v->fv.readonly ? ", read-only" : "");
    r = mount(prefix, &g_ops, v, ops->name, v->fv.readonly);
    if (r) {
        fsx_unmount(&v->fv);
        mm::kfree(mem);
        return r;
    }
    g_vols[g_nvols++] = v;
    if (g_nvols == 1) sched::start(sched::create_kernel_thread("fsxflush", flush_thread, nullptr, sched::PRIO_LOW));
    return 0;
}

static bool has_partitions(dev::BlockDevice* d) {
    for (int i = 0; i < dev::block_count(); i++)
        if (dev::block_get(i)->parent == d) return true;
    return false;
}

int fsx_automount() {
    int mounted = 0;
    int n = dev::block_count();
    for (int i = 0; i < n; i++) {
        dev::BlockDevice* d = dev::block_get(i);
        uint8_t t = d->part_type;
        // MOSFS, swap, extended partitions and disks that are split into partitions
        if (t == 0x4D || t == 0x82 || t == 0x05 || t == 0x0F || t == 0x85) continue;
        if (!d->parent && !t && has_partitions(d)) continue;
        if (d->sectors < 16) continue;
        char path[32];
        kern::ksnprintf(path, sizeof path, "/mnt/%s", d->name);
        fs::mkdir("/mnt", 0755);   // on the root file system; fails harmlessly if present
        fs::mkdir(path, 0755);     // so that ls /mnt shows the mount points
        // the EFI system partition holds the boot loader: look, but do not touch
        if (fsx_mount_device(path, d, t == 0xEF) == 0) mounted++;
    }
    return mounted;
}

// For tests and tools: the mounted volumes.
// A clean shutdown: write everything and unmount, so ext's state and NTFS's dirty flag say
// clean (they stay "in use" while mounted). The volumes refuse every operation afterwards.
void fsx_shutdown() {
    for (int i = 0; i < g_nvols; i++) {
        FsxVolume* v = g_vols[i];
        sched::MutexGuard g(v->lock);
        if (v->down || v->fv.readonly) continue;
        int r = fsx_unmount(&v->fv);
        v->down = true;
        if (r) kern::kprintf("[fsx] %s: unmount failed: %d\n", v->prefix, r);
    }
}

int fsx_volume_count() { return g_nvols; }
const char* fsx_volume_prefix(int i) { return i >= 0 && i < g_nvols ? g_vols[i]->prefix : nullptr; }
const char* fsx_volume_type(int i) { return i >= 0 && i < g_nvols ? g_vols[i]->fv.ops->name : nullptr; }
bool fsx_volume_readonly(int i) { return i >= 0 && i < g_nvols && g_vols[i]->fv.readonly; }

} // namespace fs

// ---- tests: every writable foreign volume that carries /hello.txt (the test runner's GPT
// disk, tests/mkfsxdisk.py) gets a round of file operations; the runner then checks the
// partitions with the host's fsck tools and reads /mos/renamed.txt back with them.
#include "core/ktest.h"

namespace {
bool fsx_volume_round(const char* pre, const char* type) {
    char p[96], q[96];
    uint8_t* data;
    size_t len;
    kern::ksnprintf(p, sizeof p, "%s/hello.txt", pre);
    KEXPECT(fs::read_whole_file(p, &data, &len) == 0);
    bool hello = len > 11 && !memcmp(data, "hello from ", 11);
    mm::kfree(data);
    KEXPECT(hello);
    kern::ksnprintf(p, sizeof p, "%s/mos", pre);
    int r = fs::mkdir(p, 0755);
    KEXPECT(r == 0 || r == -MOS_EEXIST);
    static uint8_t buf[100000];
    for (size_t i = 0; i < sizeof buf; i++) buf[i] = (uint8_t)(i * 31 + 7);
    kern::ksnprintf(p, sizeof p, "%s/mos/data.bin", pre);
    KEXPECT(fs::write_whole_file(p, buf, sizeof buf) == 0);
    KEXPECT(fs::read_whole_file(p, &data, &len) == 0);
    bool same = len == sizeof buf && !memcmp(data, buf, len);
    mm::kfree(data);
    KEXPECT(same);
    kern::ksnprintf(q, sizeof q, "%s/mos/renamed.txt", pre);
    fs::unlink(q);
    KEXPECT(fs::rename(p, q) == 0);
    mos_stat st;
    KEXPECT(fs::stat(q, &st) == 0 && st.size == sizeof buf && st.type == MOS_FT_FILE);
    KEXPECT(fs::stat(p, &st) == -MOS_ENOENT);
    mos_acl_entry acl[MOS_ACL_MAX];
    if (!strncmp(type, "ext", 3)) {
        const mos_acl_entry set[5] = {{MOS_ACL_OTHER, 4, 0}, {MOS_ACL_USER, 4, 1234}, {MOS_ACL_GROUP_OBJ, 4, 0},
                                      {MOS_ACL_USER_OBJ, 6, 0}, {MOS_ACL_MASK, 4, 0}};
        KEXPECT(fs::acl_set(q, set, 5) == 0);
        KEXPECT(fs::acl_get(q, acl, MOS_ACL_MAX) == 5);
        KEXPECT(acl[0].tag == MOS_ACL_USER_OBJ && acl[0].perm == 6 && acl[1].tag == MOS_ACL_USER &&
                acl[1].id == 1234 && acl[1].perm == 4 && acl[3].tag == MOS_ACL_MASK && acl[4].perm == 4);
        KEXPECT(fs::stat(q, &st) == 0 && st.mode == 0644);
    } else {
        KEXPECT(fs::acl_get(q, acl, MOS_ACL_MAX) == -MOS_EOPNOTSUPP);
    }
    // a few dozen names (with a long one) created and removed again
    for (int i = 0; i < 40; i++) {
        kern::ksnprintf(p, sizeof p, "%s/mos/A rather long file name number %d.txt", pre, i);
        KEXPECT(fs::write_whole_file(p, p, strlen(p)) == 0);
    }
    fs::File* d;
    kern::ksnprintf(p, sizeof p, "%s/mos", pre);
    KEXPECT(fs::open(p, MOS_O_RDONLY | MOS_O_DIRECTORY, 0, &d) == 0);
    static mos_dirent ents[64];
    int n = 0, got;
    bool seen = false;
    while ((got = d->ops->readdir(d, ents, 64)) > 0) {
        for (int i = 0; i < got; i++) seen |= !strcmp(ents[i].name, "renamed.txt");
        n += got;
    }
    fs::file_unref(d);
    KEXPECT(n == 41 && seen);
    for (int i = 0; i < 40; i++) {
        kern::ksnprintf(p, sizeof p, "%s/mos/A rather long file name number %d.txt", pre, i);
        KEXPECT(fs::unlink(p) == 0);
    }
    // ftruncate through the open file: shrink, then grow with zeros
    kern::ksnprintf(p, sizeof p, "%s/mos/trunc.bin", pre);
    KEXPECT(fs::write_whole_file(p, buf, 5000) == 0);
    fs::File* t;
    KEXPECT(fs::open(p, MOS_O_RDWR, 0, &t) == 0);
    KEXPECT(t->ops->truncate && t->ops->truncate(t, 100) == 0);
    KEXPECT(fs::stat(p, &st) == 0 && st.size == 100);
    KEXPECT(t->ops->truncate(t, 300) == 0);
    static uint8_t back[300];
    KEXPECT(fs::file_pread(t, back, sizeof back, 0) == 300);
    bool zeros = !memcmp(back, buf, 100);
    for (int i = 100; i < 300; i++) zeros &= back[i] == 0;
    KEXPECT(zeros);
    fs::file_unref(t);
    KEXPECT(fs::unlink(p) == 0);
    kern::ksnprintf(p, sizeof p, "%s/mos/sub", pre);
    KEXPECT(fs::mkdir(p, 0755) == 0);
    kern::ksnprintf(p, sizeof p, "%s/mos", pre);
    KEXPECT(fs::rmdir(p) == -MOS_ENOTEMPTY);
    kern::ksnprintf(p, sizeof p, "%s/mos/sub", pre);
    KEXPECT(fs::rmdir(p) == 0);
    fs::sync_all();
    kern::kprintf("FSX-KTEST %s %s ok\n", pre, type);
    return true;
}
} // namespace

KTEST("late", fsx_volumes) {
    int tested = 0;
    for (int i = 0; i < fs::fsx_volume_count(); i++) {
        const char* pre = fs::fsx_volume_prefix(i);
        char p[64];
        mos_stat st;
        kern::ksnprintf(p, sizeof p, "%s/hello.txt", pre);
        if (fs::fsx_volume_readonly(i) || fs::stat(p, &st)) continue;
        if (!fsx_volume_round(pre, fs::fsx_volume_type(i))) return false;
        tested++;
    }
    kern::kprintf("  %d foreign volume(s) mounted, %d tested\n", fs::fsx_volume_count(), tested);
    return true;
}
