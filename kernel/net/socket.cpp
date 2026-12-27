// Sockets as file descriptors, UDP socket queues, and the networking system calls.
#include "net/socket.h"
#include "net/unix.h"
#include "fs/file.h"
#include "proc/process.h"
#include "proc/cred.h"
#include "syscall/syscall.h"
#include "syscall/uaccess.h"
#include "core/time.h"
#include "core/new.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace net {

static List g_udp;
static uint16_t g_next_port = 49152;

struct Socket {
    int type;               // MOS_SOCK_STREAM / MOS_SOCK_DGRAM
    int family;             // MOS_AF_INET / MOS_AF_INET6
    bool v6only;            // AF_INET6: IPV6_V6ONLY (else IPv4 peers appear as ::ffff:a.b.c.d)
    Tcb* tcb;
    UdpSocket* udp;
    uint16_t bound_port;
    ListNode bound_link;    // in g_bound_tcp while a stream socket holds bound_port
};

// TCP sockets that are bound but may have no TCB on the port yet (not listening or connected)
static List g_bound_tcp;

// The address families a socket talks to.
static uint8_t families(const Socket* s) {
    if (s->family == MOS_AF_INET) return FAM_V4;
    return s->v6only ? FAM_V6 : FAM_V4 | FAM_V6;
}

static bool tcp_port_taken(uint16_t port) {
    if (tcp_port_in_use(port)) return true;
    list_for_each(n, g_bound_tcp) if (container_of(n, Socket, bound_link)->bound_port == port) return true;
    return false;
}

bool udp_port_in_use(uint16_t port) {
    list_for_each(n, g_udp) if (container_of(n, UdpSocket, link)->lport == port) return true;
    return false;
}

uint16_t alloc_ephemeral_port(bool tcp) {
    for (int i = 0; i < 16384; i++) {
        uint16_t p = g_next_port++;
        if (g_next_port == 0) g_next_port = 49152;
        if (p < 49152) continue;
        if (tcp ? !tcp_port_taken(p) : !udp_port_in_use(p)) return p;
    }
    return 0;
}

void udp_deliver(const Addr& src, uint16_t sport, uint16_t dport, const uint8_t* data, size_t len) {
    list_for_each(n, g_udp) {
        UdpSocket* u = container_of(n, UdpSocket, link);
        if (u->lport != dport || !(u->families & family_bit(src))) continue;
        if (u->connected && (u->rip != src || u->rport != sport)) continue;
        if (u->qlen >= 64) return; // queue full: drop
        Datagram* d = (Datagram*)mm::kmalloc(sizeof(Datagram) + len);
        if (!d) return;
        d->src = src;
        d->sport = sport;
        d->len = len;
        memcpy(d->data, data, len);
        u->queue.push_back(&d->link);
        u->qlen++;
        u->seq++;
        u->cv.broadcast();
        fs::poll_notify();
        return;
    }
}

static bool interrupted() { return proc::interrupted(); }

static int64_t udp_recv(UdpSocket* u, uint8_t* out, size_t len, bool nonblock, bool peek, Addr* src, uint16_t* sport,
                        uint32_t timeout_ms = 0) {
    uint64_t deadline = timeout_ms ? sys::restart_deadline(timeout_ms) : 0;
    while (u->queue.empty()) {
        if (nonblock) return -MOS_EAGAIN;
        if (timeout_ms) {
            uint64_t now = kern::uptime_ms();
            if (now >= deadline) return -MOS_ETIMEDOUT;
            u->cv.wait_for(g_lock, deadline - now);
        } else {
            u->cv.wait(g_lock);
        }
        if (interrupted()) return -MOS_EINTR;
    }
    Datagram* d = container_of(u->queue.front(), Datagram, link);
    size_t n = len < d->len ? len : d->len;
    memcpy(out, d->data, n);
    if (src) *src = d->src;
    if (sport) *sport = d->sport;
    if (!peek) {
        u->queue.remove(&d->link);
        u->qlen--;
        mm::kfree(d);
    }
    return (int64_t)n;
}

// ---------------------------------------------------------------- File operations
static Socket* sock_of(fs::File* f) { return (Socket*)f->priv; }

static int64_t s_read(fs::File* f, void* buf, size_t n) {
    Socket* s = sock_of(f);
    sched::MutexGuard g(g_lock);
    bool nb = f->flags & MOS_O_NONBLOCK;
    if (s->type == MOS_SOCK_STREAM) return s->tcb ? tcp_recv(s->tcb, (uint8_t*)buf, n, nb, false) : -MOS_ENOTCONN;
    return s->udp ? udp_recv(s->udp, (uint8_t*)buf, n, nb, false, nullptr, nullptr) : -MOS_ENOTCONN;
}

static int64_t s_write(fs::File* f, const void* buf, size_t n) {
    Socket* s = sock_of(f);
    sched::MutexGuard g(g_lock);
    bool nb = f->flags & MOS_O_NONBLOCK;
    if (s->type == MOS_SOCK_STREAM) return s->tcb ? tcp_send(s->tcb, (const uint8_t*)buf, n, nb) : -MOS_ENOTCONN;
    if (!s->udp || !s->udp->connected) return -MOS_ENOTCONN;
    int r = udp_send(Addr{}, s->udp->rip, s->udp->lport, s->udp->rport, buf, n);
    return r < 0 ? r : (int64_t)n;
}

static int s_stat(fs::File*, mos_stat* st) {
    memset(st, 0, sizeof *st);
    st->type = MOS_FT_PIPE;
    st->mode = 0600;
    return 0;
}

