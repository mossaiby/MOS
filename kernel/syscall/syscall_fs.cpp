// File-descriptor system calls.
#include "syscall/syscall.h"
#include "syscall/uaccess.h"
#include "proc/process.h"
#include "fs/file.h"
#include "fs/vfs.h"
#include "fs/flock.h"
#include "mm/mm.h"
#include "core/time.h"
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
        if (user_memcpy(tmp, (void*)(ubuf + done), c) < 0) {
            if (!done) done = -MOS_EFAULT;
            break;
        }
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
    if (got > 0 && user_memcpy((void*)ubuf, tmp, got) < 0) got = -MOS_EFAULT;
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
        p->fd_cloexec &= ~(1ull << newfd);
    }
    fs::locks_file_closed(p->pid, old);
    fs::file_unref(old);
    return (int64_t)newfd;
}

static int64_t sys_fcntl(uint64_t fd, uint64_t cmd, uint64_t arg, uint64_t, uint64_t, uint64_t) {
    proc::Process* p = proc::current();
    FileRef r((int)fd);
    if (!r.f) return -MOS_EBADF;
    switch (cmd) {
    case MOS_F_DUPFD:
    case MOS_F_DUPFD_CLOEXEC: {
        if (arg >= (uint64_t)proc::MAX_FDS) return -MOS_EINVAL;
        fs::file_ref(r.f);
        int n = proc::fd_alloc(p, r.f, (int)arg, cmd == MOS_F_DUPFD_CLOEXEC);
        if (n < 0) fs::file_unref(r.f);
        return n;
    }
    case MOS_F_GETFD: {
        sched::MutexGuard g(p->fd_lock);
        return p->fd_cloexec >> fd & 1 ? MOS_FD_CLOEXEC : 0;
    }
    case MOS_F_SETFD: {
        sched::MutexGuard g(p->fd_lock);
        if (arg & MOS_FD_CLOEXEC) p->fd_cloexec |= 1ull << fd;
        else p->fd_cloexec &= ~(1ull << fd);
        return 0;
    }
    case MOS_F_GETFL:
        return r.f->flags & (MOS_O_ACCMODE | MOS_O_NONBLOCK | MOS_O_APPEND);
    case MOS_F_SETFL: {
        constexpr uint32_t CHANGEABLE = MOS_O_NONBLOCK | MOS_O_APPEND;
        r.f->flags = (r.f->flags & ~CHANGEABLE) | ((uint32_t)arg & CHANGEABLE);
        return 0;
    }
    case MOS_F_GETLK: case MOS_F_SETLK: case MOS_F_SETLKW: {
        mos_flock fl;
        if (copy_from_user(&fl, (const void*)arg, sizeof fl)) return -MOS_EFAULT;
        int e = fs::record_lock(r.f, (int)cmd, &fl);
        if (!e && cmd == MOS_F_GETLK && copy_to_user((void*)arg, &fl, sizeof fl)) return -MOS_EFAULT;
        return e;
    }
    }
    return -MOS_EINVAL;
}

static int64_t sys_poll(uint64_t ufds, uint64_t n, uint64_t timeout, uint64_t, uint64_t, uint64_t) {
    int ms = (int)timeout;
    if (n > MOS_POLL_MAX) return -MOS_EINVAL;
    if (n && !user_range_ok(ufds, n * sizeof(mos_pollfd), true)) return -MOS_EFAULT;
    size_t bytes = n * sizeof(mos_pollfd);
    auto* fds = (mos_pollfd*)mm::kmalloc(bytes + n * sizeof(fs::File*) + 1);
    if (!fds) return -MOS_ENOMEM;
    auto** files = (fs::File**)(fds + n);
    if (n && user_memcpy(fds, (const void*)ufds, bytes) < 0) {
        mm::kfree(fds);
        return -MOS_EFAULT;
    }
    proc::Process* p = proc::current();
    for (uint64_t i = 0; i < n; i++) files[i] = fds[i].fd < 0 ? nullptr : proc::fd_get(p, fds[i].fd);
    uint64_t end = ms > 0 ? restart_deadline((uint64_t)ms) : 0;
    int64_t ready;
    for (;;) {
        uint64_t gen = fs::poll_generation(); // read before the scan: later changes end the wait
        ready = 0;
        for (uint64_t i = 0; i < n; i++) {
            uint32_t want = (uint16_t)fds[i].events | MOS_POLLERR | MOS_POLLHUP, got = 0;
            if (files[i]) got = (files[i]->ops->poll ? files[i]->ops->poll(files[i]) : MOS_POLLIN | MOS_POLLOUT) & want;
            else if (fds[i].fd >= 0) got = MOS_POLLNVAL;
            fds[i].revents = (int16_t)got;
            ready += got != 0;
        }
        uint64_t now = kern::uptime_ms();
        if (ready || !ms || (ms > 0 && now >= end)) break;
        if (fs::poll_wait(gen, ms > 0 ? end - now : 0) == 2) {
            ready = -MOS_EINTR;
            break;
        }
    }
    for (uint64_t i = 0; i < n; i++) fs::file_unref(files[i]);
    if (ready >= 0 && n && copy_to_user((void*)ufds, fds, bytes) < 0) ready = -MOS_EFAULT;
    mm::kfree(fds);
    return ready;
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
    memset(tmp, 0, max * sizeof(mos_dirent)); // the bytes after each name reach user space too
    int n = r.f->ops->readdir(r.f, tmp, (int)max);
    int e = n > 0 ? copy_to_user((void*)ubuf, tmp, n * sizeof(mos_dirent)) : 0;
    mm::kfree(tmp);
    return e < 0 ? e : n;
}

