// Unix domain sockets (AF_UNIX): local stream and datagram sockets, socketpair.
//
// Names live in a kernel registry, not in the file system: bind() does not create a file,
// and a name is released when its socket closes (no unlink needed). Path names are made
// absolute against the caller's working directory; abstract names (sun_path[0] == 0) are
// compared byte for byte. Each connected stream endpoint owns a 64 KiB receive ring; a
// datagram socket queues up to 64 messages. All state is guarded by g_ulock.
//
// Descriptor passing (SCM_RIGHTS): sendmsg attaches a batch of open files (URights) to a
// message. A datagram carries its batch; on a stream the batch is queued on the receiver
// with the stream offset of the message's first byte, and a read never crosses a batch
// boundary, so the files arrive with the bytes they were sent with. Reads without room for
// them (read, recv) close the files. Batches are released outside g_ulock (reap), since
// releasing a file may close another Unix socket.
//
// In-flight cycles (a socket sent over itself, or sockets queued on each other with no
// descriptor left open) are found by a garbage collector the net thread runs after a
// reference to a Unix socket was dropped: a socket all of whose references are queued
// messages, and that no live socket's queue reaches, has its queued descriptors released.
// A connection not yet accepted counts as live.
//
// SO_PEERCRED: each end of a connection records the credentials (pid, euid, egid) of the
// other end when it connected: the listener's from listen(), the connector's from connect(),
// the creator's for both ends of a socketpair.
//
// SCM_CREDENTIALS: every message carries the credentials of its sender (pid, euid, egid, or
// the ones it named in an SCM_CREDENTIALS record, which sendmsg checked). A datagram holds
// them; a stream queues a mark (UCredMark) at the offset where they change, and a read does
// not cross a mark. recvmsg reports them when the receiver set SO_PASSCRED.
#include "net/unix.h"
#include "net/net.h"
#include "fs/file.h"
#include "fs/vfs.h"
#include "proc/process.h"
#include "proc/cred.h"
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

struct URights {
    ListNode link;
    uint64_t off;                // stream: offset of the first byte of the message
    int n;
    fs::File* f[MOS_SCM_MAX_FD];
};

struct UCredMark {
    ListNode link;
    uint64_t off;                // stream offset from which these credentials apply
    mos_ucred cred;
};

struct UDgram {
    ListNode link;
    URights* rights;
    mos_ucred cred;              // the sender's
    UName from;
    size_t len;
    uint8_t data[];
};

struct USock {
    int type;
    int state;
    uint32_t seq;                // wake-ups (FileOps::poll_seq)
    UName name;                  // bound name
    ListNode bound_link;         // in g_bound while named
    ListNode all_link;           // in g_all
    USock* peer;                 // connected peer (stream) or default destination (dgram)
    bool peer_gone;              // the peer closed: EPIPE for writers, POLLHUP
    bool eof;                    // the peer closed or shut down writing: reads return 0
    bool shut_rd, shut_wr;
    uint8_t* buf;                // stream receive ring
    size_t head, count;
    uint64_t rx_off, tx_off;     // stream bytes ever consumed from / written into the ring
    List rights;                 // stream: descriptor batches in offset order
    List creds;                  // stream: UCredMarks in offset order (the first applies now)
    mos_ucred tx_cred;           // stream: the credentials of the last mark queued
    bool passcred;               // SO_PASSCRED: recvmsg reports the sender's credentials
    List dq;                     // datagram receive queue
    int dq_n;
    List pending;                // listener: connected endpoints not yet accepted
    int npending, backlog;
    USock* listener;             // set while queued on a listener
    ListNode pend_link;
    sched::CondVar rcv;          // readers and acceptors
    sched::CondVar wcv;          // writers and connectors waiting for room
    fs::File* file;              // the open file (null while queued on a listener)
    mos_ucred own;               // listener: credentials at listen()
    mos_ucred peer_cred;         // SO_PEERCRED
    bool has_peer_cred;
    // garbage collection scratch (g_ulock)
    int gc_inflight, gc_internal;
    uint8_t gc_mark;
};