static void s_close(fs::File* f) {
    Socket* s = sock_of(f);
    {
        sched::MutexGuard g(g_lock);
        if (s->bound_link.linked()) g_bound_tcp.remove(&s->bound_link);
        if (s->tcb) tcp_close(s->tcb);
        if (s->udp) {
            g_udp.remove(&s->udp->link);
            while (ListNode* n = s->udp->queue.pop_front()) mm::kfree(container_of(n, Datagram, link));
            mm::kfree(s->udp);
        }
    }
    mm::kfree(s);
}

static uint32_t s_poll(fs::File* f) {
    Socket* s = sock_of(f);
    sched::MutexGuard g(g_lock);
    if (s->type == MOS_SOCK_STREAM) return s->tcb ? tcp_poll(s->tcb) : MOS_POLLHUP | MOS_POLLOUT;
    return MOS_POLLOUT | (s->udp && !s->udp->queue.empty() ? MOS_POLLIN : 0);
}

static uint32_t s_seq(fs::File* f) {
    Socket* s = sock_of(f);
    sched::MutexGuard g(g_lock);
    if (s->type == MOS_SOCK_STREAM) return s->tcb ? s->tcb->seq : 0;
    return s->udp ? s->udp->seq : 0;
}

static const fs::FileOps g_sock_ops = {s_read,  s_write, nullptr, nullptr, s_stat, nullptr, s_close, s_poll,
                                       nullptr, nullptr, nullptr, s_seq};

static Socket* get_socket(int fd, fs::File** fout) {
    fs::File* f = proc::fd_get(proc::current(), fd);
    if (!f) return nullptr;
    if (f->ops != &g_sock_ops) {
        fs::file_unref(f);
        return nullptr;
    }
    *fout = f;
    return sock_of(f);
}

struct SockRef {
    fs::File* f = nullptr;
    Socket* s = nullptr;
    explicit SockRef(int fd) { s = get_socket(fd, &f); }
    ~SockRef() { if (f) fs::file_unref(f); }
};

// A Unix domain socket descriptor, if fd is one (holds a reference).
struct UnixRef {
    fs::File* f = nullptr;
    explicit UnixRef(int fd) {
        f = proc::fd_get(proc::current(), fd);
        if (f && !unix_is(f)) { fs::file_unref(f); f = nullptr; }
    }
    ~UnixRef() { if (f) fs::file_unref(f); }
};

static int make_udp(Socket* s, uint16_t port) {
    if (s->udp) return 0;
    void* mem = mm::kcalloc(1, sizeof(UdpSocket));
    if (!mem) return -MOS_ENOMEM;
    UdpSocket* u = new (mem) UdpSocket();
    u->queue.init();
    u->lport = port ? port : alloc_ephemeral_port(false);
    u->families = families(s);
    g_udp.push_back(&u->link);
    s->udp = u;
    return 0;
}

// ---------------------------------------------------------------- system calls
using sys::copy_from_user;
using sys::copy_to_user;

static int64_t sys_socket(uint64_t domain, uint64_t type, uint64_t, uint64_t, uint64_t, uint64_t) {
    if (domain == MOS_AF_UNIX) return unix_socket(type);
    if (domain != MOS_AF_INET && domain != MOS_AF_INET6) return -MOS_EAFNOSUPPORT;
    int t = (int)(type & 0xFF);
    if (t != MOS_SOCK_STREAM && t != MOS_SOCK_DGRAM) return -MOS_EINVAL;
    Socket* s = (Socket*)mm::kcalloc(1, sizeof(Socket));
    if (!s) return -MOS_ENOMEM;
    s->type = t;
    s->family = (int)domain;
    fs::File* f = fs::file_new(&g_sock_ops, s, MOS_O_RDWR | (type & MOS_SOCK_NONBLOCK ? MOS_O_NONBLOCK : 0), MOS_FT_PIPE);
    if (!f) { mm::kfree(s); return -MOS_ENOMEM; }
    int fd = proc::fd_alloc(proc::current(), f, 0, type & MOS_SOCK_CLOEXEC);
    if (fd < 0) fs::file_unref(f);
    return fd;
}

// Read the socket address at uaddr: a sockaddr_in for an AF_INET socket, a sockaddr_in6 for
// an AF_INET6 one (an IPv4-mapped address reaches IPv4 unless the socket is IPv6-only).
static int read_addr(const Socket* s, uint64_t uaddr, Addr* ip, uint16_t* port) {
    uint16_t fam;
    if (copy_from_user(&fam, (void*)uaddr, sizeof fam) < 0) return -MOS_EFAULT;
    if (fam != s->family) return s->family == MOS_AF_INET6 ? -MOS_EAFNOSUPPORT : -MOS_EINVAL;
    if (fam == MOS_AF_INET) {
        mos_sockaddr_in a;
        if (copy_from_user(&a, (void*)uaddr, sizeof a) < 0) return -MOS_EFAULT;
        *ip = Addr::v4(ntohl(a.sin_addr));
        *port = ntohs(a.sin_port);
        return 0;
    }
    mos_sockaddr_in6 a;
    if (copy_from_user(&a, (void*)uaddr, sizeof a) < 0) return -MOS_EFAULT;
    *ip = Addr::v6(a.sin6_addr);
    *port = ntohs(a.sin6_port);
    if (ip->is_v4() && s->v6only) return -MOS_ENETUNREACH;
    return 0;
}

// A destination: "any" means this machine (0.0.0.0 -> 127.0.0.1, :: -> ::1).
static Addr dest(const Addr& a) {
    if (!a.unspecified()) return a;
    if (a.is_v4()) return Addr::v4(LOOPBACK);
    Addr l{};
    l.b[15] = 1;
    return l;
}

