// POSIX record locks (fcntl F_GETLK / F_SETLK / F_SETLKW). A lock belongs to a process and a
// file (the file system's inode where there is one, else the open file); closing any descriptor
// of the file, or exiting, drops the process's locks on it. Advisory only: read and write do
// not check them.
#include "fs/flock.h"
#include "sched/sched.h"
#include "proc/process.h"
#include "mm/mm.h"
#include "core/list.h"
#include "mos_common.h"

namespace fs {

namespace {

constexpr uint64_t END = ~0ull;

struct RecLock {
    ListNode link;
    void* dev;
    uint64_t ino;
    int pid, type;                 // MOS_F_RDLCK or MOS_F_WRLCK
    uint64_t start, end;           // inclusive; END: to the end of the file, however long
};
struct LockWait {                  // a process sleeping in F_SETLKW and whose lock it waits for
    ListNode link;
    int pid, blocker;
};

List g_locks, g_waits;             // scheduler lock
sched::WaitQueue g_lock_wq;

void key(File* f, void** dev, uint64_t* ino) {
    if (f->cache_dev) { *dev = f->cache_dev; *ino = f->cache_ino; }
    else { *dev = f; *ino = 0; }
}

RecLock* conflict_locked(void* dev, uint64_t ino, int pid, int type, uint64_t s, uint64_t e) {
    list_for_each(n, g_locks) {
        RecLock* l = container_of(n, RecLock, link);
        if (l->dev != dev || l->ino != ino || l->pid == pid) continue;
        if (l->end < s || l->start > e) continue;
        if (type == MOS_F_WRLCK || l->type == MOS_F_WRLCK) return l;
    }
    return nullptr;
}

// Waiting for `blocker` would close a cycle of waits back to `pid`.
bool deadlock_locked(int pid, int blocker) {
    for (int depth = 0; depth < 64; depth++) {
        if (blocker == pid) return true;
        int next = 0;
        list_for_each(n, g_waits) {
            LockWait* w = container_of(n, LockWait, link);
            if (w->pid == blocker) { next = w->blocker; break; }
        }
        if (!next) return false;
        blocker = next;
    }
    return false;
}

// Locks changed: every waiter looks again. Their blockers are stale until they do, so they
// no longer count as waiting for anyone (a process that just released a lock must not be
// told EDEADLK because of a waiter it has already freed).
void wake_waiters_locked() {
    list_for_each(n, g_waits) container_of(n, LockWait, link)->blocker = 0;
    sched::wake_all_locked(&g_lock_wq);
}

// Sets pid's locks on [s, e] to `type` (MOS_F_UNLCK removes them). Uses at most the two spare
// records (set to null when taken); records it frees go on *freed.
void apply_locked(void* dev, uint64_t ino, int pid, int type, uint64_t s, uint64_t e,
                  RecLock** spare, RecLock** freed) {
    list_for_each(n, g_locks) {
        RecLock* l = container_of(n, RecLock, link);
        if (l->dev != dev || l->ino != ino || l->pid != pid) continue;
        bool overlap = !(l->end < s || l->start > e);
        bool adjacent = (l->end != END && l->end + 1 == s) || (e != END && e + 1 == l->start);
        if (l->type == type && (overlap || adjacent)) {          // merged into the new one
            if (l->start < s) s = l->start;
            if (l->end > e) e = l->end;
        } else if (!overlap) {
            continue;
        } else if (l->start < s && l->end > e) {                 // split around the new range
            RecLock* r = spare[0] ? spare[0] : spare[1];
            if (spare[0]) spare[0] = nullptr; else spare[1] = nullptr;
            *r = *l;
            r->link = ListNode{};
            r->start = e + 1;
            l->end = s - 1;
            g_locks.push_back(&r->link);
            continue;
        } else if (l->start < s) { l->end = s - 1; continue; }
        else if (l->end > e) { l->start = e + 1; continue; }
        g_locks.remove(&l->link);
        l->link.next = (ListNode*)*freed;
        *freed = l;
    }
    if (type != MOS_F_UNLCK) {
        RecLock* r = spare[0] ? spare[0] : spare[1];
        if (spare[0]) spare[0] = nullptr; else spare[1] = nullptr;
        *r = RecLock{};
        r->dev = dev; r->ino = ino; r->pid = pid; r->type = type; r->start = s; r->end = e;
        g_locks.push_back(&r->link);
    }
    wake_waiters_locked();
}

void free_chain(RecLock* l) {
    while (l) {
        RecLock* next = (RecLock*)l->link.next;
        mm::kfree(l);
        l = next;
    }
}

void drop_locked(int pid, void* dev, uint64_t ino, bool all, RecLock** freed) {
    bool any = false;
    list_for_each(n, g_locks) {
        RecLock* l = container_of(n, RecLock, link);
        if (l->pid != pid || (!all && (l->dev != dev || l->ino != ino))) continue;
        g_locks.remove(&l->link);
        l->link.next = (ListNode*)*freed;
        *freed = l;
        any = true;
    }
    if (any) wake_waiters_locked();
}

} // namespace

int record_lock(File* f, int cmd, mos_flock* fl) {
    proc::Process* p = proc::current();
    int pid = p->pid;
    int type = fl->type;
    if (type != MOS_F_RDLCK && type != MOS_F_WRLCK && type != MOS_F_UNLCK) return -MOS_EINVAL;
    int64_t base;
    switch (fl->whence) {
    case 0: base = 0; break;
    case 1: base = (int64_t)f->offset; break;
    case 2: {
        mos_stat st;
        if (!f->ops->stat || f->ops->stat(f, &st) < 0) return -MOS_EINVAL;
        base = (int64_t)st.size;
        break;
    }
    default: return -MOS_EINVAL;
    }
    int64_t start = base + fl->start;
    uint64_t s, e;
    if (fl->len > 0) { s = (uint64_t)start; e = (uint64_t)(start + fl->len - 1); }
    else if (fl->len == 0) { s = (uint64_t)start; e = END; }
    else { s = (uint64_t)(start + fl->len); e = (uint64_t)(start - 1); start += fl->len; }
    if (start < 0) return -MOS_EINVAL;
    void* dev;
    uint64_t ino;
    key(f, &dev, &ino);

    if (cmd == MOS_F_GETLK) {
        if (type == MOS_F_UNLCK) return -MOS_EINVAL;
        uint64_t fl_ = sched::lock();
        RecLock* l = conflict_locked(dev, ino, pid, type, s, e);
        if (l) {
            fl->type = (int16_t)l->type;
            fl->whence = 0;
            fl->start = (int64_t)l->start;
            fl->len = l->end == END ? 0 : (int64_t)(l->end - l->start + 1);
            fl->pid = l->pid;
        } else fl->type = MOS_F_UNLCK;
        sched::unlock(fl_);
        return 0;
    }
    uint32_t acc = f->flags & MOS_O_ACCMODE;
    if ((type == MOS_F_RDLCK && acc == MOS_O_WRONLY) || (type == MOS_F_WRLCK && acc == MOS_O_RDONLY))
        return -MOS_EBADF;
    // a lock takes up to two new records (a split and itself), an unlock up to one
    RecLock* spare[2] = {(RecLock*)mm::kmalloc(sizeof(RecLock)), (RecLock*)mm::kmalloc(sizeof(RecLock))};
    if (!spare[0] || !spare[1]) { mm::kfree(spare[0]); mm::kfree(spare[1]); return -MOS_ENOLCK; }
    RecLock* freed = nullptr;
    int r = 0;
    uint64_t fl_ = sched::lock();
    for (;;) {
        RecLock* l = type == MOS_F_UNLCK ? nullptr : conflict_locked(dev, ino, pid, type, s, e);
        if (!l) { apply_locked(dev, ino, pid, type, s, e, spare, &freed); break; }
        if (cmd == MOS_F_SETLK) { r = -MOS_EAGAIN; break; }
        if (deadlock_locked(pid, l->pid)) { r = -MOS_EDEADLK; break; }
        LockWait w;
        w.pid = pid;
        w.blocker = l->pid;
        g_waits.push_back(&w.link);
        sched::block_locked(&g_lock_wq);
        g_waits.remove(&w.link);
        if (proc::interrupted()) { r = -MOS_EINTR; break; }
    }
    sched::unlock(fl_);
    mm::kfree(spare[0]);
    mm::kfree(spare[1]);
    free_chain(freed);
    return r;
}

void locks_file_closed(int pid, File* f) {
    if (!f || g_locks.empty()) return;
    void* dev;
    uint64_t ino;
    key(f, &dev, &ino);
    RecLock* freed = nullptr;
    uint64_t fl = sched::lock();
    drop_locked(pid, dev, ino, false, &freed);
    sched::unlock(fl);
    free_chain(freed);
}

void locks_process_exit(int pid) {
    if (g_locks.empty()) return;
    RecLock* freed = nullptr;
    uint64_t fl = sched::lock();
    drop_locked(pid, nullptr, 0, true, &freed);
    sched::unlock(fl);
    free_chain(freed);
}

} // namespace fs