static sched::Mutex g_ulock;
static List g_bound;
static List g_all;
static sched::CondVar g_dgram_room; // a datagram queue somewhere got shorter
static List g_dead_rights;          // batches to release once g_ulock is dropped
static int g_rights_live;           // batches allocated: no collection is needed while 0

// Drop a batch nobody will receive (g_ulock held).
static void rights_discard(URights* r) {
    if (r) g_dead_rights.push_back(&r->link);
}

// Release discarded batches. Call without g_ulock.
static void reap() {
    for (;;) {
        URights* r;
        {
            sched::MutexGuard g(g_ulock);
            ListNode* n = g_dead_rights.pop_front();
            if (!n) return;
            r = container_of(n, URights, link);
        }
        for (int i = 0; i < r->n; i++) fs::file_unref(r->f[i]);
        mm::kfree(r);
        __atomic_sub_fetch(&g_rights_live, 1, __ATOMIC_RELAXED);
    }
}

static bool interrupted() { return proc::interrupted(); }

static mos_ucred my_cred() {
    const proc::Cred* c = proc::current_cred();
    return mos_ucred{proc::current()->pid, c->euid, c->egid};
}

static volatile bool g_gc_wanted;

static USock* usock_new(int type) {
    void* mem = mm::kcalloc(1, sizeof(USock));
    if (!mem) return nullptr;
    USock* s = new (mem) USock();
    s->type = type;
    s->dq.init();
    s->pending.init();
    s->rights.init();
    s->creds.init();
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
            o->seq++;
            o->rcv.broadcast();
            o->wcv.broadcast();
        }
    }
    while (ListNode* n = s->dq.pop_front()) {
        UDgram* d = container_of(n, UDgram, link);
        rights_discard(d->rights);
        mm::kfree(d);
    }
    while (ListNode* n = s->rights.pop_front()) rights_discard(container_of(n, URights, link));
    while (ListNode* n = s->creds.pop_front()) mm::kfree(container_of(n, UCredMark, link));
    if (s->buf) mm::kfree(s->buf);
    s->~USock();
    mm::kfree(s);
    g_dgram_room.broadcast();
    fs::poll_notify();
}

// ---------------------------------------------------------------- stream data
static bool same_cred(const mos_ucred& a, const mos_ucred& b) {
    return a.pid == b.pid && a.uid == b.uid && a.gid == b.gid;
}

// *rights (may be null) is queued with the first byte written and then cleared. cred: the
// sender's credentials (null: the caller's).
static int64_t stream_send(USock* s, const uint8_t* data, size_t n, bool nb, bool nosignal, URights** rights,
                           const mos_ucred* cred = nullptr) {
    mos_ucred me = cred ? *cred : my_cred();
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
        if (p->creds.empty() || !same_cred(p->tx_cred, me)) { // these bytes have new credentials
            UCredMark* m = (UCredMark*)mm::kmalloc(sizeof(UCredMark));
            if (!m) {
                if (done) break;
                return -MOS_ENOMEM;
            }
            m->off = p->tx_off;
            m->cred = me;
            p->creds.push_back(&m->link);
            p->tx_cred = me;
        }
        if (rights && *rights) {
            (*rights)->off = p->tx_off;
            p->rights.push_back(&(*rights)->link);
            *rights = nullptr;
        }
        size_t tail = (p->head + p->count) % RING;
        size_t first = RING - tail < c ? RING - tail : c;
        memcpy(p->buf + tail, data + done, first);
        memcpy(p->buf, data + done + first, c - first);
        p->count += c;
        p->tx_off += c;
        done += c;
        p->seq++;
        p->rcv.broadcast();
        fs::poll_notify();
    }
    return done || !n ? (int64_t)done : -MOS_EAGAIN;
}