// ulen: user socklen_t* (in: capacity, out: full length), or 0 for a full address.
static int write_addr(const Socket* s, uint64_t uaddr, const Addr& ip, uint16_t port, uint64_t ulen = 0) {
    if (!uaddr) return 0;
    union {
        mos_sockaddr_in v4;
        mos_sockaddr_in6 v6;
    } a;
    memset(&a, 0, sizeof a);
    uint32_t full;
    if (s->family == MOS_AF_INET) {
        a.v4.sin_family = MOS_AF_INET;
        a.v4.sin_addr = htonl(ip.to_v4());
        a.v4.sin_port = htons(port);
        full = sizeof a.v4;
    } else {
        a.v6.sin6_family = MOS_AF_INET6;
        a.v6.sin6_port = htons(port);
        if (!(ip.is_v4() && ip.to_v4() == 0)) memcpy(a.v6.sin6_addr, ip.b, 16);   // 0.0.0.0 -> ::
        full = sizeof a.v6;
    }
    uint32_t cap = full;
    if (ulen && copy_from_user(&cap, (void*)ulen, sizeof cap) < 0) return -MOS_EFAULT;
    if (cap > full) cap = full;
    if (copy_to_user((void*)uaddr, &a, cap) < 0) return -MOS_EFAULT;
    if (ulen && copy_to_user((void*)ulen, &full, sizeof full) < 0) return -MOS_EFAULT;
    return 0;
}

static int64_t sys_bind(uint64_t fd, uint64_t uaddr, uint64_t alen, uint64_t, uint64_t, uint64_t) {
    { UnixRef u((int)fd); if (u.f) return unix_bind(u.f, uaddr, alen); }
    SockRef r((int)fd);
    if (!r.s) return -MOS_ENOTSOCK;
    Addr ip;
    uint16_t port;
    int e = read_addr(r.s, uaddr, &ip, &port);
    if (e) return e;
    if (port && port < 1024 && !proc::capable(MOS_CAP_NET_BIND_SERVICE)) return -MOS_EACCES; // privileged port
    sched::MutexGuard g(g_lock);
    if (r.s->type == MOS_SOCK_DGRAM) {
        if (port && udp_port_in_use(port)) return -MOS_EADDRINUSE;
        if (r.s->udp) return -MOS_EINVAL;
        return make_udp(r.s, port);
    }
    if (r.s->bound_port || r.s->tcb) return -MOS_EINVAL; // already bound
    if (port && tcp_port_taken(port)) return -MOS_EADDRINUSE;
    r.s->bound_port = port ? port : alloc_ephemeral_port(true);
    if (!r.s->bound_port) return -MOS_EADDRINUSE;
    g_bound_tcp.push_back(&r.s->bound_link);
    return 0;
}

static int64_t sys_connect(uint64_t fd, uint64_t uaddr, uint64_t alen, uint64_t, uint64_t, uint64_t) {
    { UnixRef u((int)fd); if (u.f) return unix_connect(u.f, uaddr, alen); }
    SockRef r((int)fd);
    if (!r.s) return -MOS_ENOTSOCK;
    Addr ip;
    uint16_t port;
    int e = read_addr(r.s, uaddr, &ip, &port);
    if (e) return e;
    ip = dest(ip);
    sched::MutexGuard g(g_lock);
    if (r.s->type == MOS_SOCK_DGRAM) {
        if ((e = make_udp(r.s, 0))) return e;
        r.s->udp->rip = ip;
        r.s->udp->rport = port;
        r.s->udp->connected = true;
        return 0;
    }
    if (r.s->tcb) { // a second call reports how a non-blocking or interrupted connect went
        if (r.s->tcb->state == TcpState::Listen) return -MOS_EINVAL;
        return tcp_connect_wait(r.s->tcb, r.f->flags & MOS_O_NONBLOCK);
    }
    r.s->tcb = tcp_create();
    if (!r.s->tcb) return -MOS_ENOMEM;
    return tcp_connect(r.s->tcb, ip, port, r.s->bound_port, r.f->flags & MOS_O_NONBLOCK);
}

static int64_t sys_listen(uint64_t fd, uint64_t backlog, uint64_t, uint64_t, uint64_t, uint64_t) {
    { UnixRef u((int)fd); if (u.f) return unix_listen(u.f, backlog); }
    SockRef r((int)fd);
    if (!r.s || r.s->type != MOS_SOCK_STREAM) return -MOS_ENOTSOCK;
    sched::MutexGuard g(g_lock);
    if (!r.s->bound_port) return -MOS_EINVAL;
    if (!r.s->tcb) r.s->tcb = tcp_create();
    if (!r.s->tcb) return -MOS_ENOMEM;
    return tcp_listen(r.s->tcb, r.s->bound_port, (int)backlog, families(r.s));
}

