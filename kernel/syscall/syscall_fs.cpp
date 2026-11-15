// File-descriptor system calls.
#include "syscall/syscall.h"
#include "syscall/uaccess.h"
#include "proc/process.h"
#include "fs/file.h"
#include "fs/vfs.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace sys {

static constexpr size_t IO_CHUNK = 16384;

struct FileRef {
    fs::File* f;
    explicit FileRef(int fd) : f(proc::fd_get(proc::current(), fd)) {}
    ~FileRef() { fs::file_unref(f); }
};

static int64_t sys_write(uint64_t fd, uint64_t ubuf, uint64_t n, uint64_t, uint64_t, uint64_t) {
    FileRef r((int)fd);
    if (!r.f) return -MOS_EBADF;
    if (!r.f->ops->write || (r.f->flags & MOS_O_ACCMODE) == MOS_O_RDONLY) return -MOS_EBADF;
    if (!user_range_ok(ubuf, n, false)) return -MOS_EFAULT;
    uint8_t* tmp = (uint8_t*)mm::kmalloc(n < IO_CHUNK ? (n ? n : 1) : IO_CHUNK);
    if (!tmp) return -MOS_ENOMEM;
    int64_t done = 0;
    while ((uint64_t)done < n) {
        size_t c = n - done < IO_CHUNK ? n - done : IO_CHUNK;
        user_memcpy(tmp, (void*)(ubuf + done), c);
        int64_t w = r.f->ops->write(r.f, tmp, c);
        if (w < 0) { if (!done) done = w; break; }
        done += w;
        if ((size_t)w < c) break;
    }
    mm::kfree(tmp);
    return done;
}

static int64_t sys_read(uint64_t fd, uint64_t ubuf, uint64_t n, uint64_t, uint64_t, uint64_t) {
    FileRef r((int)fd);
    if (!r.f) return -MOS_EBADF;
    if (!r.f->ops->read || (r.f->flags & MOS_O_ACCMODE) == MOS_O_WRONLY) return -MOS_EBADF;
    if (!user_range_ok(ubuf, n, true)) return -MOS_EFAULT;
    size_t c = n < IO_CHUNK ? n : IO_CHUNK;
    uint8_t* tmp = (uint8_t*)mm::kmalloc(c ? c : 1);
    if (!tmp) return -MOS_ENOMEM;
    int64_t got = r.f->ops->read(r.f, tmp, c);
    if (got > 0) user_memcpy((void*)ubuf, tmp, got);
    mm::kfree(tmp);
    return got;
}

static int64_t sys_close(uint64_t fd, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return proc::fd_close(proc::current(), (int)fd);
}

static int64_t sys_dup2(uint64_t oldfd, uint64_t newfd, uint64_t, uint64_t, uint64_t, uint64_t) {
    proc::Process* p = proc::current();
    if (newfd >= (uint64_t)proc::MAX_FDS) return -MOS_EBADF;
    fs::File* f = proc::fd_get(p, (int)oldfd);
    if (!f) return -MOS_EBADF;
    if (oldfd == newfd) { fs::file_unref(f); return (int64_t)newfd; }
    fs::File* old;
    {
        sched::MutexGuard g(p->fd_lock);
        old = p->fds[newfd];
        p->fds[newfd] = f;
    }
    fs::file_unref(old);
    return (int64_t)newfd;
}

static int64_t sys_ioctl(uint64_t fd, uint64_t req, uint64_t arg, uint64_t, uint64_t, uint64_t) {
    FileRef r((int)fd);
    if (!r.f) return -MOS_EBADF;
    if (!r.f->ops->ioctl) return -MOS_ENOTTY;
    return r.f->ops->ioctl(r.f, req, arg);
}

static int64_t sys_fstat(uint64_t fd, uint64_t ust, uint64_t, uint64_t, uint64_t, uint64_t) {
    FileRef r((int)fd);
    if (!r.f) return -MOS_EBADF;
    mos_stat st;
    memset(&st, 0, sizeof st);
    st.type = r.f->type;
    if (r.f->ops->stat) {
        int e = r.f->ops->stat(r.f, &st);
        if (e < 0) return e;
    }
    return copy_to_user((void*)ust, &st, sizeof st);
}

static int64_t sys_seek(uint64_t fd, uint64_t off, uint64_t whence, uint64_t, uint64_t, uint64_t) {
    FileRef r((int)fd);
    if (!r.f) return -MOS_EBADF;
    if (!r.f->ops->seek) return -MOS_ESPIPE;
    return r.f->ops->seek(r.f, (int64_t)off, (int)whence);
}

static int64_t sys_readdir(uint64_t fd, uint64_t ubuf, uint64_t max, uint64_t, uint64_t, uint64_t) {
    FileRef r((int)fd);
    if (!r.f) return -MOS_EBADF;
    if (!r.f->ops->readdir) return -MOS_ENOTDIR;
    if (max > 64) max = 64;
    mos_dirent* tmp = (mos_dirent*)mm::kmalloc(max * sizeof(mos_dirent) + 1);
    if (!tmp) return -MOS_ENOMEM;
    int n = r.f->ops->readdir(r.f, tmp, (int)max);
    int e = n > 0 ? copy_to_user((void*)ubuf, tmp, n * sizeof(mos_dirent)) : 0;
    mm::kfree(tmp);
    return e < 0 ? e : n;
}

void register_fd_syscalls() {
    register_syscall(SYS_WRITE, sys_write);
    register_syscall(SYS_READ, sys_read);
    register_syscall(SYS_CLOSE, sys_close);
    register_syscall(SYS_DUP2, sys_dup2);
    register_syscall(SYS_IOCTL, sys_ioctl);
    register_syscall(SYS_FSTAT, sys_fstat);
    register_syscall(SYS_SEEK, sys_seek);
    register_syscall(SYS_READDIR, sys_readdir);
}

} // namespace sys
