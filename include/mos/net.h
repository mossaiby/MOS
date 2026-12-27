/* MOS networking ABI: socket address layout (BSD compatible), interface information. */
#ifndef MOS_NET_H
#define MOS_NET_H
#include <stdint.h>

#define MOS_AF_UNIX 1
#define MOS_AF_INET 2
#define MOS_SOCK_STREAM 1
#define MOS_SOCK_DGRAM 2
#define MOS_SOCK_NONBLOCK 0x800
#define MOS_SOCK_CLOEXEC 0x80000

/* sockaddr_in: port and address in network byte order */
typedef struct {
    uint16_t sin_family;
    uint16_t sin_port;
    uint32_t sin_addr;
    uint8_t sin_zero[8];
} mos_sockaddr_in;

/* sockaddr_in6: port in network byte order; IPv4-mapped addresses (::ffff:a.b.c.d) reach
   IPv4 peers from a dual-stack socket */
typedef struct {
    uint16_t sin6_family;
    uint16_t sin6_port;
    uint32_t sin6_flowinfo;
    uint8_t sin6_addr[16];
    uint32_t sin6_scope_id;
} mos_sockaddr_in6;

/* sockaddr_un: abstract names start with a zero byte */
typedef struct {
    uint16_t sun_family;
    char sun_path[108];
} mos_sockaddr_un;

/* SYS_SOCK_SHUTDOWN how */
#define MOS_SHUT_RD 0
#define MOS_SHUT_WR 1
#define MOS_SHUT_RDWR 2

/* recv/send flags */
#define MOS_MSG_DONTWAIT 0x40
#define MOS_MSG_PEEK 0x2
#define MOS_MSG_NOSIGNAL 0x4000
/* SYS_RECVFROM: argument 6 is a socklen_t* (address capacity in, length out), not a timeout */
#define MOS_MSG_ADDRLEN 0x80000000u
#define MOS_MSG_CTRUNC 0x8               /* recvmsg: control data (descriptors) did not fit */
#define MOS_MSG_TRUNC 0x20               /* recvmsg: the datagram was longer than the buffers */
#define MOS_MSG_CMSG_CLOEXEC 0x40000000  /* recvmsg: received descriptors are close-on-exec */

/* sendmsg/recvmsg (same layout as struct msghdr, struct iovec and struct cmsghdr) */
typedef struct {
    uint64_t base;
    uint64_t len;
} mos_iovec;

typedef struct {
    uint64_t name;       /* sockaddr */
    uint32_t namelen;
    uint32_t pad;
    uint64_t iov;        /* mos_iovec[iovlen] */
    uint64_t iovlen;
    uint64_t control;    /* mos_cmsghdr records, 8-byte aligned */
    uint64_t controllen;
    int32_t flags;       /* recvmsg: MOS_MSG_TRUNC, MOS_MSG_CTRUNC */
    int32_t pad2;
} mos_msghdr;

typedef struct {
    uint64_t len;        /* header and data, unpadded */
    int32_t level;
    int32_t type;
} mos_cmsghdr;

#define MOS_SOL_SOCKET 1
#define MOS_SCM_RIGHTS 1     /* data: int descriptors (AF_UNIX) */
#define MOS_SCM_CREDENTIALS 2 /* data: mos_ucred (AF_UNIX); sent: the sender's own ids */
#define MOS_SCM_MAX_FD 16    /* descriptors per message */

/* SYS_SETSOCKOPT / SYS_GETSOCKOPT: levels and options (Linux numbers) */
#define MOS_IPPROTO_TCP 6
#define MOS_IPPROTO_IPV6 41
#define MOS_SO_REUSEADDR 2   /* accepted; ports are reusable at once anyway */
#define MOS_SO_TYPE 3        /* get: MOS_SOCK_STREAM / MOS_SOCK_DGRAM */
#define MOS_SO_ERROR 4       /* get: pending error (positive errno), 0 if none */
#define MOS_SO_SNDBUF 7      /* accepted (fixed sizes) */
#define MOS_SO_RCVBUF 8
#define MOS_SO_KEEPALIVE 9   /* accepted, no keepalive probes */
#define MOS_SO_PASSCRED 16   /* AF_UNIX: 1 = recvmsg reports SCM_CREDENTIALS */
#define MOS_SO_PEERCRED 17   /* get, AF_UNIX: mos_ucred of the peer when it connected */
#define MOS_SO_RCVTIMEO 20   /* accepted, not applied (see mos_recvfrom_timeout) */
#define MOS_SO_SNDTIMEO 21
#define MOS_SO_ACCEPTCONN 30 /* get: 1 when listening */
#define MOS_SO_DOMAIN 39     /* get: the address family */
#define MOS_TCP_NODELAY 1    /* accepted: segments are sent at once anyway */
#define MOS_IPV6_V6ONLY 26   /* AF_INET6: 1 = IPv6 only, 0 = also IPv4 (the default) */
typedef struct {
    int32_t pid;
    uint32_t uid, gid;
} mos_ucred;
#define MOS_IOV_MAX 64

typedef struct {
    char name[8];
    uint8_t mac[6];
    uint8_t up;
    uint8_t dhcp;            /* configured by DHCP */
    uint32_t ip, netmask, gateway, dns;   /* network byte order */
    uint64_t rx_packets, tx_packets, rx_bytes, tx_bytes, rx_dropped;
    uint32_t mtu;
    uint32_t tcp_connections;
    uint32_t max_mtu;        /* the largest MTU the interface takes */
    uint32_t offloads;       /* MOS_NETIF_* */
} mos_netinfo;
#define MOS_NETIF_TX_CSUM 1  /* TCP/UDP checksums computed by the hardware on transmit */
#define MOS_NETIF_RX_CSUM 2  /* ... and checked by it on receive */

/* SYS_NET_INFO6 */
#define MOS_AF_INET6 10
#define MOS_IN6_LL_OK      0x01   /* link-local address usable (DAD done) */
#define MOS_IN6_GLOBAL_OK  0x02   /* SLAAC address usable */
#define MOS_IN6_ROUTER     0x04   /* a default router advertised itself */
#define MOS_IN6_DNS        0x08   /* a router advertised a DNS server */
#define MOS_IN6_DUPLICATE  0x10   /* DAD found an address in use by another host */
#define MOS_IN6_TENTATIVE  0x20   /* link-local address still being checked */
typedef struct {
    uint8_t link_local[16], global[16], router[16], dns[16];
    uint8_t prefix_len;
    uint8_t reserved[3];
    uint32_t flags;          /* MOS_IN6_* */
    uint32_t mtu;
} mos_netinfo6;

#define MOS_NETCFG_STATIC 0
#define MOS_NETCFG_DHCP 1
#define MOS_NETCFG_MTU 2     /* set the MTU (needs CAP_NET_ADMIN like the rest) */
typedef struct {
    uint32_t action;
    uint32_t ip, netmask, gateway, dns; /* network byte order (static) */
    uint32_t mtu;                       /* MOS_NETCFG_MTU */
} mos_netcfg;

#endif