static int64_t sys_accept(uint64_t fd, uint64_t uaddr, uint64_t ulen, uint64_t, uint64_t, uint64_t) {
    { UnixRef u((int)fd); if (u.f) return unix_accept(u.f, uaddr, ulen, 0); }
    SockRef r((int)fd);
    if (!r.s || !r.s->tcb) return -MOS_EINVAL;
    Tcb* c;
    Addr rip;
    uint16_t rport;
    {
        sched::MutexGuard g(g_lock);
        int e = tcp_accept(r.s->tcb, &c, r.f->flags & MOS_O_NONBLOCK);
        if (e) return e;
        rip = c->rip;
        rport = c->rport;
    }
    Socket* s = (Socket*)mm::kcalloc(1, sizeof(Socket));
    if (!s) {
        sched::MutexGuard g(g_lock);
        tcp_close(c);
        return -MOS_ENOMEM;
    }
    s->type = MOS_SOCK_STREAM;
    s->family = r.s->family;
    s->v6only = r.s->v6only;
    s->tcb = c;
    fs::File* f = fs::file_new(&g_sock_ops, s, MOS_O_RDWR, MOS_FT_PIPE);
    if (!f) {
        {
            sched::MutexGuard g(g_lock);
            tcp_close(c);
        }
        mm::kfree(s);
        return -MOS_ENOMEM;
    }
    int nfd = proc::fd_alloc(proc::current(), f);
    if (nfd < 0) {
        fs::file_unref(f);
        return nfd;
    }
    write_addr(r.s, uaddr, rip, rport, ulen);
    return nfd;
}

// Send len bytes of kernel buffer tmp on an IP socket.
static int64_t inet_send(SockRef& r, const uint8_t* tmp, size_t len, uint64_t flags, uint64_t uaddr) {
    bool nb = (r.f->flags & MOS_O_NONBLOCK) || (flags & MOS_MSG_DONTWAIT);
    sched::MutexGuard g(g_lock);
    if (r.s->type == MOS_SOCK_STREAM) return r.s->tcb ? tcp_send(r.s->tcb, tmp, len, nb) : -MOS_ENOTCONN;
    Addr ip;
    uint16_t port;
    if (uaddr) {
        int e = read_addr(r.s, uaddr, &ip, &port);
        if (e) return e;
        ip = dest(ip);
    } else if (r.s->udp && r.s->udp->connected) {
        ip = r.s->udp->rip;
        port = r.s->udp->rport;
    } else {
        return -MOS_ENOTCONN;
    }
    int e = make_udp(r.s, 0);
    if (!e) e = udp_send(Addr{}, ip, r.s->udp->lport, port, tmp, len);
    return e < 0 ? e : (int64_t)len;
}

// Receive up to len bytes into kernel buffer tmp from an IP socket; the source goes to uaddr.
static int64_t inet_recv(SockRef& r, uint8_t* tmp, size_t len, uint64_t flags, uint64_t uaddr, uint64_t ulen,
                         uint32_t timeout, Addr* src, uint16_t* sport) {
    bool nb = (r.f->flags & MOS_O_NONBLOCK) || (flags & MOS_MSG_DONTWAIT);
    bool peek = flags & MOS_MSG_PEEK;
    (void)uaddr;
    (void)ulen;
    sched::MutexGuard g(g_lock);
    if (r.s->type == MOS_SOCK_STREAM) {
        if (r.s->tcb) { *src = r.s->tcb->rip; *sport = r.s->tcb->rport; }
        return r.s->tcb ? tcp_recv(r.s->tcb, tmp, len, nb, peek) : -MOS_ENOTCONN;
    }
    int e = make_udp(r.s, 0);
    return e ? e : udp_recv(r.s->udp, tmp, len, nb, peek, src, sport, timeout);
}

static int64_t sys_sendto(uint64_t fd, uint64_t ubuf, uint64_t len, uint64_t flags, uint64_t uaddr, uint64_t alen) {
    UnixRef u((int)fd);
    SockRef r(u.f ? -1 : (int)fd);
    if (!r.s && !u.f) return -MOS_ENOTSOCK;
    if (u.f) {
        if (len > 65536 + 1) len = 65536 + 1; // a larger datagram fails with EMSGSIZE
    } else if (len > 65536) {
        len = 65536;
    }
    uint8_t* tmp = (uint8_t*)mm::kmalloc(len ? len : 1);
    if (!tmp) return -MOS_ENOMEM;
    int64_t res;
    if (copy_from_user(tmp, (void*)ubuf, len) < 0) res = -MOS_EFAULT;
    else if (u.f) res = unix_sendto(u.f, tmp, len, flags, uaddr, alen);
    else res = inet_send(r, tmp, len, flags, uaddr);
    mm::kfree(tmp);
    return res;
}

static int64_t sys_recvfrom(uint64_t fd, uint64_t ubuf, uint64_t len, uint64_t flags, uint64_t uaddr, uint64_t a6) {
    uint64_t ulen = flags & MOS_MSG_ADDRLEN ? a6 : 0;
    uint64_t timeout = flags & MOS_MSG_ADDRLEN ? 0 : a6;
    UnixRef u((int)fd);
    SockRef r(u.f ? -1 : (int)fd);
    if (!r.s && !u.f) return -MOS_ENOTSOCK;
    if (!sys::user_range_ok(ubuf, len, true)) return -MOS_EFAULT;
    if (len > 65536) len = 65536;
    uint8_t* tmp = (uint8_t*)mm::kmalloc(len ? len : 1);
    if (!tmp) return -MOS_ENOMEM;
    if (u.f) {
        int64_t n = unix_recvfrom(u.f, tmp, len, flags, uaddr, ulen);
        if (n > 0 && copy_to_user((void*)ubuf, tmp, (size_t)n) < 0) n = -MOS_EFAULT;
        mm::kfree(tmp);
        return n;
    }
    Addr src{};
    uint16_t sport = 0;
    int64_t n = inet_recv(r, tmp, len, flags, uaddr, ulen, (uint32_t)timeout, &src, &sport);
    if (n > 0) {
        if (copy_to_user((void*)ubuf, tmp, (size_t)n) < 0) n = -MOS_EFAULT;
        else write_addr(r.s, uaddr, src, sport, ulen);
    }
    mm::kfree(tmp);
    return n;
}

