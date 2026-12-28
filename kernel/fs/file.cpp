#include "fs/file.h"
#include "mm/mm.h"
#include "sched/sched.h"
#include "proc/process.h"

namespace fs {

File* file_new(const FileOps* ops, void* priv, uint32_t flags, uint32_t type) {
    File* f = (File*)mm::kcalloc(1, sizeof(File));
    if (!f) return nullptr;
    f->refs = 1;
    f->ops = ops;
    f->priv = priv;
    f->flags = flags;
    f->type = type;
    return f;
}

static sched::Mutex g_pio_lock;

// A regular file's read and write work on the open file's offset under the volume lock, so a
// copy of the open file with its own offset reads and writes at any position without the
// original's offset moving (and without a lock of its own).
static int64_t copy_pio(File* f, void* rbuf, const void* wbuf, size_t n, uint64_t off) {
    File c = *f;
    c.offset = off;
    c.flags &= ~MOS_O_APPEND;
    size_t done = 0;
    int64_t r = 0;
    while (done < n) {
        r = rbuf ? f->ops->read(&c, (uint8_t*)rbuf + done, n - done)
                 : f->ops->write(&c, (const uint8_t*)wbuf + done, n - done);
        if (r <= 0) break;
        done += (size_t)r;
    }
    return done ? (int64_t)done : r;
}

int64_t file_pread(File* f, void* buf, size_t n, uint64_t off) {
    if (!f->ops->read) return -MOS_EINVAL;
    if (f->type == MOS_FT_FILE) return copy_pio(f, buf, nullptr, n, off);
    sched::MutexGuard g(g_pio_lock);
    uint64_t saved = f->offset;
    f->offset = off;
    size_t done = 0;
    int64_t r = 0;
    while (done < n) {
        r = f->ops->read(f, (uint8_t*)buf + done, n - done);
        if (r <= 0) break;
        done += (size_t)r;
    }
    f->offset = saved;
    return done ? (int64_t)done : r;
}

int64_t file_pwrite(File* f, const void* buf, size_t n, uint64_t off) {
    if (!f->ops->write) return -MOS_EINVAL;
    if (f->type == MOS_FT_FILE) return copy_pio(f, nullptr, buf, n, off);
    sched::MutexGuard g(g_pio_lock);
    uint64_t saved = f->offset;
    uint32_t flags = f->flags;
    f->offset = off;
    f->flags &= ~MOS_O_APPEND;
    size_t done = 0;
    int64_t r = 0;
    while (done < n) {
        r = f->ops->write(f, (const uint8_t*)buf + done, n - done);
        if (r <= 0) break;
        done += (size_t)r;
    }
    f->offset = saved;
    f->flags = flags;
    return done ? (int64_t)done : r;
}

void file_ref(File* f) { __atomic_add_fetch(&f->refs, 1, __ATOMIC_ACQ_REL); }

void file_unref(File* f) {
    if (!f) return;
    if (__atomic_sub_fetch(&f->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        if (f->ops->close) f->ops->close(f);
        mm::kfree(f);
    } else if (f->ops->unref) {
        f->ops->unref(f);
    }
}

static sched::WaitQueue g_poll_wq;
static uint64_t g_poll_gen;

void poll_notify_locked() {
    g_poll_gen++;
    sched::wake_all_locked(&g_poll_wq);
}

void poll_notify() {
    uint64_t f = sched::lock();
    poll_notify_locked();
    sched::unlock(f);
}

uint64_t poll_generation() { return __atomic_load_n(&g_poll_gen, __ATOMIC_ACQUIRE); }

int poll_wait(uint64_t gen, uint64_t timeout_ms) {
    int why = 0;
    uint64_t f = sched::lock();
    if (g_poll_gen == gen && !proc::interrupted()) why = sched::block_locked(&g_poll_wq, timeout_ms);
    if (proc::interrupted()) why = 2;
    sched::unlock(f);
    return why;
}

} // namespace fs
