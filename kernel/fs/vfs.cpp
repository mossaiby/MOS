#include "fs/vfs.h"
#include "fs/file.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace fs {

static Mount g_mounts[24];
static int g_nmounts;

int mount(const char* prefix, const FsOps* ops, void* priv, const char* type, bool readonly) {
    if (g_nmounts >= 24) return -MOS_ENOMEM;
    Mount& m = g_mounts[g_nmounts];
    strlcpy(m.prefix, prefix, sizeof m.prefix);
    m.ops = ops;
    m.priv = priv;
    strlcpy(m.type, type ? type : "unknown", sizeof m.type);
    m.readonly = readonly;
    __atomic_store_n(&g_nmounts, g_nmounts + 1, __ATOMIC_RELEASE); // readers see a complete entry
    LOG("vfs", "mounted %s", prefix);
    return 0;
}

int mount_count() { return __atomic_load_n(&g_nmounts, __ATOMIC_ACQUIRE); }
const Mount* mount_at(int i) { return i >= 0 && i < mount_count() ? &g_mounts[i] : nullptr; }

// Longest-prefix match; *rel receives the path inside the mount (always starts with '/').
static Mount* resolve(const char* path, const char** rel) {
    Mount* best = nullptr;
    size_t best_len = 0;
    for (int i = 0; i < g_nmounts; i++) {
        size_t l = strlen(g_mounts[i].prefix);
        bool match = l == 1 ? path[0] == '/'
                            : !strncmp(path, g_mounts[i].prefix, l) && (path[l] == '/' || path[l] == 0);
        if (match && l >= best_len) {
            best = &g_mounts[i];
            best_len = l;
        }
    }
    if (best) {
        *rel = best_len == 1 ? path : path + best_len;
        if (!**rel) *rel = "/";
    }
    return best;
}

int path_resolve(const char* cwd, const char* path, char* out, size_t n) {
    char buf[512];
    size_t len = 0;
    if (path[0] != '/') {
        len = strlcpy(buf, cwd && cwd[0] ? cwd : "/", sizeof buf);
        if (len >= sizeof buf - 1) return -MOS_ENAMETOOLONG;
        buf[len++] = '/';
    }
    size_t pl = strlen(path);
    if (len + pl >= sizeof buf) return -MOS_ENAMETOOLONG;
    memcpy(buf + len, path, pl + 1);
    size_t o = 0;
    out[o++] = '/';
    const char* s = buf;
    while (*s) {
        while (*s == '/') s++;
        if (!*s) break;
        const char* e = s;
        while (*e && *e != '/') e++;
        size_t cl = e - s;
        if (cl == 1 && s[0] == '.') {
        } else if (cl == 2 && s[0] == '.' && s[1] == '.') {
            if (o > 1) {
                o--;
                while (o > 1 && out[o - 1] != '/') o--;
                if (o > 1) o--;
            }
        } else {
            if (cl > MOS_NAME_MAX) return -MOS_ENAMETOOLONG;
            if (o > 1) out[o++] = '/';
            if (o + cl + 1 >= n) return -MOS_ENAMETOOLONG;
            memcpy(out + o, s, cl);
            o += cl;
        }
        s = e;
    }
    out[o] = 0;
    return 0;
}