// ---- sendmsg / recvmsg: scatter-gather and (Unix sockets) SCM_RIGHTS descriptor passing and
// SCM_CREDENTIALS
static constexpr size_t MSG_MAX = 65536;
static constexpr size_t CTL_MAX = 4096;

static size_t cmsg_align(size_t n) { return (n + 7) & ~(size_t)7; }

// SCM_CREDENTIALS from the sender: its own pid, and one of its real, effective or saved user
// and group ids; CAP_SYS_ADMIN may name any pid, CAP_SETUID any uid and CAP_SETGID any gid.
static bool cred_allowed(const mos_ucred& c) {
    const proc::Cred* me = proc::current_cred();
    return (c.pid == proc::current()->pid || proc::capable(me, MOS_CAP_SYS_ADMIN)) &&
           (c.uid == me->uid || c.uid == me->euid || c.uid == me->suid || proc::capable(me, MOS_CAP_SETUID)) &&
           (c.gid == me->gid || c.gid == me->egid || c.gid == me->sgid || proc::capable(me, MOS_CAP_SETGID));
}

// Read the iovec array of m; *total is the byte count (capped at cap).
static mos_iovec* read_iov(const mos_msghdr& m, size_t cap, size_t* total) {
    if (m.iovlen > MOS_IOV_MAX) return nullptr;
    mos_iovec* iov = (mos_iovec*)mm::kmalloc((m.iovlen ? m.iovlen : 1) * sizeof(mos_iovec));
    if (!iov) return nullptr;
    if (m.iovlen && copy_from_user(iov, (const void*)m.iov, m.iovlen * sizeof(mos_iovec)) < 0) {
        mm::kfree(iov);
        return nullptr;
    }
    size_t t = 0;
    for (uint64_t i = 0; i < m.iovlen; i++) {
        if (iov[i].len > cap - t) iov[i].len = cap - t;
        t += iov[i].len;
    }
    *total = t;
    return iov;
}

static int64_t sys_sendmsg(uint64_t fd, uint64_t umsg, uint64_t flags, uint64_t, uint64_t, uint64_t) {
    UnixRef u((int)fd);
    SockRef r(u.f ? -1 : (int)fd);
    if (!r.s && !u.f) return -MOS_ENOTSOCK;
    mos_msghdr m;
    if (copy_from_user(&m, (const void*)umsg, sizeof m) < 0) return -MOS_EFAULT;
    if (m.iovlen > MOS_IOV_MAX || m.controllen > CTL_MAX) return -MOS_EMSGSIZE;
    size_t len = 0;
    mos_iovec* iov = read_iov(m, u.f ? MSG_MAX + 1 : MSG_MAX, &len);
    if (!iov) return -MOS_EFAULT;
    uint8_t* tmp = (uint8_t*)mm::kmalloc(len ? len : 1);
    uint8_t* ctl = m.controllen ? (uint8_t*)mm::kmalloc(m.controllen) : nullptr;
    fs::File* files[MOS_SCM_MAX_FD];
    int nfiles = 0;
    mos_ucred cred;
    bool has_cred = false;
    int64_t res = 0;
    if (!tmp || (m.controllen && !ctl)) res = -MOS_ENOMEM;
    for (size_t i = 0, off = 0; !res && i < m.iovlen; off += iov[i].len, i++)
        if (copy_from_user(tmp + off, (const void*)iov[i].base, iov[i].len) < 0) res = -MOS_EFAULT;
    if (!res && ctl && copy_from_user(ctl, (const void*)m.control, m.controllen) < 0) res = -MOS_EFAULT;
    // control records: only SOL_SOCKET/SCM_RIGHTS and SCM_CREDENTIALS, only on Unix sockets
    for (size_t off = 0; !res && ctl && off + sizeof(mos_cmsghdr) <= m.controllen;) {
        mos_cmsghdr h;
        memcpy(&h, ctl + off, sizeof h);
        if (h.len < sizeof h || h.len > m.controllen - off) { res = -MOS_EINVAL; break; }
        if (h.level == MOS_SOL_SOCKET && h.type == MOS_SCM_CREDENTIALS && u.f) {
            if (h.len < sizeof h + sizeof cred) { res = -MOS_EINVAL; break; }
            memcpy(&cred, ctl + off + sizeof h, sizeof cred);
            if (!cred_allowed(cred)) { res = -MOS_EPERM; break; }
            has_cred = true;
            off += cmsg_align(h.len);
            continue;
        }
        if (h.level != MOS_SOL_SOCKET || h.type != MOS_SCM_RIGHTS || !u.f) { res = -MOS_EINVAL; break; }
        size_t n = (h.len - sizeof h) / sizeof(int);
        for (size_t k = 0; k < n && !res; k++) {
            int dfd;
            memcpy(&dfd, ctl + off + sizeof h + k * sizeof(int), sizeof dfd);
            if (nfiles == MOS_SCM_MAX_FD) { res = -MOS_ETOOMANYREFS; break; }
            fs::File* df = proc::fd_get(proc::current(), dfd);
            if (!df) { res = -MOS_EBADF; break; }
            files[nfiles++] = df;
        }
        off += cmsg_align(h.len);
    }
    if (res) {
        for (int i = 0; i < nfiles; i++) fs::file_unref(files[i]);
    } else if (u.f) {
        res = unix_sendmsg(u.f, tmp, len, flags, m.name, m.namelen, files, nfiles, // takes the files
                           has_cred ? &cred : nullptr);
    } else {
        res = inet_send(r, tmp, len, flags, m.name);
    }
    mm::kfree(ctl);
    mm::kfree(tmp);
    mm::kfree(iov);
    return res;
}

