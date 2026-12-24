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

typedef struct {
    char name[8];
    uint8_t mac[6];
    uint8_t up;
    uint8_t dhcp;            /* configured by DHCP */
    uint32_t ip, netmask, gateway, dns;   /* network byte order */
    uint64_t rx_packets, tx_packets, rx_bytes, tx_bytes, rx_dropped;
    uint32_t mtu;
    uint32_t tcp_connections;
} mos_netinfo;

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
typedef struct {
    uint32_t action;
    uint32_t ip, netmask, gateway, dns; /* network byte order (static) */
} mos_netcfg;

#endif