#define DISPATCH(op, path, ...)                                \
    const char* rel;                                           \
    Mount* m = resolve(path, &rel);                            \
    if (!m) return -MOS_ENOENT;                                \
    if (!m->ops->op) return -MOS_EPERM;                        \
    return m->ops->op(m, rel, ##__VA_ARGS__)

int open(const char* path, uint32_t flags, uint32_t mode, File** out) { DISPATCH(open, path, flags, mode, out); }
int stat(const char* path, mos_stat* st) { DISPATCH(stat, path, st); }
int mkdir(const char* path, uint32_t mode) { DISPATCH(mkdir, path, mode); }
int unlink(const char* path) { DISPATCH(unlink, path); }
int rmdir(const char* path) { DISPATCH(rmdir, path); }
int truncate(const char* path, uint64_t len) { DISPATCH(truncate, path, len); }
int chmod(const char* path, uint32_t mode) { DISPATCH(chmod, path, mode); }
int chown(const char* path, uint32_t uid, uint32_t gid) { DISPATCH(chown, path, uid, gid); }
int utime(const char* path, const uint64_t* times) { DISPATCH(utime, path, times); }
int acl_get(const char* path, mos_acl_entry* out, int max) {
    const char* rel;
    Mount* m = resolve(path, &rel);
    if (!m) return -MOS_ENOENT;
    if (!m->ops->acl_get) return -MOS_EOPNOTSUPP;
    return m->ops->acl_get(m, rel, out, max);
}
int acl_set(const char* path, const mos_acl_entry* e, int n) {
    const char* rel;
    Mount* m = resolve(path, &rel);
    if (!m) return -MOS_ENOENT;
    if (!m->ops->acl_set) return -MOS_EOPNOTSUPP;
    if (m->readonly) return -MOS_EROFS;
    return m->ops->acl_set(m, rel, e, n);
}
int quotactl(const char* path, int op, mos_quota* q, int n) {
    const char* rel;
    Mount* m = resolve(path, &rel);
    if (!m) return -MOS_ENOENT;
    if (!m->ops->quota) return -MOS_EOPNOTSUPP;
    if (op == MOS_QUOTA_SET && m->readonly) return -MOS_EROFS;
    return m->ops->quota(m, op, q, n);
}
int access(const char* path, int want, bool real) {
    const char* rel;
    Mount* m = resolve(path, &rel);
    if (!m) return -MOS_ENOENT;
    if (!m->ops->access) { mos_stat st; return m->ops->stat ? m->ops->stat(m, rel, &st) : 0; } // no permissions
    return m->ops->access(m, rel, want, real);
}

int rename(const char* from, const char* to) {
    const char *r1, *r2;
    Mount* a = resolve(from, &r1);
    Mount* b = resolve(to, &r2);
    if (!a || !b) return -MOS_ENOENT;
    if (a != b) return -MOS_EXDEV;
    if (!a->ops->rename) return -MOS_EPERM;
    return a->ops->rename(a, r1, r2);
}

void sync_all() {
    for (int i = 0; i < g_nmounts; i++)
        if (g_mounts[i].ops->sync) g_mounts[i].ops->sync(&g_mounts[i]);
}

static int read_file(const char* path, uint32_t flags, uint8_t** data, size_t* len, mos_stat* stout) {
    File* f;
    int r = open(path, flags, 0, &f);
    if (r) return r;
    mos_stat st;
    memset(&st, 0, sizeof st);
    if (f->ops->stat) f->ops->stat(f, &st);
    if (stout) *stout = st;
    if (st.type == MOS_FT_DIR) {
        file_unref(f);
        return -MOS_EISDIR;
    }
    if (st.size > (256ull << 20)) {
        file_unref(f);
        return -MOS_EFBIG;
    }
    uint8_t* buf = (uint8_t*)mm::kmalloc(st.size ? st.size : 1);
    if (!buf) {
        file_unref(f);
        return -MOS_ENOMEM;
    }
    size_t got = 0;
    while (got < st.size) {
        int64_t n = f->ops->read(f, buf + got, st.size - got);
        if (n <= 0) break;
        got += n;
    }
    file_unref(f);
    *data = buf;
    *len = got;
    return 0;
}

int read_whole_file(const char* path, uint8_t** data, size_t* len) {
    return read_file(path, MOS_O_RDONLY, data, len, nullptr);
}

int read_exec_file(const char* path, uint8_t** data, size_t* len, mos_stat* st) {
    return read_file(path, MOS_O_RDONLY | O_EXEC_CHECK, data, len, st);
}

int write_whole_file(const char* path, const void* data, size_t len) {
    File* f;
    int r = open(path, MOS_O_WRONLY | MOS_O_CREAT | MOS_O_TRUNC, 0644, &f);
    if (r) return r;
    int64_t w = f->ops->write(f, data, len);
    file_unref(f);
    return w == (int64_t)len ? 0 : (w < 0 ? (int)w : -MOS_EIO);
}

} // namespace fs