static int64_t sys_fsync(uint64_t fd, uint64_t datasync, uint64_t, uint64_t, uint64_t, uint64_t) {
    FileRef r((int)fd);
    if (!r.f) return -MOS_EBADF;
    if (r.f->ops->fsync) return r.f->ops->fsync(r.f, datasync != 0);
    if (r.f->type == MOS_FT_PIPE) return -MOS_EINVAL;   // pipes, sockets, epoll
    return 0;   // devices, /proc, windows: nothing cached
}

static int64_t sys_ftruncate(uint64_t fd, uint64_t len, uint64_t, uint64_t, uint64_t, uint64_t) {
    FileRef r((int)fd);
    if (!r.f) return -MOS_EBADF;
    if ((int64_t)len < 0) return -MOS_EINVAL;
    if ((r.f->flags & MOS_O_ACCMODE) == MOS_O_RDONLY) return -MOS_EINVAL; // POSIX: EBADF or EINVAL
    if (!r.f->ops->truncate) return -MOS_EINVAL; // directories, pipes, sockets, devices
    return r.f->ops->truncate(r.f, len);
}

static int64_t sys_fchmod(uint64_t fd, uint64_t mode, uint64_t, uint64_t, uint64_t, uint64_t) {
    FileRef r((int)fd);
    if (!r.f) return -MOS_EBADF;
    if (!r.f->ops->chmod) return -MOS_EPERM;
    return r.f->ops->chmod(r.f, (uint32_t)mode);
}

static int64_t sys_futime(uint64_t fd, uint64_t utimes, uint64_t, uint64_t, uint64_t, uint64_t) {
    FileRef r((int)fd);
    if (!r.f) return -MOS_EBADF;
    uint64_t t[2];
    if (utimes && copy_from_user(t, (const void*)utimes, sizeof t)) return -MOS_EFAULT;
    if (!r.f->ops->utime) return -MOS_EPERM;
    return r.f->ops->utime(r.f, utimes ? t : nullptr);
}

// pread and pwrite: regular files and devices that seek; pipes, sockets and terminals ESPIPE.
static int pio_check(fs::File* f, bool write, uint64_t off) {
    if (!f) return -MOS_EBADF;
    if (f->type == MOS_FT_DIR) return -MOS_EISDIR;
    uint32_t acc = f->flags & MOS_O_ACCMODE;
    if (write ? (!f->ops->write || acc == MOS_O_RDONLY) : (!f->ops->read || acc == MOS_O_WRONLY)) return -MOS_EBADF;
    if (f->type == MOS_FT_PIPE || !f->ops->seek) return -MOS_ESPIPE;
    if ((int64_t)off < 0) return -MOS_EINVAL;
    return 0;
}

static int64_t sys_pread(uint64_t fd, uint64_t ubuf, uint64_t n, uint64_t off, uint64_t, uint64_t) {
    FileRef r((int)fd);
    if (int e = pio_check(r.f, false, off)) return e;
    if (!user_range_ok(ubuf, n, true)) return -MOS_EFAULT;
    size_t c = n < IO_CHUNK ? n : IO_CHUNK; // like read(): at most one chunk per call
    uint8_t* tmp = (uint8_t*)mm::kmalloc(c ? c : 1);
    if (!tmp) return -MOS_ENOMEM;
    int64_t got = c ? fs::file_pread(r.f, tmp, c, off) : 0;
    if (got > 0 && user_memcpy((void*)ubuf, tmp, got) < 0) got = -MOS_EFAULT;
    mm::kfree(tmp);
    return got;
}

static int64_t sys_pwrite(uint64_t fd, uint64_t ubuf, uint64_t n, uint64_t off, uint64_t, uint64_t) {
    FileRef r((int)fd);
    if (int e = pio_check(r.f, true, off)) return e;
    if (!user_range_ok(ubuf, n, false)) return -MOS_EFAULT;
    uint8_t* tmp = (uint8_t*)mm::kmalloc(n < IO_CHUNK ? (n ? n : 1) : IO_CHUNK);
    if (!tmp) return -MOS_ENOMEM;
    int64_t done = 0;
    while ((uint64_t)done < n) {
        size_t c = n - done < IO_CHUNK ? n - done : IO_CHUNK;
        if (user_memcpy(tmp, (void*)(ubuf + done), c) < 0) {
            if (!done) done = -MOS_EFAULT;
            break;
        }
        int64_t w = fs::file_pwrite(r.f, tmp, c, off + done);
        if (w < 0) { if (!done) done = w; break; }
        done += w;
        if ((size_t)w < c) break;
    }
    mm::kfree(tmp);
    return done;
}

static int64_t sys_sync(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    fs::sync_all();
    return 0;
}

void register_fd_syscalls() {
    register_syscall(SYS_FSYNC, sys_fsync);
    register_syscall(SYS_FTRUNCATE, sys_ftruncate);
    register_syscall(SYS_FCHMOD, sys_fchmod);
    register_syscall(SYS_FUTIME, sys_futime);
    register_syscall(SYS_PREAD, sys_pread);
    register_syscall(SYS_PWRITE, sys_pwrite);
    register_syscall(SYS_SYNC, sys_sync);
    register_syscall(SYS_WRITE, sys_write);
    register_syscall(SYS_READ, sys_read);
    register_syscall(SYS_CLOSE, sys_close);
    register_syscall(SYS_DUP2, sys_dup2);
    register_syscall(SYS_IOCTL, sys_ioctl);
    register_syscall(SYS_FCNTL, sys_fcntl);
    register_syscall(SYS_POLL, sys_poll);
    register_syscall(SYS_FSTAT, sys_fstat);
    register_syscall(SYS_SEEK, sys_seek);
    register_syscall(SYS_READDIR, sys_readdir);
}

} // namespace sys
