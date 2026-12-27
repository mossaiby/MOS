// Anonymous pipes: 64 KiB ring buffer, blocking reads/writes, EOF and EPIPE semantics.
#include "fs/vfs.h"
#include "fs/file.h"
#include "sched/sched.h"
#include "proc/process.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace fs {

static constexpr size_t PIPE_SIZE = 65536;

struct Pipe {
    uint8_t* buf;
    size_t head, count;
    int readers, writers;
    sched::WaitQueue rq, wq;
    uint32_t seq;        // wake-ups (FileOps::poll_seq)
};

static bool interrupted() { return proc::interrupted(); }

static int64_t p_read(File* f, void* out, size_t n) {
    Pipe* p = (Pipe*)f->priv;
    uint64_t fl = sched::lock();
    while (p->count == 0) {
        if (p->writers == 0) { sched::unlock(fl); return 0; }
        if (f->flags & MOS_O_NONBLOCK) { sched::unlock(fl); return -MOS_EAGAIN; }
        sched::block_locked(&p->rq);
        if (interrupted()) { sched::unlock(fl); return -MOS_EINTR; }
    }
    size_t c = n < p->count ? n : p->count;
    for (size_t i = 0; i < c; i++) ((uint8_t*)out)[i] = p->buf[(p->head + i) % PIPE_SIZE];
    p->head = (p->head + c) % PIPE_SIZE;
    p->count -= c;
    p->seq++;
    sched::wake_all_locked(&p->wq);
    poll_notify_locked();
    sched::unlock(fl);
    return (int64_t)c;
}

static int64_t p_write(File* f, const void* in, size_t n) {
    Pipe* p = (Pipe*)f->priv;
    size_t done = 0;
    uint64_t fl = sched::lock();
    while (done < n) {
        if (p->readers == 0) {
            sched::unlock(fl);
            if (done) return (int64_t)done;
            proc::signal_current(MOS_SIGPIPE);
            return -MOS_EPIPE;
        }
        if (p->count == PIPE_SIZE) {
            if (f->flags & MOS_O_NONBLOCK) break;
            sched::block_locked(&p->wq);
            if (interrupted()) {
                sched::unlock(fl);
                return done ? (int64_t)done : -MOS_EINTR;
            }
            continue;
        }
        size_t space = PIPE_SIZE - p->count;
        size_t c = n - done < space ? n - done : space;
        size_t tail = (p->head + p->count) % PIPE_SIZE;
        for (size_t i = 0; i < c; i++) p->buf[(tail + i) % PIPE_SIZE] = ((const uint8_t*)in)[done + i];
        p->count += c;
        done += c;
        p->seq++;
        sched::wake_all_locked(&p->rq);
        poll_notify_locked();
    }
    sched::unlock(fl);
    return done || !n ? (int64_t)done : -MOS_EAGAIN;
}

static int p_stat(File* f, mos_stat* st) {
    memset(st, 0, sizeof *st);
    st->type = MOS_FT_PIPE;
    st->size = ((Pipe*)f->priv)->count;
    st->mode = 0600;
    return 0;
}

static void p_close(File* f) {
    Pipe* p = (Pipe*)f->priv;
    uint64_t fl = sched::lock();
    if ((f->flags & MOS_O_ACCMODE) == MOS_O_RDONLY) p->readers--;
    else p->writers--;
    p->seq++;
    sched::wake_all_locked(&p->rq);
    sched::wake_all_locked(&p->wq);
    poll_notify_locked();
    bool dead = p->readers == 0 && p->writers == 0;
    sched::unlock(fl);
    if (dead) {
        mm::kfree(p->buf);
        mm::kfree(p);
    }
}

static uint32_t p_poll(File* f) {
    Pipe* p = (Pipe*)f->priv;
    uint32_t r = 0;
    uint64_t fl = sched::lock();
    if ((f->flags & MOS_O_ACCMODE) == MOS_O_RDONLY) {
        if (p->count) r |= MOS_POLLIN;
        if (!p->writers) r |= MOS_POLLHUP;
    } else {
        if (p->count < PIPE_SIZE) r |= MOS_POLLOUT;
        if (!p->readers) r |= MOS_POLLERR;
    }
    sched::unlock(fl);
    return r;
}

static uint32_t p_seq(File* f) { return __atomic_load_n(&((Pipe*)f->priv)->seq, __ATOMIC_ACQUIRE); }

static const FileOps g_pipe = {p_read,  p_write, nullptr, nullptr, p_stat, nullptr, p_close, p_poll,
                               nullptr, nullptr, nullptr, p_seq};

int pipe_create(File** r, File** w) {
    Pipe* p = (Pipe*)mm::kcalloc(1, sizeof(Pipe));
    if (!p) return -MOS_ENOMEM;
    p->buf = (uint8_t*)mm::kmalloc(PIPE_SIZE);
    if (!p->buf) { mm::kfree(p); return -MOS_ENOMEM; }
    p->readers = p->writers = 1;
    *r = file_new(&g_pipe, p, MOS_O_RDONLY, MOS_FT_PIPE);
    *w = file_new(&g_pipe, p, MOS_O_WRONLY, MOS_FT_PIPE);
    return 0;
}

} // namespace fs