// *got receives the descriptor batch sent with these bytes, if any; with got null it is dropped.
// cred (may be null) receives the credentials of the bytes read.
static int64_t stream_recv(USock* s, uint8_t* out, size_t n, bool nb, bool peek, URights** got,
                           mos_ucred* cred = nullptr) {
    if (s->state != U_CONNECTED) return -MOS_ENOTCONN;
    while (s->count == 0) {
        if (s->eof || s->shut_rd || !n) return 0;
        if (nb) return -MOS_EAGAIN;
        s->rcv.wait(g_ulock);
        if (interrupted()) return -MOS_EINTR;
    }
    size_t c = n < s->count ? n : s->count;
    // credentials: drop marks a later one at or before rx_off replaced, stop at the next one
    while (!s->creds.empty()) {
        ListNode* next = s->creds.front()->next;
        if (next == &s->creds.head || container_of(next, UCredMark, link)->off > s->rx_off) break;
        mm::kfree(container_of(s->creds.pop_front(), UCredMark, link));
    }
    if (!s->creds.empty()) {
        UCredMark* m = container_of(s->creds.front(), UCredMark, link);
        ListNode* next = m->link.next;
        if (m->off > s->rx_off) { // not expected: every write queues a mark first
            if (c > m->off - s->rx_off) c = (size_t)(m->off - s->rx_off);
        } else {
            if (cred) *cred = m->cred;
            if (next != &s->creds.head) {
                uint64_t lim = container_of(next, UCredMark, link)->off - s->rx_off;
                if (c > lim) c = (size_t)lim;
            }
        }
    }
    if (!s->rights.empty()) { // do not read across a batch boundary
        URights* r = container_of(s->rights.front(), URights, link);
        if (r->off == s->rx_off) {
            ListNode* next = r->link.next;
            if (next != &s->rights.head) {
                uint64_t lim = container_of(next, URights, link)->off - s->rx_off;
                if (c > lim) c = (size_t)lim;
            }
            if (!peek) {
                s->rights.remove(&r->link);
                if (got) *got = r;
                else rights_discard(r);
            }
        } else if (c > r->off - s->rx_off) {
            c = (size_t)(r->off - s->rx_off);
        }
    }
    size_t first = RING - s->head < c ? RING - s->head : c;
    memcpy(out, s->buf + s->head, first);
    memcpy(out + first, s->buf, c - first);
    if (!peek) {
        s->head = (s->head + c) % RING;
        s->count -= c;
        s->rx_off += c;
        if (s->peer) s->peer->seq++, s->peer->wcv.broadcast();
        fs::poll_notify();
    }
    return (int64_t)c;
}

// ---------------------------------------------------------------- datagrams
// *rights (may be null) travels with the datagram and is then cleared. cred: as for stream_send.
static int64_t dgram_send(USock* s, const uint8_t* data, size_t n, bool nb, const UName* dest, URights** rights,
                          const mos_ucred* cred = nullptr) {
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
            d->cred = cred ? *cred : my_cred();
            d->rights = rights ? *rights : nullptr;
            if (rights) *rights = nullptr;
            d->len = n;
            memcpy(d->data, data, n);
            t->dq.push_back(&d->link);
            t->dq_n++;
            t->seq++;
            t->rcv.broadcast();
            fs::poll_notify();
            return (int64_t)n;
        }
        if (nb) return -MOS_EAGAIN;
        g_dgram_room.wait(g_ulock); // t may be gone afterwards: look it up again
        if (interrupted()) return -MOS_EINTR;
    }
}

// A datagram left s's queue: sockets sending to it by default have room again.
static void senders_wake(USock* s) {
    list_for_each(it, g_all) {
        USock* o = container_of(it, USock, all_link);
        if (o->peer == s) o->seq++;
    }
}

static int64_t dgram_recv(USock* s, uint8_t* out, size_t n, bool nb, bool peek, UName* from, URights** got,
                          bool* trunc, mos_ucred* cred = nullptr) {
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
    if (cred) *cred = d->cred;
    if (trunc) *trunc = c < d->len;
    if (!peek) {
        if (got) *got = d->rights;
        else rights_discard(d->rights);
        s->dq.remove(&d->link);
        s->dq_n--;
        mm::kfree(d);
        senders_wake(s);
        g_dgram_room.broadcast();
        fs::poll_notify();
    }
    return (int64_t)c;
}

// ---------------------------------------------------------------- file operations
static USock* us_of(fs::File* f) { return (USock*)f->priv; }

