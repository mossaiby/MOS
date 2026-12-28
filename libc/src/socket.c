/* BSD socket API, address conversion and a DNS stub resolver (RFC 1035 A records over UDP). */
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <mos/mos.h>
#include <mos/usys.h>
#include "libc_internal.h"

#define R(x) __mos_ret(x)

int socket(int domain, int type, int protocol) { (void)protocol; return (int)R(mos_syscall2(SYS_SOCKET, domain, type)); }
int socketpair(int domain, int type, int protocol, int sv[2]) {
    (void)protocol;
    return (int)R(mos_syscall3(SYS_SOCKETPAIR, domain, type, sv));
}
int bind(int fd, const struct sockaddr* a, socklen_t l) { return (int)R(mos_syscall3(SYS_BIND, fd, a, l)); }
int connect(int fd, const struct sockaddr* a, socklen_t l) { return (int)R(mos_syscall3(SYS_CONNECT, fd, a, l)); }
int getsockname(int fd, struct sockaddr* a, socklen_t* l) { return (int)R(mos_syscall4(SYS_SOCKNAME, fd, a, l, 0)); }
int getpeername(int fd, struct sockaddr* a, socklen_t* l) { return (int)R(mos_syscall4(SYS_SOCKNAME, fd, a, l, 1)); }
int listen(int fd, int backlog) { return (int)R(mos_syscall2(SYS_LISTEN, fd, backlog)); }
/* With no length the kernel writes at most a sockaddr_in (16 bytes). */
int accept(int fd, struct sockaddr* a, socklen_t* l) {
    return (int)R(mos_syscall3(SYS_ACCEPT, fd, a, a ? l : 0));
}
ssize_t sendto(int fd, const void* b, size_t n, int fl, const struct sockaddr* a, socklen_t al) {
    return R(mos_syscall6(SYS_SENDTO, fd, b, n, fl, a, a ? al : 0));
}
ssize_t recvfrom(int fd, void* b, size_t n, int fl, struct sockaddr* a, socklen_t* al) {
    if (a && al) return R(mos_syscall6(SYS_RECVFROM, fd, b, n, (unsigned)fl | MOS_MSG_ADDRLEN, a, al));
    return R(mos_syscall6(SYS_RECVFROM, fd, b, n, fl, a, 0));
}
ssize_t mos_recvfrom_timeout(int fd, void* b, size_t n, struct sockaddr* a, unsigned timeout_ms) {
    return R(mos_syscall6(SYS_RECVFROM, fd, b, n, 0, a, timeout_ms));
}
ssize_t send(int fd, const void* b, size_t n, int fl) { return sendto(fd, b, n, fl, 0, 0); }
ssize_t recv(int fd, void* b, size_t n, int fl) { return recvfrom(fd, b, n, fl, 0, 0); }
#if defined(__arm__)
/* ILP32: struct msghdr and struct iovec have 32-bit pointers and sizes, the kernel's records 64-bit
 * ones; copy them (struct cmsghdr already has the kernel's layout) */
