// epoll: an interest list of descriptors, waited on together.
//
// Readiness comes from each file's poll() method, rescanned whenever poll_notify() reports a
// change (the same mechanism as poll(2)). Level-triggered by default; EPOLLONESHOT disables an
// entry after it fires until EPOLL_CTL_MOD re-arms it. EPOLLET reports an entry once per
// wake-up of its object, as Linux does: pipes, terminals and sockets count their wake-ups
// (FileOps::poll_seq), so new data is reported again even while the descriptor stays readable;
// for other files a condition is reported when it was absent at the previous scan.
// An entry is dropped when its descriptor no longer refers to the file it was added with
// (the descriptor was closed or replaced). An epoll descriptor cannot be watched by an epoll.
#include "fs/file.h"
#include "proc/process.h"
#include "syscall/syscall.h"
#include "syscall/uaccess.h"
#include "sched/sync.h"
#include "core/time.h"
#include "core/new.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace fs {

using sys::copy_from_user;
using sys::copy_to_user;

static constexpr int EP_MAX_ENTRIES = 1024;
static constexpr int EP_MAX_EVENTS = 256; // per wait

struct EpEntry {
    int fd;
    File* file;       // holds a reference
    uint32_t events;  // requested, including EPOLLET / EPOLLONESHOT
    uint64_t data;
    uint32_t last;    // ready bits at the previous scan (EPOLLET without poll_seq)
    uint32_t seq;     // the object's wake-up count at the previous scan (EPOLLET)
    bool fresh;       // not scanned since it was added or modified
    bool disarmed;    // a one-shot entry that fired
};

struct Epoll {
    sched::Mutex lock;
    EpEntry* e;
    int n, cap;
};

static const uint32_t ALWAYS = MOS_EPOLLERR | MOS_EPOLLHUP;

static uint32_t file_ready(File* f) { return f->ops->poll ? f->ops->poll(f) : MOS_POLLIN | MOS_POLLOUT; }

// What an entry reports now; `look` records the scan (an edge-triggered entry then stays quiet
// until its object wakes again). The wake-up count is read first: a wake-up during the scan
// is then reported once more rather than missed.
static uint32_t entry_report(EpEntry& x, bool look) {
    bool et = x.events & MOS_EPOLLET;
    bool counted = et && x.file->ops->poll_seq;
    uint32_t seq = counted ? x.file->ops->poll_seq(x.file) : 0;
    uint32_t now = file_ready(x.file) & (x.events | ALWAYS);
    uint32_t rep = now;
    if (counted) {
        if (!x.fresh && seq == x.seq) rep = 0;
    } else if (et) {
        rep &= ~x.last;
    }
    if (look) x.last = now, x.seq = seq, x.fresh = false;
    return rep;
}

static void drop(Epoll* ep, int i) {
    file_unref(ep->e[i].file);
    ep->e[i] = ep->e[--ep->n];
}

// Remove entries whose descriptor was closed or now names another file (ep->lock held).
static void prune(Epoll* ep) {
    proc::Process* p = proc::current();
    for (int i = 0; i < ep->n;) {
        File* now = proc::fd_get(p, ep->e[i].fd);
        bool same = now == ep->e[i].file;
        if (now) file_unref(now);
        if (same) i++;
        else drop(ep, i);
    }
}

static int64_t ep_read(File*, void*, size_t) { return -MOS_EINVAL; }

static int ep_stat(File*, mos_stat* st) {
    memset(st, 0, sizeof *st);
    st->type = MOS_FT_PIPE;
    st->mode = 0600;
    return 0;
}

static void ep_close(File* f) {
    Epoll* ep = (Epoll*)f->priv;
    for (int i = 0; i < ep->n; i++) file_unref(ep->e[i].file);
    mm::kfree(ep->e);
    ep->~Epoll();
    mm::kfree(ep);
}

static uint32_t ep_poll(File* f) {
    Epoll* ep = (Epoll*)f->priv;
    sched::MutexGuard g(ep->lock);
    for (int i = 0; i < ep->n; i++) {
        EpEntry& x = ep->e[i];
        if (x.disarmed) continue;
        if (entry_report(x, false)) return MOS_POLLIN;
    }
    return 0;
}

static const FileOps g_epoll_ops = {ep_read, nullptr, nullptr, nullptr, ep_stat, nullptr, ep_close, ep_poll};

struct EpRef {
    File* f = nullptr;
    Epoll* ep = nullptr;
    explicit EpRef(int fd) {
        f = proc::fd_get(proc::current(), fd);
        if (f && f->ops != &g_epoll_ops) { file_unref(f); f = nullptr; }
        if (f) ep = (Epoll*)f->priv;
    }
    ~EpRef() { if (f) file_unref(f); }
};

static int64_t sys_epoll_create(uint64_t flags, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    if (flags & ~(uint64_t)MOS_O_CLOEXEC) return -MOS_EINVAL;
    void* mem = mm::kcalloc(1, sizeof(Epoll));
    if (!mem) return -MOS_ENOMEM;
    Epoll* ep = new (mem) Epoll();
    File* f = file_new(&g_epoll_ops, ep, MOS_O_RDONLY, MOS_FT_PIPE);
    if (!f) {
        ep->~Epoll();
        mm::kfree(ep);
        return -MOS_ENOMEM;
    }
    int fd = proc::fd_alloc(proc::current(), f, 0, flags & MOS_O_CLOEXEC);
    if (fd < 0) file_unref(f);
    return fd;
}