static int64_t u_read(fs::File* f, void* buf, size_t n) {
    USock* s = us_of(f);
    bool nb = f->flags & MOS_O_NONBLOCK;
    int64_t r;
    {
        sched::MutexGuard g(g_ulock);
        if (s->type == MOS_SOCK_STREAM) r = stream_recv(s, (uint8_t*)buf, n, nb, false, nullptr);
        else r = dgram_recv(s, (uint8_t*)buf, n, nb, false, nullptr, nullptr, nullptr);
    }
    reap(); // descriptors sent with the data are closed
    return r;
}

static int64_t u_write(fs::File* f, const void* buf, size_t n) {
    USock* s = us_of(f);
    sched::MutexGuard g(g_ulock);
    bool nb = f->flags & MOS_O_NONBLOCK;
    if (s->type == MOS_SOCK_STREAM) return stream_send(s, (const uint8_t*)buf, n, nb, false, nullptr);
    return dgram_send(s, (const uint8_t*)buf, n, nb, nullptr, nullptr);
}

static int u_stat(fs::File* f, mos_stat* st) {
    memset(st, 0, sizeof *st);
    st->type = MOS_FT_PIPE;
    st->mode = 0600;
    st->size = us_of(f)->count;
    return 0;
}

static void u_close(fs::File* f) {
    {
        sched::MutexGuard g(g_ulock);
        usock_destroy(us_of(f));
    }
    reap(); // descriptors still queued on it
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

// A reference dropped while others remain: maybe the rest are only in flight.
static void u_unref(fs::File*) {
    if (!__atomic_load_n(&g_rights_live, __ATOMIC_RELAXED)) return; // nothing in flight
    __atomic_store_n(&g_gc_wanted, true, __ATOMIC_RELEASE);
    wake_net_thread();
}

static uint32_t u_seq(fs::File* f) {
    sched::MutexGuard g(g_ulock);
    return us_of(f)->seq;
}

static const fs::FileOps g_unix_ops = {u_read, u_write, nullptr, nullptr, u_stat, nullptr, u_close, u_poll, nullptr,
                                       u_unref, nullptr, u_seq};

bool unix_is(fs::File* f) { return f && f->ops == &g_unix_ops; }

static int install(USock* s, uint64_t flags) {
    fs::File* f = fs::file_new(&g_unix_ops, s, MOS_O_RDWR | (flags & MOS_SOCK_NONBLOCK ? MOS_O_NONBLOCK : 0),
                               MOS_FT_PIPE);
    if (!f) {
        sched::MutexGuard g(g_ulock);
        usock_destroy(s);
        return -MOS_ENOMEM;
    }
    {
        sched::MutexGuard g(g_ulock);
        s->file = f;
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
        a->peer_cred = b->peer_cred = my_cred();
        a->has_peer_cred = b->has_peer_cred = true;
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
    s->own = my_cred();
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
            c->peer_cred = my_cred();
            s->peer_cred = l->own;
            c->has_peer_cred = s->has_peer_cred = true;
            c->listener = l;
            l->pending.push_back(&c->pend_link);
            l->npending++;
            l->seq++, s->seq++;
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
        c->passcred = l->passcred; // inherited, as on Linux
        l->wcv.broadcast();
        memset(&peer, 0, sizeof peer);
        if (c->peer) peer = c->peer->name;
    }
    int fd = install(c, flags);
    if (fd < 0) return fd;
    write_uaddr(uaddr, ulen, peer);
    return fd;
}

int64_t unix_sendmsg(fs::File* f, const uint8_t* data, size_t n, uint64_t flags, uint64_t uaddr, uint64_t alen,
                     fs::File** files, int nfiles, const mos_ucred* cred) {
    USock* s = us_of(f);
    bool nb = (f->flags & MOS_O_NONBLOCK) || (flags & MOS_MSG_DONTWAIT);
    URights* rights = nullptr;
    auto drop_files = [&] { for (int i = 0; i < nfiles; i++) fs::file_unref(files[i]); };
    if (nfiles) {
        if (nfiles > MOS_SCM_MAX_FD) { drop_files(); return -MOS_EINVAL; }
        if (s->type == MOS_SOCK_STREAM && !n) { drop_files(); return -MOS_EINVAL; } // rights ride on bytes
        rights = (URights*)mm::kmalloc(sizeof(URights));
        if (!rights) { drop_files(); return -MOS_ENOMEM; }
        __atomic_add_fetch(&g_rights_live, 1, __ATOMIC_RELAXED);
        rights->n = nfiles;
        for (int i = 0; i < nfiles; i++) rights->f[i] = files[i];
    }
    UName dest;
    if (uaddr && s->type == MOS_SOCK_DGRAM) {
        int e = read_uaddr(uaddr, alen, &dest);
        if (e) {
            sched::MutexGuard g(g_ulock);
            rights_discard(rights);
            rights = nullptr;
        }
        if (e) { reap(); return e; }
    }
    int64_t r;
    {
        sched::MutexGuard g(g_ulock);
        if (s->type == MOS_SOCK_STREAM) r = stream_send(s, data, n, nb, flags & MOS_MSG_NOSIGNAL, &rights, cred);
        else r = dgram_send(s, data, n, nb, uaddr ? &dest : nullptr, &rights, cred);
        rights_discard(rights); // not sent
    }
    reap();
    return r;
}

int64_t unix_sendto(fs::File* f, const uint8_t* data, size_t n, uint64_t flags, uint64_t uaddr, uint64_t alen) {
    return unix_sendmsg(f, data, n, flags, uaddr, alen, nullptr, 0, nullptr);
}

int64_t unix_recvmsg(fs::File* f, uint8_t* out, size_t n, uint64_t flags, uint64_t uaddr, uint64_t ulen,
                     fs::File** files, int* nfiles, bool* trunc, mos_ucred* cred, bool* has_cred) {
    USock* s = us_of(f);
    bool nb = (f->flags & MOS_O_NONBLOCK) || (flags & MOS_MSG_DONTWAIT);
    bool peek = flags & MOS_MSG_PEEK;
    UName from;
    memset(&from, 0, sizeof from);
    URights* got = nullptr;
    if (nfiles) *nfiles = 0;
    if (trunc) *trunc = false;
    int64_t r;
    {
        sched::MutexGuard g(g_ulock);
        URights** gp = files ? &got : nullptr;
        mos_ucred c = {0, (uint32_t)-1, (uint32_t)-1};
        if (s->type == MOS_SOCK_STREAM) {
            r = stream_recv(s, out, n, nb, peek, gp, &c);
            if (s->peer) from = s->peer->name;
        } else {
            r = dgram_recv(s, out, n, nb, peek, &from, gp, trunc, &c);
        }
        if (has_cred) *has_cred = s->passcred && r >= 0;
        if (cred) *cred = c;
    }
    reap();
    if (got) { // the caller installs the files (it owns these references now)
        for (int i = 0; i < got->n; i++) files[i] = got->f[i];
        *nfiles = got->n;
        mm::kfree(got);
        __atomic_sub_fetch(&g_rights_live, 1, __ATOMIC_RELAXED);
    }
    if (r >= 0 && uaddr) {
        int e = write_uaddr(uaddr, ulen, from);
        if (e) return e;
    }
    return r;
}

int64_t unix_recvfrom(fs::File* f, uint8_t* out, size_t n, uint64_t flags, uint64_t uaddr, uint64_t ulen) {
    return unix_recvmsg(f, out, n, flags, uaddr, ulen, nullptr, nullptr, nullptr, nullptr, nullptr);
}

int64_t unix_shutdown(fs::File* f, uint64_t how) {
    USock* s = us_of(f);
    sched::MutexGuard g(g_ulock);
    if (s->type == MOS_SOCK_STREAM && s->state != U_CONNECTED) return -MOS_ENOTCONN;
    if (how == MOS_SHUT_RD || how == MOS_SHUT_RDWR) s->shut_rd = true;
    if (how == MOS_SHUT_WR || how == MOS_SHUT_RDWR) {
        s->shut_wr = true;
        if (s->peer) { s->peer->eof = true; s->peer->seq++; s->peer->rcv.broadcast(); }
    }
    s->seq++;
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

int unix_getsockopt(fs::File* f, int name, void* out, uint32_t* len) {
    USock* s = us_of(f);
    sched::MutexGuard g(g_ulock);
    int32_t v;
    switch (name) {
    case MOS_SO_TYPE: v = s->type; break;
    case MOS_SO_DOMAIN: v = MOS_AF_UNIX; break;
    case MOS_SO_ERROR: v = 0; break;
    case MOS_SO_ACCEPTCONN: v = s->state == U_LISTEN; break;
    case MOS_SO_PASSCRED: v = s->passcred; break;
    case MOS_SO_PEERCRED: {
        mos_ucred c = s->has_peer_cred ? s->peer_cred : mos_ucred{0, (uint32_t)-1, (uint32_t)-1};
        memcpy(out, &c, sizeof c);
        *len = sizeof c;
        return 0;
    }
    default: return -MOS_ENOPROTOOPT;
    }
    memcpy(out, &v, sizeof v);
    *len = sizeof v;
    return 0;
}

int unix_setsockopt(fs::File* f, int name, int32_t v) {
    if (name != MOS_SO_PASSCRED) return -MOS_ENOPROTOOPT;
    sched::MutexGuard g(g_ulock);
    us_of(f)->passcred = v != 0;
    return 0;
}

// ---------------------------------------------------------------- garbage collection
// Call fn(USock*) for each Unix socket among the files queued on q (g_ulock held).
template <typename Fn> static void each_queued(USock* q, Fn fn) {
    auto batch = [&](URights* r) {
        if (!r) return;
        for (int i = 0; i < r->n; i++)
            if (unix_is(r->f[i])) fn(us_of(r->f[i]));
    };
    list_for_each(n, q->rights) batch(container_of(n, URights, link));
    list_for_each(n, q->dq) batch(container_of(n, UDgram, link)->rights);
}

enum { GC_NONE, GC_CANDIDATE, GC_LIVE };

static void unix_gc() {
    {
        sched::MutexGuard g(g_ulock);
        // 1. how often each socket is in flight
        list_for_each(n, g_all) {
            USock* s = container_of(n, USock, all_link);
            s->gc_inflight = s->gc_internal = 0;
            s->gc_mark = GC_NONE;
        }
        bool any = false;
        list_for_each(n, g_all) each_queued(container_of(n, USock, all_link), [&](USock* t) {
            t->gc_inflight++;
            any = true;
        });
        if (!any) return;
        // 2. candidates: every reference to the file is a queued message
        any = false;
        list_for_each(n, g_all) {
            USock* s = container_of(n, USock, all_link);
            if (s->file && s->gc_inflight && __atomic_load_n(&s->file->refs, __ATOMIC_ACQUIRE) == s->gc_inflight) {
                s->gc_mark = GC_CANDIDATE;
                any = true;
            }
        }
        if (!any) return;
        // 3. a candidate also queued somewhere outside the candidates is reachable
        list_for_each(n, g_all) {
            USock* s = container_of(n, USock, all_link);
            if (s->gc_mark == GC_CANDIDATE) each_queued(s, [](USock* t) { t->gc_internal++; });
        }
        // 4. what live sockets' queues reach is live too
        for (bool changed = true; changed;) {
            changed = false;
            list_for_each(n, g_all) {
                USock* s = container_of(n, USock, all_link);
                if (s->gc_mark != GC_CANDIDATE || s->gc_inflight == s->gc_internal) continue;
                s->gc_mark = GC_LIVE;
                changed = true;
                each_queued(s, [](USock* t) {
                    if (t->gc_mark == GC_CANDIDATE) t->gc_internal = 0;   // reached: live next round
                });
            }
        }
        // 5. the rest is garbage: release what is queued on it
        list_for_each(n, g_all) {
            USock* s = container_of(n, USock, all_link);
            if (s->gc_mark != GC_CANDIDATE) continue;
            while (ListNode* r = s->rights.pop_front()) rights_discard(container_of(r, URights, link));
            list_for_each(d, s->dq) {
                UDgram* dg = container_of(d, UDgram, link);
                rights_discard(dg->rights);
                dg->rights = nullptr;
            }
        }
    }
    reap(); // closes the garbage sockets as their last references go
}

void unix_gc_poll() {
    if (__atomic_exchange_n(&g_gc_wanted, false, __ATOMIC_ACQ_REL)) unix_gc();
}

} // namespace net