_Static_assert(sizeof(struct cmsghdr) == sizeof(mos_cmsghdr), "struct cmsghdr matches mos_cmsghdr");
static long msg_call(long nr, int fd, const struct msghdr* m, int fl, mos_msghdr* k) {
    if (!m) return mos_syscall3(nr, fd, 0, fl);
    size_t n = m->msg_iovlen;
    if (n > IOV_MAX) return -EMSGSIZE;
    mos_iovec iov[IOV_MAX];
    for (size_t i = 0; i < n; i++) {
        iov[i].base = (uintptr_t)m->msg_iov[i].iov_base;
        iov[i].len = m->msg_iov[i].iov_len;
    }
    memset(k, 0, sizeof *k);
    k->name = (uintptr_t)m->msg_name;
    k->namelen = m->msg_namelen;
    k->iov = (uintptr_t)iov;
    k->iovlen = n;
    k->control = (uintptr_t)m->msg_control;
    k->controllen = m->msg_controllen;
    k->flags = m->msg_flags;
    return mos_syscall3(nr, fd, k, fl);
}
ssize_t sendmsg(int fd, const struct msghdr* m, int fl) {
    if (m && m->msg_control) /* the length's high half, which callers do not set */
        for (struct cmsghdr* c = CMSG_FIRSTHDR(m); c; c = CMSG_NXTHDR((struct msghdr*)m, c)) c->__cmsg_len_hi = 0;
    mos_msghdr k;
    return R(msg_call(SYS_SENDMSG, fd, m, fl, &k));
}
ssize_t recvmsg(int fd, struct msghdr* m, int fl) {
    mos_msghdr k;
    long r = R(msg_call(SYS_RECVMSG, fd, m, fl, &k));
    if (r >= 0 && m) {
        m->msg_namelen = k.namelen;
        m->msg_controllen = (size_t)k.controllen;
        m->msg_flags = k.flags;
    }
    return r;
}
#else
_Static_assert(sizeof(struct msghdr) == sizeof(mos_msghdr) &&
                   __builtin_offsetof(struct msghdr, msg_iov) == __builtin_offsetof(mos_msghdr, iov) &&
                   __builtin_offsetof(struct msghdr, msg_controllen) == __builtin_offsetof(mos_msghdr, controllen) &&
                   __builtin_offsetof(struct msghdr, msg_flags) == __builtin_offsetof(mos_msghdr, flags),
               "struct msghdr matches mos_msghdr");
_Static_assert(sizeof(struct cmsghdr) == sizeof(mos_cmsghdr), "struct cmsghdr matches mos_cmsghdr");
_Static_assert(sizeof(struct iovec) == sizeof(mos_iovec), "struct iovec matches mos_iovec");
ssize_t sendmsg(int fd, const struct msghdr* m, int fl) { return R(mos_syscall3(SYS_SENDMSG, fd, m, fl)); }
ssize_t recvmsg(int fd, struct msghdr* m, int fl) { return R(mos_syscall3(SYS_RECVMSG, fd, m, fl)); }
#endif
int shutdown(int fd, int how) { return (int)R(mos_syscall2(SYS_SOCK_SHUTDOWN, fd, how)); }
int setsockopt(int fd, int level, int opt, const void* val, socklen_t len) {
    return (int)R(mos_syscall5(SYS_SETSOCKOPT, fd, level, opt, val, len));
}
int getsockopt(int fd, int level, int opt, void* val, socklen_t* len) {
    return (int)R(mos_syscall5(SYS_GETSOCKOPT, fd, level, opt, val, len));
}

int mos_net_info(mos_netinfo* out) { return (int)R(mos_syscall1(SYS_NET_INFO, out)); }
int mos_net_config(const mos_netcfg* cfg) { return (int)R(mos_syscall1(SYS_NET_CONFIG, cfg)); }
int mos_ping(uint32_t ip_be, int seq, unsigned timeout_ms, unsigned* rtt_ms) {
    return (int)R(mos_syscall4(SYS_PING, ip_be, seq, timeout_ms, rtt_ms));
}
int mos_ping6(const void* addr16, int seq, unsigned timeout_ms, unsigned* rtt_ms) {
    return (int)R(mos_syscall4(SYS_PING6, addr16, seq, timeout_ms, rtt_ms));
}
int mos_net_info6(mos_netinfo6* out) { return (int)R(mos_syscall1(SYS_NET_INFO6, out)); }

/* ---- address conversion */
int inet_aton(const char* s, struct in_addr* out) {
    unsigned parts[4];
    int n = 0;
    const char* p = s;
    while (n < 4) {
        if (*p < '0' || *p > '9') return 0;
        unsigned v = 0;
        while (*p >= '0' && *p <= '9') v = v * 10 + (unsigned)(*p++ - '0');
        if (v > 255) return 0;
        parts[n++] = v;
        if (n < 4) {
            if (*p != '.') return 0;
            p++;
        }
    }
    if (*p && *p != ':') return 0;
    out->s_addr = htonl(parts[0] << 24 | parts[1] << 16 | parts[2] << 8 | parts[3]);
    return 1;
}
in_addr_t inet_addr(const char* s) {
    struct in_addr a;
    return inet_aton(s, &a) ? a.s_addr : INADDR_BROADCAST;
}
char* inet_ntoa(struct in_addr a) {
    static char buf[INET_ADDRSTRLEN];
    uint32_t v = ntohl(a.s_addr);
    snprintf(buf, sizeof buf, "%u.%u.%u.%u", v >> 24, (v >> 16) & 255, (v >> 8) & 255, v & 255);
    return buf;
}
static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* RFC 4291 text form: eight hex groups, one "::" for a run of zero groups, and an optional
 * dotted IPv4 tail ("::ffff:1.2.3.4"). Returns 1, or 0 when the text is not an address. */