static int64_t sys_epoll_ctl(uint64_t epfd, uint64_t op, uint64_t fd, uint64_t uev, uint64_t, uint64_t) {
    EpRef r((int)epfd);
    if (!r.f) {
        File* any = proc::fd_get(proc::current(), (int)epfd);
        if (!any) return -MOS_EBADF;
        file_unref(any);
        return -MOS_EINVAL;
    }
    mos_epoll_event ev;
    memset(&ev, 0, sizeof ev);
    if (op != MOS_EPOLL_CTL_DEL && copy_from_user(&ev, (void*)uev, sizeof ev) < 0) return -MOS_EFAULT;
    File* target = proc::fd_get(proc::current(), (int)fd);
    if (!target) return -MOS_EBADF;
    if (target->ops == &g_epoll_ops) { // includes epfd itself
        file_unref(target);
        return -MOS_EINVAL;
    }
    sched::MutexGuard g(r.ep->lock);
    prune(r.ep);
    int at = -1;
    for (int i = 0; i < r.ep->n; i++)
        if (r.ep->e[i].fd == (int)fd) at = i;
    int64_t res = 0;
    switch (op) {
    case MOS_EPOLL_CTL_ADD:
        if (at >= 0) { res = -MOS_EEXIST; break; }
        if (r.ep->n == r.ep->cap) {
            if (r.ep->cap >= EP_MAX_ENTRIES) { res = -MOS_ENOSPC; break; }
            int nc = r.ep->cap ? r.ep->cap * 2 : 8;
            EpEntry* ne = (EpEntry*)mm::kmalloc(sizeof(EpEntry) * (size_t)nc);
            if (!ne) { res = -MOS_ENOMEM; break; }
            if (r.ep->n) memcpy(ne, r.ep->e, sizeof(EpEntry) * (size_t)r.ep->n);
            mm::kfree(r.ep->e);
            r.ep->e = ne;
            r.ep->cap = nc;
        }
        r.ep->e[r.ep->n++] = EpEntry{(int)fd, target, ev.events, ev.data, 0, 0, true, false};
        target = nullptr; // the entry keeps the reference
        poll_notify();    // a waiter on this epoll should rescan
        break;
    case MOS_EPOLL_CTL_MOD:
        if (at < 0) { res = -MOS_ENOENT; break; }
        r.ep->e[at].events = ev.events;
        r.ep->e[at].data = ev.data;
        r.ep->e[at].last = 0;
        r.ep->e[at].fresh = true;
        r.ep->e[at].disarmed = false;
        poll_notify();
        break;
    case MOS_EPOLL_CTL_DEL:
        if (at < 0) { res = -MOS_ENOENT; break; }
        drop(r.ep, at);
        break;
    default:
        res = -MOS_EINVAL;
    }
    if (target) file_unref(target);
    return res;
}

static int64_t sys_epoll_wait(uint64_t epfd, uint64_t uev, uint64_t max, uint64_t timeout, uint64_t, uint64_t) {
    int ms = (int)timeout;
    if ((int)max <= 0) return -MOS_EINVAL;
    if (max > EP_MAX_EVENTS) max = EP_MAX_EVENTS;
    if (!sys::user_range_ok(uev, max * sizeof(mos_epoll_event), true)) return -MOS_EFAULT;
    EpRef r((int)epfd);
    if (!r.f) return -MOS_EINVAL;
    mos_epoll_event* out = (mos_epoll_event*)mm::kmalloc(max * sizeof(mos_epoll_event));
    if (!out) return -MOS_ENOMEM;
    uint64_t end = ms > 0 ? sys::restart_deadline((uint64_t)ms) : 0;
    int64_t got;
    for (;;) {
        uint64_t gen = poll_generation();
        got = 0;
        {
            sched::MutexGuard g(r.ep->lock);
            prune(r.ep);
            for (int i = 0; i < r.ep->n; i++) {
                EpEntry& x = r.ep->e[i];
                if (x.disarmed) continue;
                uint32_t rep = entry_report(x, (uint64_t)got < max); // remember only what was looked at
                if (!rep || (uint64_t)got >= max) continue;
                out[got].events = rep;
                out[got].data = x.data;
                got++;
                if (x.events & MOS_EPOLLONESHOT) x.disarmed = true;
            }
        }
        uint64_t t = kern::uptime_ms();
        if (got || !ms || (ms > 0 && t >= end)) break;
        if (poll_wait(gen, ms > 0 ? end - t : 0) == 2) {
            got = -MOS_EINTR;
            break;
        }
    }
    if (got > 0 && copy_to_user((void*)uev, out, (size_t)got * sizeof(mos_epoll_event)) < 0) got = -MOS_EFAULT;
    mm::kfree(out);
    return got;
}

} // namespace fs

namespace sys {
void register_epoll_syscalls() {
    register_syscall(SYS_EPOLL_CREATE, fs::sys_epoll_create);
    register_syscall(SYS_EPOLL_CTL, fs::sys_epoll_ctl);
    register_syscall(SYS_EPOLL_WAIT, fs::sys_epoll_wait);
}
} // namespace sys
