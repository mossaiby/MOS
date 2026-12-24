// Unix domain sockets (AF_UNIX): local stream and datagram sockets, socketpair.
//
// Names live in a kernel registry, not in the file system: bind() does not create a file,
// and a name is released when its socket closes (no unlink needed). Path names are made
// absolute against the caller's working directory; abstract names (sun_path[0] == 0) are
// compared byte for byte. Each connected stream endpoint owns a 64 KiB receive ring; a
// datagram socket queues up to 64 messages. All state is guarded by g_ulock.
#include "net/unix.h"
#include "fs/file.h"
#include "fs/vfs.h"
#include "proc/process.h"
#include "syscall/syscall.h"
#include "syscall/uaccess.h"
#include "sched/sync.h"
#include "core/list.h"
#include "core/new.h"
#include "mm/mm.h"
#include "mos_common.h"
#include <mos/net.h>

namespace net {

using sys::copy_from_user;
using sys::copy_to_user;

static constexpr size_t RING = 65536;
static constexpr int DGRAM_MAX_QUEUE = 64;
static constexpr size_t DGRAM_MAX = 65536;
static constexpr int NAME_MAX_LEN = 108;

enum { U_NONE, U_LISTEN, U_CONNECTED };

struct UName {
    uint8_t len;                 // bytes in name (0 = unnamed)
    char name[NAME_MAX_LEN];     // abstract names start with a zero byte
};

struct UDgram {
    ListNode link;
    UName from;
    size_t len;
    uint8_t data[];
};

struct USock {
    int type;
    int state;
    UName name;                  // bound name
    ListNode bound_link;         // in g_bound while named
    ListNode all_link;           // in g_all
    USock* peer;                 // connected peer (stream) or default destination (dgram)
    bool peer_gone;              // the peer closed: EPIPE for writers, POLLHUP
    bool eof;                    // the peer closed or shut down writing: reads return 0
    bool shut_rd, shut_wr;
    uint8_t* buf;                // stream receive ring
    size_t head, count;
    List dq;                     // datagram receive queue
    int dq_n;
    List pending;                // listener: connected endpoints not yet accepted
    int npending, backlog;
    USock* listener;             // set while queued on a listener
    ListNode pend_link;
    sched::CondVar rcv;          // readers and acceptors
    sched::CondVar wcv;          // writers and connectors waiting for room
};

static sched::Mutex g_ulock;
static List g_bound;
static List g_all;
static sched::CondVar g_dgram_room; // a datagram queue somewhere got shorter

static bool interrupted() { return proc::interrupted(); }

static USock* usock_new(int type) {
    void* mem = mm::kcalloc(1, sizeof(USock));
    if (!mem) return nullptr;
    USock* s = new (mem) USock();
    s->type = type;
    s->dq.init();
    s->pending.init();
    g_all.push_back(&s->all_link);
    return s;
}

static USock* find_bound(const UName& n) {
    list_for_each(it, g_bound) {
        USock* s = container_of(it, USock, bound_link);
        if (s->name.len == n.len && memcmp(s->name.name, n.name, n.len) == 0) return s;
    }
    return nullptr;
}

// Read a sockaddr_un of `len` bytes (0: unknown, take up to the terminating zero).
static int read_uaddr(uint64_t uaddr, uint64_t len, UName* out) {
    mos_sockaddr_un a;
    memset(&a, 0, sizeof a);
    if (len == 0 || len > sizeof a) len = sizeof a;
    if (len < 2) return -MOS_EINVAL;
    if (copy_from_user(&a, (void*)uaddr, len) < 0) return -MOS_EFAULT;
    if (a.sun_family != MOS_AF_UNIX) return -MOS_EINVAL;
    size_t plen = len - 2;
    memset(out, 0, sizeof *out);
    if (plen == 0) return -MOS_EINVAL;
    if (a.sun_path[0] == 0) { // abstract: length-delimited
        if (plen < 2) return -MOS_EINVAL;
        memcpy(out->name, a.sun_path, plen);
        out->len = (uint8_t)plen;
        return 0;
    }
    char path[NAME_MAX_LEN + 1];
    size_t l = 0;
    while (l < plen && a.sun_path[l]) { path[l] = a.sun_path[l]; l++; }
    path[l] = 0;
    char abs[256];
    char cwd[256];
    strlcpy(cwd, proc::current()->cwd, sizeof cwd);
    if (fs::path_resolve(cwd, path, abs, sizeof abs) < 0) return -MOS_ENAMETOOLONG;
    size_t al = strlen(abs);
    if (al >= NAME_MAX_LEN) return -MOS_ENAMETOOLONG;
    memcpy(out->name, abs, al);
    out->len = (uint8_t)al;
    return 0;
}

// Write `n` as a sockaddr_un. ulen: user socklen_t* (in: capacity, out: full length) or 0 (16 bytes).
static int write_uaddr(uint64_t uaddr, uint64_t ulen, const UName& n) {
    if (!uaddr) return 0;
    mos_sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = MOS_AF_UNIX;
    memcpy(a.sun_path, n.name, n.len);
    uint32_t full = 2 + n.len + (n.len && n.name[0] ? 1 : 0);
    uint32_t cap = 16;
    if (ulen && copy_from_user(&cap, (void*)ulen, sizeof cap) < 0) return -MOS_EFAULT;
    if (cap > full) cap = full;
    if (copy_to_user((void*)uaddr, &a, cap) < 0) return -MOS_EFAULT;
    if (ulen && copy_to_user((void*)ulen, &full, sizeof full) < 0) return -MOS_EFAULT;
    return 0;
}

// Tear an endpoint down (g_ulock held). Frees it.
static void usock_destroy(USock* s) {
    if (s->bound_link.linked()) g_bound.remove(&s->bound_link);
    g_all.remove(&s->all_link);
    if (s->listener) {
        s->listener->pending.remove(&s->pend_link);
        s->listener->npending--;
        s->listener = nullptr;
    }
    // Endpoints queued on a listener die with it; their clients see the connection reset.
    while (ListNode* n = s->pending.pop_front()) {
        USock* c = container_of(n, USock, pend_link);
        c->listener = nullptr;
        usock_destroy(c);
    }
    // Anyone pointing at s loses its peer.
    list_for_each(it, g_all) {
        USock* o = container_of(it, USock, all_link);
        if (o->peer == s) {
            o->peer = nullptr;
            o->peer_gone = true;
            o->eof = true;
            o->rcv.broadcast();
            o->wcv.broadcast();
        }
    }
    while (ListNode* n = s->dq.pop_front()) mm::kfree(container_of(n, UDgram, link));
    if (s->buf) mm::kfree(s->buf);
    s->~USock();
    mm::kfree(s);
    g_dgram_room.broadcast();
    fs::poll_notify();
}

// ---------------------------------------------------------------- stream data
static int64_t stream_send(USock* s, const uint8_t* data, size_t n, bool nb, bool nosignal) {
    size_t done = 0;
    while (done < n) {
        USock* p = s->peer;
        if (s->shut_wr || !p || p->shut_rd) {
            if (done) break;
            if (!p && !s->peer_gone && !s->shut_wr) return -MOS_ENOTCONN;
            if (!nosignal) proc::signal_current(MOS_SIGPIPE);
            return -MOS_EPIPE;
        }
        size_t space = RING - p->count;
        if (space == 0) {
            if (nb) break;
            s->wcv.wait(g_ulock);
            if (interrupted()) return done ? (int64_t)done : -MOS_EINTR;
            continue;
        }
        size_t c = n - done < space ? n - done : space;
        size_t tail = (p->head + p->count) % RING;
        size_t first = RING - tail < c ? RING - tail : c;
        memcpy(p->buf + tail, data + done, first);
        memcpy(p->buf, data + done + first, c - first);
        p->count += c;
        done += c;
        p->rcv.broadcast();
        fs::poll_notify();
    }
    return done || !n ? (int64_t)done : -MOS_EAGAIN;
}

static int64_t stream_recv(USock* s, uint8_t* out, size_t n, bool nb, bool peek) {
    if (s->state != U_CONNECTED) return -MOS_ENOTCONN;
    while (s->count == 0) {
        if (s->eof || s->shut_rd || !n) return 0;
        if (nb) return -MOS_EAGAIN;
        s->rcv.wait(g_ulock);
        if (interrupted()) return -MOS_EINTR;
    }
    size_t c = n < s->count ? n : s->count;
    size_t first = RING - s->head < c ? RING - s->head : c;
    memcpy(out, s->buf + s->head, first);
    memcpy(out + first, s->buf, c - first);
    if (!peek) {
        s->head = (s->head + c) % RING;
        s->count -= c;
        if (s->peer) s->peer->wcv.broadcast();
        fs::poll_notify();
    }
    return (int64_t)c;
}

// ---------------------------------------------------------------- datagrams
static int64_t dgram_send(USock* s, const uint8_t* data, size_t n, bool nb, const UName* dest) {
    if (n > DGRAM_MAX) return -MOS_EMSGSIZE;
    if (s->shut_wr) return -MOS_EPIPE;
    for (;;) {
        USock* t;
        if (dest) {
            t = find_bound(*dest);
            if (!t) return -MOS_ECONNREFUSED;
            if (t->type != MOS_SOCK_DGRAM) return -MOS_EPROTOTYPE;
        } else {
            t = s->peer;
            if (!t) return s->peer_gone ? -MOS_ECONNREFUSED : -MOS_ENOTCONN;
        }
        if (t->peer && t->peer != s) return -MOS_EPERM; // connected to someone else
        if (t->shut_rd) return -MOS_EPIPE;
        if (t->dq_n < DGRAM_MAX_QUEUE) {
            UDgram* d = (UDgram*)mm::kmalloc(sizeof(UDgram) + (n ? n : 1));
            if (!d) return -MOS_ENOMEM;
            d->from = s->name;
            d->len = n;
            memcpy(d->data, data, n);
            t->dq.push_back(&d->link);
            t->dq_n++;
            t->rcv.broadcast();
            fs::poll_notify();
            return (int64_t)n;
        }
        if (nb) return -MOS_EAGAIN;
        g_dgram_room.wait(g_ulock); // t may be gone afterwards: look it up again
        if (interrupted()) return -MOS_EINTR;
    }
}

static int64_t dgram_recv(USock* s, uint8_t* out, size_t n, bool nb, bool peek, UName* from) {
    while (s->dq.empty()) {
        if (s->shut_rd) return 0;
        if (nb) return -MOS_EAGAIN;
        s->rcv.wait(g_ulock);
        if (interrupted()) return -MOS_EINTR;
    }
    UDgram* d = container_of(s->dq.front(), UDgram, link);
    size_t c = n < d->len ? n : d->len; // the rest of a long datagram is discarded
    memcpy(out, d->data, c);
    if (from) *from = d->from;
    if (!peek) {
        s->dq.remove(&d->link);
        s->dq_n--;
        mm::kfree(d);
        g_dgram_room.broadcast();
        fs::poll_notify();
    }
    return (int64_t)c;
}

// ---------------------------------------------------------------- file operations
static USock* us_of(fs::File* f) { return (USock*)f->priv; }

static int64_t u_read(fs::File* f, void* buf, size_t n) {
    USock* s = us_of(f);
    sched::MutexGuard g(g_ulock);
    bool nb = f->flags & MOS_O_NONBLOCK;
    if (s->type == MOS_SOCK_STREAM) return stream_recv(s, (uint8_t*)buf, n, nb, false);
    return dgram_recv(s, (uint8_t*)buf, n, nb, false, nullptr);
}

static int64_t u_write(fs::File* f, const void* buf, size_t n) {
    USock* s = us_of(f);
    sched::MutexGuard g(g_ulock);
    bool nb = f->flags & MOS_O_NONBLOCK;
    if (s->type == MOS_SOCK_STREAM) return stream_send(s, (const uint8_t*)buf, n, nb, false);
    return dgram_send(s, (const uint8_t*)buf, n, nb, nullptr);
}

static int u_stat(fs::File* f, mos_stat* st) {
    memset(st, 0, sizeof *st);
    st->type = MOS_FT_PIPE;
    st->mode = 0600;
    st->size = us_of(f)->count;
    return 0;
}

static void u_close(fs::File* f) {
    sched::MutexGuard g(g_ulock);
    usock_destroy(us_of(f));
}

static uint32_t u_poll(fs::File* f) {
    USock* s = us_of(f);
    sched::MutexGuard g(g_ulock);
    uint32_t r = 0;
    if (s->type == MOS_SOCK_DGRAM) {
        if (!s->dq.empty() || s->shut_rd) r |= MOS_POLLIN;
        if (!s->peer || s->peer->dq_n < DGRAM_MAX_QUEUE) r |= MOS_POLLOUT;
        return r;
    }
    if (s->state == U_LISTEN) return s->pending.empty() ? 0 : MOS_POLLIN;
    if (s->state != U_CONNECTED) return MOS_POLLOUT | MOS_POLLHUP;
    if (s->count || s->eof || s->shut_rd) r |= MOS_POLLIN;
    if (s->peer_gone) r |= MOS_POLLHUP;
    if (s->peer && !s->shut_wr && s->peer->count < RING) r |= MOS_POLLOUT;
    return r;
}

static const fs::FileOps g_unix_ops = {u_read, u_write, nullptr, nullptr, u_stat, nullptr, u_close, u_poll};

bool unix_is(fs::File* f) { return f && f->ops == &g_unix_ops; }

static int install(USock* s, uint64_t flags) {
    fs::File* f = fs::file_new(&g_unix_ops, s, MOS_O_RDWR | (flags & MOS_SOCK_NONBLOCK ? MOS_O_NONBLOCK : 0),
                               MOS_FT_PIPE);
    if (!f) {
        sched::MutexGuard g(g_ulock);
        usock_destroy(s);
        return -MOS_ENOMEM;
    }
    int fd = proc::fd_alloc(proc::current(), f, 0, flags & MOS_SOCK_CLOEXEC);
    if (fd < 0) fs::file_unref(f); // closes s
    return fd;
}

static bool give_ring(USock* s) {
    if (!s->buf) s->buf = (uint8_t*)mm::kmalloc(RING);
    return s->buf != nullptr;
}

// ---------------------------------------------------------------- system call bodies
int64_t unix_socket(uint64_t type) {
    int t = (int)(type & 0xFF);
    if (t != MOS_SOCK_STREAM && t != MOS_SOCK_DGRAM) return -MOS_EINVAL;
    USock* s;
    {
        sched::MutexGuard g(g_ulock);
        s = usock_new(t);
    }
    if (!s) return -MOS_ENOMEM;
    return install(s, type);
}

int64_t unix_socketpair(uint64_t type, uint64_t usv) {
    int t = (int)(type & 0xFF);
    if (t != MOS_SOCK_STREAM && t != MOS_SOCK_DGRAM) return -MOS_EINVAL;
    if (!sys::user_range_ok(usv, 2 * sizeof(int), true)) return -MOS_EFAULT;
    USock *a, *b;
    {
        sched::MutexGuard g(g_ulock);
        a = usock_new(t);
        b = usock_new(t);
        if (!a || !b || (t == MOS_SOCK_STREAM && (!give_ring(a) || !give_ring(b)))) {
            if (a) usock_destroy(a);
            if (b) usock_destroy(b);
            return -MOS_ENOMEM;
        }
        a->peer = b;
        b->peer = a;
        a->state = b->state = U_CONNECTED;
    }
    int fa = install(a, type);
    if (fa < 0) {
        sched::MutexGuard g(g_ulock);
        usock_destroy(b);
        return fa;
    }
    int fb = install(b, type);
    if (fb < 0) {
        proc::fd_close(proc::current(), fa);
        return fb;
    }
    int sv[2] = {fa, fb};
    if (copy_to_user((void*)usv, sv, sizeof sv) < 0) {
        proc::fd_close(proc::current(), fa);
        proc::fd_close(proc::current(), fb);
        return -MOS_EFAULT;
    }
    return 0;
}

int64_t unix_bind(fs::File* f, uint64_t uaddr, uint64_t len) {
    UName n;
    int e = read_uaddr(uaddr, len, &n);
    if (e) return e;
    USock* s = us_of(f);
    sched::MutexGuard g(g_ulock);
    if (s->name.len || s->state != U_NONE) return -MOS_EINVAL;
    if (find_bound(n)) return -MOS_EADDRINUSE;
    s->name = n;
    g_bound.push_back(&s->bound_link);
    return 0;
}

int64_t unix_listen(fs::File* f, uint64_t backlog) {
    USock* s = us_of(f);
    sched::MutexGuard g(g_ulock);
    if (s->type != MOS_SOCK_STREAM) return -MOS_EOPNOTSUPP;
    if (!s->name.len || s->state == U_CONNECTED) return -MOS_EINVAL;
    s->backlog = backlog < 1 ? 1 : backlog > 128 ? 128 : (int)backlog;
    s->state = U_LISTEN;
    return 0;
}

int64_t unix_connect(fs::File* f, uint64_t uaddr, uint64_t len) {
    UName n;
    int e = read_uaddr(uaddr, len, &n);
    if (e) return e;
    USock* s = us_of(f);
    bool nb = f->flags & MOS_O_NONBLOCK;
    sched::MutexGuard g(g_ulock);
    if (s->type == MOS_SOCK_DGRAM) {
        USock* t = find_bound(n);
        if (!t) return -MOS_ECONNREFUSED;
        if (t->type != MOS_SOCK_DGRAM) return -MOS_EPROTOTYPE;
        s->peer = t;
        s->peer_gone = false;
        return 0;
    }
    if (s->state == U_CONNECTED) return -MOS_EISCONN;
    if (s->state == U_LISTEN) return -MOS_EINVAL;
    for (;;) {
        USock* l = find_bound(n);
        if (!l || l->state != U_LISTEN) return -MOS_ECONNREFUSED;
        if (l->type != MOS_SOCK_STREAM) return -MOS_EPROTOTYPE;
        if (l->npending < l->backlog) {
            USock* c = usock_new(MOS_SOCK_STREAM);
            if (!c || !give_ring(c) || !give_ring(s)) {
                if (c) usock_destroy(c);
                return -MOS_ENOMEM;
            }
            c->state = s->state = U_CONNECTED;
            c->peer = s;
            s->peer = c;
            s->peer_gone = s->eof = false;
            c->name = l->name; // the accepted end reports the listener's name
            c->listener = l;
            l->pending.push_back(&c->pend_link);
            l->npending++;
            l->rcv.broadcast();
            fs::poll_notify();
            return 0;
        }
        if (nb) return -MOS_EAGAIN;
        l->wcv.wait(g_ulock); // l may close meanwhile: look it up again
        if (interrupted()) return -MOS_EINTR;
    }
}

int64_t unix_accept(fs::File* f, uint64_t uaddr, uint64_t ulen, uint64_t flags) {
    USock* l = us_of(f);
    USock* c;
    UName peer;
    {
        sched::MutexGuard g(g_ulock);
        if (l->state != U_LISTEN) return -MOS_EINVAL;
        while (l->pending.empty()) {
            if (f->flags & MOS_O_NONBLOCK) return -MOS_EAGAIN;
            l->rcv.wait(g_ulock);
            if (interrupted()) return -MOS_EINTR;
        }
        c = container_of(l->pending.pop_front(), USock, pend_link);
        l->npending--;
        c->listener = nullptr;
        l->wcv.broadcast();
        memset(&peer, 0, sizeof peer);
        if (c->peer) peer = c->peer->name;
    }
    int fd = install(c, flags);
    if (fd < 0) return fd;
    write_uaddr(uaddr, ulen, peer);
    return fd;
}

int64_t unix_sendto(fs::File* f, const uint8_t* data, size_t n, uint64_t flags, uint64_t uaddr, uint64_t alen) {
    USock* s = us_of(f);
    bool nb = (f->flags & MOS_O_NONBLOCK) || (flags & MOS_MSG_DONTWAIT);
    UName dest;
    if (uaddr && s->type == MOS_SOCK_DGRAM) {
        int e = read_uaddr(uaddr, alen, &dest);
        if (e) return e;
    }
    sched::MutexGuard g(g_ulock);
    if (s->type == MOS_SOCK_STREAM) return stream_send(s, data, n, nb, flags & MOS_MSG_NOSIGNAL);
    return dgram_send(s, data, n, nb, uaddr ? &dest : nullptr);
}

int64_t unix_recvfrom(fs::File* f, uint8_t* out, size_t n, uint64_t flags, uint64_t uaddr, uint64_t ulen) {
    USock* s = us_of(f);
    bool nb = (f->flags & MOS_O_NONBLOCK) || (flags & MOS_MSG_DONTWAIT);
    bool peek = flags & MOS_MSG_PEEK;
    UName from;
    memset(&from, 0, sizeof from);
    int64_t r;
    {
        sched::MutexGuard g(g_ulock);
        if (s->type == MOS_SOCK_STREAM) {
            r = stream_recv(s, out, n, nb, peek);
            if (s->peer) from = s->peer->name;
        } else {
            r = dgram_recv(s, out, n, nb, peek, &from);
        }
    }
    if (r >= 0 && uaddr) {
        int e = write_uaddr(uaddr, ulen, from);
        if (e) return e;
    }
    return r;
}

int64_t unix_shutdown(fs::File* f, uint64_t how) {
    USock* s = us_of(f);
    sched::MutexGuard g(g_ulock);
    if (s->type == MOS_SOCK_STREAM && s->state != U_CONNECTED) return -MOS_ENOTCONN;
    if (how == MOS_SHUT_RD || how == MOS_SHUT_RDWR) s->shut_rd = true;
    if (how == MOS_SHUT_WR || how == MOS_SHUT_RDWR) {
        s->shut_wr = true;
        if (s->peer) { s->peer->eof = true; s->peer->rcv.broadcast(); }
    }
    s->rcv.broadcast();
    s->wcv.broadcast();
    fs::poll_notify();
    return 0;
}

int64_t unix_getname(fs::File* f, bool peer, uint64_t uaddr, uint64_t ulen) {
    USock* s = us_of(f);
    UName n;
    {
        sched::MutexGuard g(g_ulock);
        if (peer) {
            if (!s->peer) return -MOS_ENOTCONN;
            n = s->peer->name;
        } else {
            n = s->name;
        }
    }
    return write_uaddr(uaddr, ulen, n);
}

} // namespace net