static int pton6(const char* s, uint8_t out[16]) {
    uint16_t g[8];
    int n = 0, gap = -1;
    if (s[0] == ':') {
        if (s[1] != ':') return 0;
        gap = 0;
        s += 2;
        if (!*s) goto done;
    }
    for (;;) {
        if (n == 8) return 0;
        const char* start = s;
        unsigned v = 0;
        int digits = 0, h;
        while ((h = hexval(*s)) >= 0 && digits < 5) { v = v * 16 + (unsigned)h; s++; digits++; }
        if (*s == '.') {                                  /* IPv4 tail: last 32 bits */
            struct in_addr a;
            if (n > 6 || !inet_aton(start, &a)) return 0;
            uint32_t ip = ntohl(a.s_addr);
            g[n++] = (uint16_t)(ip >> 16);
            g[n++] = (uint16_t)ip;
            break;
        }
        if (!digits || digits > 4) return 0;
        g[n++] = (uint16_t)v;
        if (!*s) break;
        if (*s != ':') return 0;
        s++;
        if (*s == ':') {
            if (gap >= 0) return 0;
            gap = n;
            s++;
            if (!*s) break;
        }
    }
done:
    if (gap < 0 ? n != 8 : n > 7) return 0;
    memset(out, 0, 16);
    {
        int z = gap < 0 ? 0 : 8 - n;   /* zero groups that "::" stands for */
        for (int i = 0, o = 0; i < n; i++, o++) {
            if (i == gap) o += z;
            out[2 * o] = (uint8_t)(g[i] >> 8);
            out[2 * o + 1] = (uint8_t)g[i];
        }
    }
    return 1;
}

/* Shortest form (RFC 5952): lower case, the longest run of two or more zero groups as "::". */
static void ntop6(const uint8_t* a, char* out, size_t size) {
    uint16_t g[8];
    for (int i = 0; i < 8; i++) g[i] = (uint16_t)(a[2 * i] << 8 | a[2 * i + 1]);
    int best = -1, blen = 0;
    for (int i = 0; i < 8;) {
        if (g[i]) { i++; continue; }
        int j = i;
        while (j < 8 && !g[j]) j++;
        if (j - i > blen && j - i >= 2) { best = i; blen = j - i; }
        i = j;
    }
    char buf[48];
    size_t o = 0;
    for (int i = 0; i < 8; i++) {
        if (i == best) {
            buf[o++] = ':';
            if (i == 0) buf[o++] = ':';
            i += blen - 1;
            continue;
        }
        o += (size_t)snprintf(buf + o, sizeof buf - o, "%x", g[i]);
        if (i < 7) buf[o++] = ':';
    }
    buf[o] = 0;
    snprintf(out, size, "%s", buf);
}

int inet_pton(int af, const char* src, void* dst) {
    if (af == AF_INET6) return pton6(src, (uint8_t*)dst);
    if (af != AF_INET) { errno = EAFNOSUPPORT; return -1; }
    return inet_aton(src, (struct in_addr*)dst);
}
const char* inet_ntop(int af, const void* src, char* dst, socklen_t size) {
    if (af == AF_INET6) {
        if (size < INET6_ADDRSTRLEN) { errno = ENOSPC; return 0; }
        ntop6((const uint8_t*)src, dst, size);
        return dst;
    }
    if (af != AF_INET) { errno = EAFNOSUPPORT; return 0; }
    uint32_t v = ntohl(*(const uint32_t*)src);
    snprintf(dst, size, "%u.%u.%u.%u", v >> 24, (v >> 16) & 255, (v >> 8) & 255, v & 255);
    return dst;
}