static int64_t sys_recvmsg(uint64_t fd, uint64_t umsg, uint64_t flags, uint64_t, uint64_t, uint64_t) {
    UnixRef u((int)fd);
    SockRef r(u.f ? -1 : (int)fd);
    if (!r.s && !u.f) return -MOS_ENOTSOCK;
    mos_msghdr m;
    if (copy_from_user(&m, (const void*)umsg, sizeof m) < 0) return -MOS_EFAULT;
    size_t len = 0;
    mos_iovec* iov = read_iov(m, MSG_MAX, &len);
    if (!iov) return m.iovlen > MOS_IOV_MAX ? -MOS_EMSGSIZE : -MOS_EFAULT;
    for (uint64_t i = 0; i < m.iovlen; i++)
        if (!sys::user_range_ok(iov[i].base, iov[i].len, true)) { mm::kfree(iov); return -MOS_EFAULT; }
    uint8_t* tmp = (uint8_t*)mm::kmalloc(len ? len : 1);
    if (!tmp) { mm::kfree(iov); return -MOS_ENOMEM; }
    uint64_t unamelen = m.name ? umsg + __builtin_offsetof(mos_msghdr, namelen) : 0;
    fs::File* files[MOS_SCM_MAX_FD];
    int nfiles = 0;
    bool trunc = false, has_cred = false;
    mos_ucred cred;
    int64_t n;
    if (u.f) {
        n = unix_recvmsg(u.f, tmp, len, flags, m.name, unamelen, files, &nfiles, &trunc, &cred, &has_cred);
    } else {
        Addr src{};
        uint16_t sport = 0;
        n = inet_recv(r, tmp, len, flags, m.name, unamelen, 0, &src, &sport);
        if (n >= 0) write_addr(r.s, m.name, src, sport, unamelen);
    }
    for (uint64_t i = 0, off = 0; n > 0 && i < m.iovlen && off < (uint64_t)n; off += iov[i].len, i++) {
        size_t c = iov[i].len < (uint64_t)n - off ? iov[i].len : (size_t)((uint64_t)n - off);
        if (copy_to_user((void*)iov[i].base, tmp + off, c) < 0) n = -MOS_EFAULT;
    }
    mm::kfree(tmp);
    mm::kfree(iov);
    int32_t mflags = trunc ? MOS_MSG_TRUNC : 0;
    uint64_t ctl_used = 0;
    if (n >= 0 && has_cred) { // the sender's credentials come first
        mos_cmsghdr h = {sizeof(mos_cmsghdr) + sizeof cred, MOS_SOL_SOCKET, MOS_SCM_CREDENTIALS};
        if (m.controllen < h.len) {
            mflags |= MOS_MSG_CTRUNC;
        } else if (copy_to_user((void*)m.control, &h, sizeof h) < 0 ||
                   copy_to_user((void*)(m.control + sizeof h), &cred, sizeof cred) < 0) {
            n = -MOS_EFAULT;
        } else {
            ctl_used = cmsg_align(h.len);
            if (ctl_used > m.controllen) ctl_used = m.controllen;
        }
    }
    if (n >= 0 && nfiles) { // install the received descriptors in the room the control buffer has
        size_t left = m.controllen - ctl_used;
        size_t room = left >= sizeof(mos_cmsghdr) ? (left - sizeof(mos_cmsghdr)) / sizeof(int) : 0;
        int fds[MOS_SCM_MAX_FD];
        int k = 0;
        for (int i = 0; i < nfiles; i++) {
            int nfd = (size_t)k < room ? proc::fd_alloc(proc::current(), files[i], 0, flags & MOS_MSG_CMSG_CLOEXEC) : -1;
            if (nfd < 0) {
                fs::file_unref(files[i]);
                mflags |= MOS_MSG_CTRUNC;
            } else {
                fds[k++] = nfd;
            }
        }
        if (k) {
            mos_cmsghdr h = {sizeof(mos_cmsghdr) + k * sizeof(int), MOS_SOL_SOCKET, MOS_SCM_RIGHTS};
            uint64_t at = m.control + ctl_used;
            if (copy_to_user((void*)at, &h, sizeof h) < 0 ||
                copy_to_user((void*)(at + sizeof h), fds, k * sizeof(int)) < 0) {
                for (int i = 0; i < k; i++) proc::fd_close(proc::current(), fds[i]);
                n = -MOS_EFAULT;
            }
            ctl_used += cmsg_align(h.len);
            if (ctl_used > m.controllen) ctl_used = m.controllen;
        }
        nfiles = 0;
    }
    for (int i = 0; i < nfiles; i++) fs::file_unref(files[i]); // the receive failed
    if (n >= 0) {
        if (copy_to_user((void*)(umsg + __builtin_offsetof(mos_msghdr, controllen)), &ctl_used, sizeof ctl_used) < 0 ||
            copy_to_user((void*)(umsg + __builtin_offsetof(mos_msghdr, flags)), &mflags, sizeof mflags) < 0)
            n = -MOS_EFAULT;
    }
    return n;
}

static int64_t sys_shutdown(uint64_t fd, uint64_t how, uint64_t, uint64_t, uint64_t, uint64_t) {
    { UnixRef u((int)fd); if (u.f) return unix_shutdown(u.f, how); }
    SockRef r((int)fd);
    if (!r.s) return -MOS_ENOTSOCK;
    sched::MutexGuard g(g_lock);
    if (r.s->tcb && how != MOS_SHUT_RD) tcp_shutdown_write(r.s->tcb);
    return 0;
}

