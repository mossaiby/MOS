// Path-based file system calls: open, stat, mkdir, rmdir, unlink, rename, chdir, getcwd, truncate, pipe.
#include "syscall/syscall.h"
#include "syscall/uaccess.h"
#include "proc/process.h"
#include "fs/vfs.h"
#include "fs/file.h"
#include "mos_common.h"
#include "mm/mm.h"

namespace sys {

void register_fd_syscalls();

// Copy a user path and resolve it against the caller's cwd.
static int user_path(uint64_t upath, char* out, size_t n) {
    char tmp[256];
    int64_t r = strncpy_from_user(tmp, (const char*)upath, sizeof tmp);
    if (r < 0) return (int)r;
    if (r == 0) return -MOS_ENOENT;
    return fs::path_resolve(proc::current()->cwd, tmp, out, n);
}

#define PATH(var, arg)                         \
    char var[256];                             \
    {                                          \
        int e_ = user_path(arg, var, sizeof var); \
        if (e_ < 0) return e_;                 \
    }

static int64_t sys_open(uint64_t upath, uint64_t flags, uint64_t mode, uint64_t, uint64_t, uint64_t) {
    PATH(path, upath);
    fs::File* f;
    int r = fs::open(path, (uint32_t)flags & ~(fs::O_EXEC_CHECK | MOS_O_CLOEXEC), (uint32_t)mode, &f);
    if (r) return r;
    int fd = proc::fd_alloc(proc::current(), f, 0, flags & MOS_O_CLOEXEC);
    if (fd < 0) fs::file_unref(f);
    return fd;
}

static int64_t sys_stat(uint64_t upath, uint64_t ust, uint64_t, uint64_t, uint64_t, uint64_t) {
    PATH(path, upath);
    mos_stat st;
    int r = fs::stat(path, &st);
    if (r) return r;
    return copy_to_user((void*)ust, &st, sizeof st);
}

static int64_t sys_mkdir(uint64_t upath, uint64_t mode, uint64_t, uint64_t, uint64_t, uint64_t) {
    PATH(path, upath);
    return fs::mkdir(path, (uint32_t)mode);
}

static int64_t sys_rmdir(uint64_t upath, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    PATH(path, upath);
    return fs::rmdir(path);
}

static int64_t sys_unlink(uint64_t upath, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    PATH(path, upath);
    return fs::unlink(path);
}

static int64_t sys_rename(uint64_t ua, uint64_t ub, uint64_t, uint64_t, uint64_t, uint64_t) {
    PATH(a, ua);
    PATH(b, ub);
    return fs::rename(a, b);
}

static int64_t sys_truncate(uint64_t upath, uint64_t len, uint64_t, uint64_t, uint64_t, uint64_t) {
    PATH(path, upath);
    return fs::truncate(path, len);
}

static int64_t sys_chdir(uint64_t upath, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    PATH(path, upath);
    mos_stat st;
    int r = fs::stat(path, &st);
    if (r) return r;
    if (st.type != MOS_FT_DIR) return -MOS_ENOTDIR;
    if ((r = fs::access(path, MOS_X_OK, false))) return r; // search permission
    strlcpy(proc::current()->cwd, path, sizeof proc::current()->cwd);
    return 0;
}

static int64_t sys_chmod(uint64_t upath, uint64_t mode, uint64_t, uint64_t, uint64_t, uint64_t) {
    PATH(path, upath);
    return fs::chmod(path, (uint32_t)mode);
}

static int64_t sys_chown(uint64_t upath, uint64_t uid, uint64_t gid, uint64_t, uint64_t, uint64_t) {
    PATH(path, upath);
    return fs::chown(path, (uint32_t)uid, (uint32_t)gid);
}

static int64_t sys_utime(uint64_t upath, uint64_t utimes, uint64_t, uint64_t, uint64_t, uint64_t) {
    PATH(path, upath);
    uint64_t t[2];
    if (utimes && copy_from_user(t, (const void*)utimes, sizeof t)) return -MOS_EFAULT;
    return fs::utime(path, utimes ? t : nullptr);
}

static int64_t sys_access(uint64_t upath, uint64_t mode, uint64_t, uint64_t, uint64_t, uint64_t) {
    PATH(path, upath);
    return fs::access(path, (int)(mode & 7), true); // real ids, as POSIX access()
}

static int64_t sys_acl_get(uint64_t upath, uint64_t ubuf, uint64_t max, uint64_t, uint64_t, uint64_t) {
    PATH(path, upath);
    mos_acl_entry e[MOS_ACL_MAX];
    int n = fs::acl_get(path, e, MOS_ACL_MAX);
    if (n < 0) return n;
    if ((uint64_t)n > max) return -MOS_ERANGE;
    if (n && copy_to_user((void*)ubuf, e, (size_t)n * sizeof e[0]) < 0) return -MOS_EFAULT;
    return n;
}

static int64_t sys_acl_set(uint64_t upath, uint64_t ubuf, uint64_t n, uint64_t, uint64_t, uint64_t) {
    PATH(path, upath);
    if (n < 3 || n > MOS_ACL_MAX) return -MOS_EINVAL;
    mos_acl_entry e[MOS_ACL_MAX];
    if (copy_from_user(e, (const void*)ubuf, (size_t)n * sizeof e[0]) < 0) return -MOS_EFAULT;
    return fs::acl_set(path, e, (int)n);
}

static int64_t sys_quotactl(uint64_t op, uint64_t upath, uint64_t uq, uint64_t n, uint64_t, uint64_t) {
    PATH(path, upath);
    if (op == MOS_QUOTA_LIST) {
        if (!proc::capable(MOS_CAP_SYS_ADMIN)) return -MOS_EPERM;
        if (n > MOS_QUOTA_MAX) n = MOS_QUOTA_MAX;
        mos_quota* q = (mos_quota*)mm::kcalloc(MOS_QUOTA_MAX, sizeof(mos_quota));
        if (!q) return -MOS_ENOMEM;
        int r = fs::quotactl(path, MOS_QUOTA_LIST, q, (int)n);
        if (r > 0 && copy_to_user((void*)uq, q, (size_t)r * sizeof *q) < 0) r = -MOS_EFAULT;
        mm::kfree(q);
        return r;
    }
    if (op != MOS_QUOTA_GET && op != MOS_QUOTA_SET) return -MOS_EINVAL;
    mos_quota q;
    if (copy_from_user(&q, (const void*)uq, sizeof q) < 0) return -MOS_EFAULT;
    bool own = op == MOS_QUOTA_GET && q.uid == proc::current_cred()->euid;
    if (!own && !proc::capable(MOS_CAP_SYS_ADMIN)) return -MOS_EPERM;
    int r = fs::quotactl(path, (int)op, &q, 0);
    if (!r && op == MOS_QUOTA_GET && copy_to_user((void*)uq, &q, sizeof q) < 0) r = -MOS_EFAULT;
    return r;
}

static int64_t sys_getcwd(uint64_t ubuf, uint64_t n, uint64_t, uint64_t, uint64_t, uint64_t) {
    const char* cwd = proc::current()->cwd;
    size_t len = strlen(cwd) + 1;
    if (n < len) return -MOS_ERANGE;
    int r = copy_to_user((void*)ubuf, cwd, len);
    return r < 0 ? r : (int64_t)len;
}

static int64_t sys_pipe2(uint64_t ufds, uint64_t flags, uint64_t, uint64_t, uint64_t, uint64_t) {
    if (flags & ~(uint64_t)(MOS_O_CLOEXEC | MOS_O_NONBLOCK)) return -MOS_EINVAL;
    bool cloexec = flags & MOS_O_CLOEXEC;
    fs::File *r, *w;
    int e = fs::pipe_create(&r, &w);
    if (e) return e;
    r->flags |= flags & MOS_O_NONBLOCK;
    w->flags |= flags & MOS_O_NONBLOCK;
    proc::Process* p = proc::current();
    int fds[2] = {proc::fd_alloc(p, r, 0, cloexec), -1};
    if (fds[0] >= 0) fds[1] = proc::fd_alloc(p, w, 0, cloexec);
    if (fds[0] < 0 || fds[1] < 0) {
        if (fds[0] >= 0) proc::fd_close(p, fds[0]);
        else fs::file_unref(r);
        fs::file_unref(w);
        return -MOS_EMFILE;
    }
    if (copy_to_user((void*)ufds, fds, sizeof fds) < 0) {
        proc::fd_close(p, fds[0]);
        proc::fd_close(p, fds[1]);
        return -MOS_EFAULT;
    }
    return 0;
}

static int64_t sys_pipe(uint64_t ufds, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return sys_pipe2(ufds, 0, 0, 0, 0, 0); // the old call has one argument: rsi is undefined
}

void register_fs_syscalls() {
    register_fd_syscalls();
    register_syscall(SYS_OPEN, sys_open);
    register_syscall(SYS_STAT, sys_stat);
    register_syscall(SYS_MKDIR, sys_mkdir);
    register_syscall(SYS_RMDIR, sys_rmdir);
    register_syscall(SYS_UNLINK, sys_unlink);
    register_syscall(SYS_RENAME, sys_rename);
    register_syscall(SYS_TRUNCATE, sys_truncate);
    register_syscall(SYS_CHDIR, sys_chdir);
    register_syscall(SYS_CHMOD, sys_chmod);
    register_syscall(SYS_UTIME, sys_utime);
    register_syscall(SYS_CHOWN, sys_chown);
    register_syscall(SYS_ACCESS, sys_access);
    register_syscall(SYS_GETCWD, sys_getcwd);
    register_syscall(SYS_ACL_GET, sys_acl_get);
    register_syscall(SYS_ACL_SET, sys_acl_set);
    register_syscall(SYS_QUOTACTL, sys_quotactl);
    register_syscall(SYS_PIPE, sys_pipe);
    register_syscall(SYS_PIPE2, sys_pipe2);
}

} // namespace sys