/* ---- DNS */
/* Encode name as DNS labels into p (room for MAX_QNAME bytes). -1 if it does not fit. */
#define MAX_QNAME 255
static int put_name(uint8_t* p, const char* name) {
    int o = 0;
    while (*name) {
        const char* dot = strchr(name, '.');
        size_t sl = dot ? (size_t)(dot - name) : strlen(name);
        if (sl == 0 || sl > 63) return -1;
        int l = (int)sl;
        if (o + 1 + l + 1 > MAX_QNAME) return -1; /* label + final zero must fit */
        p[o++] = (uint8_t)l;
        memcpy(p + o, name, (size_t)l);
        o += l;
        name += l;
        if (*name == '.') name++;
    }
    p[o++] = 0;
    return o;
}

static int skip_name(const uint8_t* msg, int len, int o) {
    while (o < len) {
        uint8_t l = msg[o];
        if (l == 0) return o + 1;
        if ((l & 0xC0) == 0xC0) return o + 2;
        o += l + 1;
    }
    return -1;
}

/* Ask `server` for records of `type` (1: A, 28: AAAA) of `name`; up to `max` addresses
   (4 or 16 bytes each) go to out. Returns how many, or -errno (-ENOENT: none). */
int mos_dns_query(const char* name, int type, const struct sockaddr* server, socklen_t slen, void* out, int max,
                  unsigned timeout_ms) {
    uint8_t q[512];
    static uint16_t id = 0x1234;
    id++;
    int alen = type == 28 ? 16 : 4;
    memset(q, 0, 12);
    q[0] = (uint8_t)(id >> 8);
    q[1] = (uint8_t)id;
    q[2] = 0x01; /* recursion desired */
    q[5] = 1;    /* one question */
    int n = put_name(q + 12, name);
    if (n < 0) return -EINVAL;
    n += 12;
    q[n++] = (uint8_t)(type >> 8); q[n++] = (uint8_t)type;
    q[n++] = 0; q[n++] = 1; /* class IN */
    int fd = socket(server->sa_family, SOCK_DGRAM, 0);
    if (fd < 0) return -errno;
    int result = -ETIMEDOUT;
    for (int attempt = 0; attempt < 3 && result == -ETIMEDOUT; attempt++) {
        if (sendto(fd, q, (size_t)n, 0, server, slen) < 0) { result = -errno; break; }
        uint8_t r[512];
        ssize_t rl = mos_recvfrom_timeout(fd, r, sizeof r, 0, timeout_ms / 3 + 1);
        if (rl < 0) { if (errno != ETIMEDOUT) result = -errno; continue; }
        if (rl < 12 || r[0] != q[0] || r[1] != q[1] || !(r[2] & 0x80)) continue;
        if ((r[3] & 0x0F) == 3) { result = -ENOENT; break; } /* NXDOMAIN */
        int qd = r[4] << 8 | r[5], an = r[6] << 8 | r[7];
        int o = 12, found = 0;
        for (int i = 0; i < qd && o > 0; i++) { o = skip_name(r, (int)rl, o); o += 4; }
        for (int i = 0; i < an && o > 0 && o + 10 <= rl && found < max; i++) {
            o = skip_name(r, (int)rl, o);
            if (o < 0 || o + 10 > rl) break;
            int rtype = r[o] << 8 | r[o + 1], rdlen = r[o + 8] << 8 | r[o + 9];
            o += 10;
            if (rtype == type && rdlen == alen && o + alen <= rl) memcpy((uint8_t*)out + alen * found++, r + o, (size_t)alen);
            o += rdlen;
        }
        result = found ? found : -ENOENT;
    }
    close(fd);
    return result;
}

int mos_dns_resolve(const char* name, uint32_t server_be, uint16_t port, uint32_t* out_be, unsigned timeout_ms) {
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port ? port : 53);
    sa.sin_addr.s_addr = server_be;
    int r = mos_dns_query(name, 1, (struct sockaddr*)&sa, sizeof sa, out_be, 1, timeout_ms);
    return r < 0 ? r : 0;
}

/* The DNS server: $MOS_DNS ("a.b.c.d[:port]", "v6addr" or "[v6addr]:port"), else the
   interface's (DHCP) server, else one a router advertised over IPv6. */