static int64_t sys_socketpair(uint64_t domain, uint64_t type, uint64_t usv, uint64_t, uint64_t, uint64_t) {
    if (domain != MOS_AF_UNIX) return -MOS_EOPNOTSUPP;
    return unix_socketpair(type, usv);
}

static int64_t sys_sockname(uint64_t fd, uint64_t uaddr, uint64_t ulen, uint64_t peer, uint64_t, uint64_t) {
    { UnixRef u((int)fd); if (u.f) return unix_getname(u.f, peer != 0, uaddr, ulen); }
    SockRef r((int)fd);
    if (!r.s) return -MOS_ENOTSOCK;
    Addr ip{};
    uint16_t port = 0;
    {
        sched::MutexGuard g(g_lock);
        if (r.s->tcb) {
            if (peer) { ip = r.s->tcb->rip; port = r.s->tcb->rport; }
            else { ip = r.s->tcb->lip; port = r.s->tcb->lport; }
            if (peer && r.s->tcb->state == TcpState::Listen) return -MOS_ENOTCONN;
        } else if (r.s->udp) {
            if (peer) {
                if (!r.s->udp->connected) return -MOS_ENOTCONN;
                ip = r.s->udp->rip;
                port = r.s->udp->rport;
            } else {
                port = r.s->udp->lport;
            }
        } else if (peer) {
            return -MOS_ENOTCONN;
        } else {
            port = r.s->bound_port;
        }
    }
    return write_addr(r.s, uaddr, ip, port, ulen);
}

// ---------------------------------------------------------------- socket options
// Options that are accepted and have no effect: buffers are fixed, segments go out at once,
// ports can be reused at once and timeouts are not applied.
static bool option_ignored(uint64_t level, uint64_t name) {
    if (level == MOS_SOL_SOCKET)
        return name == MOS_SO_REUSEADDR || name == MOS_SO_KEEPALIVE || name == MOS_SO_SNDBUF ||
               name == MOS_SO_RCVBUF || name == MOS_SO_RCVTIMEO || name == MOS_SO_SNDTIMEO;
    return level == MOS_IPPROTO_TCP && name == MOS_TCP_NODELAY;
}

static int64_t sys_setsockopt(uint64_t fd, uint64_t level, uint64_t name, uint64_t uval, uint64_t len, uint64_t) {
    int32_t v = 0;
    if (len >= sizeof v) {
        if (copy_from_user(&v, (const void*)uval, sizeof v) < 0) return -MOS_EFAULT;
    } else if (len) {
        return -MOS_EINVAL;
    }
    {
        UnixRef u((int)fd);
        if (u.f && level == MOS_SOL_SOCKET && name == MOS_SO_PASSCRED) {
            if (len < sizeof v) return -MOS_EINVAL;
            return unix_setsockopt(u.f, (int)name, v);
        }
        if (u.f) return option_ignored(level, name) && level == MOS_SOL_SOCKET ? 0 : -MOS_ENOPROTOOPT;
    }
    SockRef r((int)fd);
    if (!r.s) return -MOS_ENOTSOCK;
    if (option_ignored(level, name)) {
        if (level == MOS_IPPROTO_TCP && r.s->type != MOS_SOCK_STREAM) return -MOS_ENOPROTOOPT;
        return 0;
    }
    if (level == MOS_IPPROTO_IPV6 && name == MOS_IPV6_V6ONLY) {
        if (r.s->family != MOS_AF_INET6) return -MOS_ENOPROTOOPT;
        if (len < sizeof v) return -MOS_EINVAL;
        sched::MutexGuard g(g_lock);
        if (r.s->tcb) return -MOS_EINVAL; // listening or connected: too late
        r.s->v6only = v != 0;
        if (r.s->udp) r.s->udp->families = families(r.s);
        return 0;
    }
    return -MOS_ENOPROTOOPT;
}

// ulen: user pointer to a socklen_t, in: room at uval, out: bytes stored.
static int64_t sys_getsockopt(uint64_t fd, uint64_t level, uint64_t name, uint64_t uval, uint64_t ulen, uint64_t) {
    uint32_t room;
    if (copy_from_user(&room, (const void*)ulen, sizeof room) < 0) return -MOS_EFAULT;
    uint8_t out[16];
    uint32_t n = sizeof(int32_t);
    int32_t v = 0;
    {
        UnixRef u((int)fd);
        if (u.f) {
            if (level != MOS_SOL_SOCKET) return -MOS_ENOPROTOOPT;
            if (option_ignored(level, name)) {
                memset(out, 0, sizeof v);
            } else {
                int e = unix_getsockopt(u.f, (int)name, out, &n);
                if (e) return e;
            }
            goto copy;
        }
    }
    {
        SockRef r((int)fd);
        if (!r.s) return -MOS_ENOTSOCK;
        sched::MutexGuard g(g_lock);
        if (level == MOS_SOL_SOCKET) {
            switch (name) {
            case MOS_SO_TYPE: v = r.s->type; break;
            case MOS_SO_DOMAIN: v = r.s->family; break;
            case MOS_SO_ERROR: v = r.s->tcb && r.s->tcb->error < 0 ? -r.s->tcb->error : 0; break;
            case MOS_SO_ACCEPTCONN: v = r.s->tcb && r.s->tcb->state == TcpState::Listen; break;
            case MOS_SO_SNDBUF:
            case MOS_SO_RCVBUF: v = 65536; break;
            default:
                if (!option_ignored(level, name)) return -MOS_ENOPROTOOPT;
            }
        } else if (level == MOS_IPPROTO_IPV6 && name == MOS_IPV6_V6ONLY) {
            if (r.s->family != MOS_AF_INET6) return -MOS_ENOPROTOOPT;
            v = r.s->v6only;
        } else if (!option_ignored(level, name) || r.s->type != MOS_SOCK_STREAM) {
            return -MOS_ENOPROTOOPT;
        }
        memcpy(out, &v, sizeof v);
    }
copy:
    if (room > n) room = n;
    if (copy_to_user((void*)uval, out, room) < 0 || copy_to_user((void*)ulen, &room, sizeof room) < 0)
        return -MOS_EFAULT;
    return 0;
}

