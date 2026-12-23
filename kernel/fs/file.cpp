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

void file_ref(File* f) { __atomic_add_fetch(&f->refs, 1, __ATOMIC_ACQ_REL); }

void file_unref(File* f) {
    if (!f) return;
    if (__atomic_sub_fetch(&f->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        if (f->ops->close) f->ops->close(f);
        mm::kfree(f);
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