static int dns_server_addr(struct sockaddr_storage* ss, socklen_t* len) {
    const char* env = getenv("MOS_DNS");
    memset(ss, 0, sizeof *ss);
    struct sockaddr_in* s4 = (struct sockaddr_in*)ss;
    struct sockaddr_in6* s6 = (struct sockaddr_in6*)ss;
    if (env) {
        char buf[64];
        const char* port = 0;
        strncpy(buf, env, sizeof buf - 1);
        buf[sizeof buf - 1] = 0;
        char* host = buf;
        if (*host == '[') {
            char* e = strchr(++host, ']');
            if (e) { *e = 0; if (e[1] == ':') port = e + 2; }
        } else if (strchr(host, ':') == strrchr(host, ':') && strchr(host, ':')) {   /* one colon: v4:port */
            char* c = strchr(host, ':');
            *c = 0;
            port = c + 1;
        }
        struct in_addr a;
        if (pton6(host, s6->sin6_addr.s6_addr) == 1) {
            s6->sin6_family = AF_INET6;
            s6->sin6_port = htons(port ? (uint16_t)atoi(port) : 53);
            *len = sizeof *s6;
            return 0;
        }
        if (inet_aton(host, &a)) {
            s4->sin_family = AF_INET;
            s4->sin_port = htons(port ? (uint16_t)atoi(port) : 53);
            s4->sin_addr = a;
            *len = sizeof *s4;
            return 0;
        }
    }
    mos_netinfo ni;
    if (mos_net_info(&ni) == 0 && ni.dns) {
        s4->sin_family = AF_INET;
        s4->sin_port = htons(53);
        s4->sin_addr.s_addr = ni.dns;
        *len = sizeof *s4;
        return 0;
    }
    mos_netinfo6 n6;
    if (mos_net_info6(&n6) == 0 && (n6.flags & MOS_IN6_DNS)) {
        s6->sin6_family = AF_INET6;
        s6->sin6_port = htons(53);
        memcpy(s6->sin6_addr.s6_addr, n6.dns, 16);
        *len = sizeof *s6;
        return 0;
    }
    return -1;
}

/* Look up `name` (type 1 or 28) with the configured server. */
static int lookup(const char* name, int type, void* out, int max) {
    struct sockaddr_storage ss;
    socklen_t sl;
    if (dns_server_addr(&ss, &sl) < 0) return -1;
    return mos_dns_query(name, type, (struct sockaddr*)&ss, sl, out, max, 3000);
}

struct hostent* gethostbyname(const char* name) {
    static struct hostent he;
    static char* addrs[2];
    static uint32_t addr;
    static char hname[128];
    struct in_addr a;
    if (inet_aton(name, &a)) {
        addr = a.s_addr;
    } else if (lookup(name, 1, &addr, 1) < 1) {
        return 0;
    }
    strncpy(hname, name, sizeof hname - 1);
    addrs[0] = (char*)&addr;
    addrs[1] = 0;
    he.h_name = hname;
    he.h_aliases = 0;
    he.h_addrtype = AF_INET;
    he.h_length = 4;
    he.h_addr_list = addrs;
    return &he;
}

const struct in6_addr in6addr_any = IN6ADDR_ANY_INIT;
const struct in6_addr in6addr_loopback = IN6ADDR_LOOPBACK_INIT;

/* One result: an IPv4 (4 bytes, network order) or IPv6 (16 bytes) address. */
static struct addrinfo* make_ai(int is6, const void* addr, uint16_t port_be, const struct addrinfo* hints) {
    size_t salen = is6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
    struct addrinfo* ai = calloc(1, sizeof(struct addrinfo) + salen);
    if (!ai) return 0;
    if (is6) {
        struct sockaddr_in6* sa = (struct sockaddr_in6*)(ai + 1);
        sa->sin6_family = AF_INET6;
        sa->sin6_port = port_be;
        memcpy(sa->sin6_addr.s6_addr, addr, 16);
    } else {
        struct sockaddr_in* sa = (struct sockaddr_in*)(ai + 1);
        sa->sin_family = AF_INET;
        sa->sin_port = port_be;
        memcpy(&sa->sin_addr.s_addr, addr, 4);
    }
    ai->ai_family = is6 ? AF_INET6 : AF_INET;
    ai->ai_socktype = hints && hints->ai_socktype ? hints->ai_socktype : SOCK_STREAM;
    ai->ai_protocol = hints ? hints->ai_protocol : 0;
    ai->ai_addrlen = (socklen_t)salen;
    ai->ai_addr = (struct sockaddr*)(ai + 1);
    return ai;
}