static int64_t sys_net_info(uint64_t uinfo, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    NetIf* nif = default_if();
    if (!nif) return -MOS_ENODEV;
    mos_netinfo i;
    memset(&i, 0, sizeof i);
    {
        sched::MutexGuard g(g_lock);
        strlcpy(i.name, nif->name, sizeof i.name);
        memcpy(i.mac, nif->mac, 6);
        i.up = nif->up;
        i.dhcp = nif->dhcp;
        i.ip = htonl(nif->ip);
        i.netmask = htonl(nif->mask);
        i.gateway = htonl(nif->gw);
        i.dns = htonl(nif->dns);
        i.rx_packets = nif->rx_packets;
        i.tx_packets = nif->tx_packets;
        i.rx_bytes = nif->rx_bytes;
        i.tx_bytes = nif->tx_bytes;
        i.rx_dropped = nif->rx_dropped;
        i.mtu = nif->mtu;
        i.max_mtu = nif->max_mtu;
        i.offloads = nif->features;
        i.tcp_connections = (uint32_t)tcp_connection_count();
    }
    return copy_to_user((void*)uinfo, &i, sizeof i);
}

static int64_t sys_net_config(uint64_t ucfg, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    if (!proc::capable(MOS_CAP_NET_ADMIN)) return -MOS_EPERM; // network configuration
    NetIf* nif = default_if();
    if (!nif) return -MOS_ENODEV;
    mos_netcfg c;
    if (copy_from_user(&c, (void*)ucfg, sizeof c) < 0) return -MOS_EFAULT;
    if (c.action == MOS_NETCFG_DHCP) return dhcp_configure(nif, 4000);
    sched::MutexGuard g(g_lock);
    if (c.action == MOS_NETCFG_MTU) return set_link_mtu(nif, c.mtu);
    nif->ip = ntohl(c.ip);
    nif->mask = ntohl(c.netmask);
    nif->gw = ntohl(c.gateway);
    nif->dns = ntohl(c.dns);
    nif->dhcp = false;
    return 0;
}

static int64_t sys_ping(uint64_t ip_be, uint64_t seq, uint64_t timeout, uint64_t urtt, uint64_t, uint64_t) {
    uint32_t rtt = 0;
    int r = ping(ntohl((uint32_t)ip_be), (uint16_t)seq, (uint32_t)(timeout ? timeout : 1000), &rtt);
    if (r == 0 && urtt && copy_to_user((void*)urtt, &rtt, sizeof rtt) < 0) return -MOS_EFAULT;
    return r;
}

static int64_t sys_ping6(uint64_t uaddr, uint64_t seq, uint64_t timeout, uint64_t urtt, uint64_t, uint64_t) {
    uint8_t a[16];
    if (copy_from_user(a, (const void*)uaddr, 16) < 0) return -MOS_EFAULT;
    uint32_t rtt = 0;
    int r = ping6(a, (uint16_t)seq, (uint32_t)(timeout ? timeout : 1000), &rtt);
    if (r == 0 && urtt && copy_to_user((void*)urtt, &rtt, sizeof rtt) < 0) return -MOS_EFAULT;
    return r;
}

static int64_t sys_net_info6(uint64_t uinfo, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    if (!default_if()) return -MOS_ENODEV;
    mos_netinfo6 i;
    ipv6_info(&i);
    return copy_to_user((void*)uinfo, &i, sizeof i);
}

} // namespace net

namespace sys {
void register_net_syscalls() {
    register_syscall(SYS_SOCKET, net::sys_socket);
    register_syscall(SYS_BIND, net::sys_bind);
    register_syscall(SYS_CONNECT, net::sys_connect);
    register_syscall(SYS_LISTEN, net::sys_listen);
    register_syscall(SYS_ACCEPT, net::sys_accept);
    register_syscall(SYS_SENDTO, net::sys_sendto);
    register_syscall(SYS_RECVFROM, net::sys_recvfrom);
    register_syscall(SYS_SENDMSG, net::sys_sendmsg);
    register_syscall(SYS_RECVMSG, net::sys_recvmsg);
    register_syscall(SYS_SOCK_SHUTDOWN, net::sys_shutdown);
    register_syscall(SYS_NET_INFO, net::sys_net_info);
    register_syscall(SYS_NET_INFO6, net::sys_net_info6);
    register_syscall(SYS_PING6, net::sys_ping6);
    register_syscall(SYS_NET_CONFIG, net::sys_net_config);
    register_syscall(SYS_PING, net::sys_ping);
    register_syscall(SYS_SOCKETPAIR, net::sys_socketpair);
    register_syscall(SYS_SOCKNAME, net::sys_sockname);
    register_syscall(SYS_SETSOCKOPT, net::sys_setsockopt);
    register_syscall(SYS_GETSOCKOPT, net::sys_getsockopt);
}
} // namespace sys