#define GAI_MAX 4   /* addresses of each family taken from an answer */

int getaddrinfo(const char* node, const char* service, const struct addrinfo* hints, struct addrinfo** res) {
    int family = hints ? hints->ai_family : AF_UNSPEC;
    int flags = hints ? hints->ai_flags : 0;
    if (family != AF_UNSPEC && family != AF_INET && family != AF_INET6) return EAI_FAMILY;
    uint16_t port = htons(service ? (uint16_t)atoi(service) : 0);
    uint8_t v6[GAI_MAX][16];
    uint32_t v4[GAI_MAX];
    int n4 = 0, n6 = 0;
    if (node && pton6(node, v6[0]) == 1) {
        if (family == AF_INET) return EAI_NONAME;
        n6 = 1;
    } else if (node && inet_aton(node, (struct in_addr*)&v4[0])) {
        n4 = 1;
    } else if (node) {
        if (flags & AI_NUMERICHOST) return EAI_NONAME;
        if (family != AF_INET) { n6 = lookup(node, 28, v6, GAI_MAX); if (n6 < 0) n6 = 0; }
        if (family != AF_INET6 || !n6) { n4 = lookup(node, 1, v4, GAI_MAX); if (n4 < 0) n4 = 0; }
        if (!n4 && !n6) return EAI_NONAME;
    } else if (family == AF_INET6) {   /* no node: the passive "any" address, or loopback */
        memcpy(v6[0], flags & AI_PASSIVE ? &in6addr_any : &in6addr_loopback, 16);
        n6 = 1;
    } else {
        v4[0] = flags & AI_PASSIVE ? 0 : htonl(INADDR_LOOPBACK);
        n4 = 1;
    }
    if (family == AF_INET6) {   /* IPv4 results become IPv4-mapped addresses */
        for (int i = 0; i < n4 && n6 < GAI_MAX; i++, n6++) {
            memset(v6[n6], 0, 16);
            v6[n6][10] = v6[n6][11] = 0xFF;
            memcpy(v6[n6] + 12, &v4[i], 4);
        }
        n4 = 0;
    }
    /* IPv4 first, then IPv6 */
    struct addrinfo *head = 0, **tail = &head;
    for (int i = 0; i < n4 + n6; i++) {
        struct addrinfo* ai = i < n4 ? make_ai(0, &v4[i], port, hints) : make_ai(1, v6[i - n4], port, hints);
        if (!ai) { freeaddrinfo(head); return EAI_MEMORY; }
        *tail = ai;
        tail = &ai->ai_next;
    }
    *res = head;
    return 0;
}

void freeaddrinfo(struct addrinfo* ai) {
    while (ai) {
        struct addrinfo* next = ai->ai_next;
        free(ai);
        ai = next;
    }
}
const char* gai_strerror(int err) {
    switch (err) {
    case EAI_NONAME: return "name not found";
    case EAI_FAMILY: return "address family not supported";
    case EAI_MEMORY: return "out of memory";
    default: return "resolver error";
    }
}

/* ---- epoll */
#include <sys/epoll.h>
int epoll_create1(int flags) { return (int)R(mos_syscall1(SYS_EPOLL_CREATE, flags)); }
int epoll_create(int size) {
    if (size <= 0) { errno = EINVAL; return -1; }
    return epoll_create1(0);
}
int epoll_ctl(int epfd, int op, int fd, struct epoll_event* ev) {
    return (int)R(mos_syscall4(SYS_EPOLL_CTL, epfd, op, fd, ev));
}
int epoll_wait(int epfd, struct epoll_event* events, int max, int timeout_ms) {
    return (int)R(mos_syscall4(SYS_EPOLL_WAIT, epfd, events, max, (long)timeout_ms));
}
