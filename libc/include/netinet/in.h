#ifndef _NETINET_IN_H
#define _NETINET_IN_H
#include <stdint.h>
#include <sys/socket.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef uint32_t in_addr_t;
typedef uint16_t in_port_t;
struct in_addr {
    in_addr_t s_addr;
};
struct sockaddr_in {
    sa_family_t sin_family;
    in_port_t sin_port;
    struct in_addr sin_addr;
    uint8_t sin_zero[8];
};
#define INADDR_ANY ((in_addr_t)0)
#define INADDR_BROADCAST ((in_addr_t)0xFFFFFFFF)
#define INADDR_LOOPBACK ((in_addr_t)0x7F000001)
#define IPPROTO_IP 0
#define IPPROTO_TCP MOS_IPPROTO_TCP
#define IPPROTO_UDP 17
#define IPPROTO_IPV6 MOS_IPPROTO_IPV6
#define IPV6_V6ONLY MOS_IPV6_V6ONLY
#define INET_ADDRSTRLEN 16
#define INET6_ADDRSTRLEN 46
struct in6_addr {
    uint8_t s6_addr[16];
};
struct sockaddr_in6 {      /* AF_INET6 sockets; ::ffff:a.b.c.d reaches IPv4 */
    sa_family_t sin6_family;
    in_port_t sin6_port;
    uint32_t sin6_flowinfo;
    struct in6_addr sin6_addr;
    uint32_t sin6_scope_id;
};
#define IN6ADDR_ANY_INIT {{0}}
#define IN6ADDR_LOOPBACK_INIT {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}}
extern const struct in6_addr in6addr_any, in6addr_loopback;
#define IN6_IS_ADDR_UNSPECIFIED(a) __in6_is((a), 0)
#define IN6_IS_ADDR_LOOPBACK(a) __in6_is((a), 1)
#define IN6_IS_ADDR_V4MAPPED(a) \
    (((const uint32_t*)(a)->s6_addr)[0] == 0 && ((const uint32_t*)(a)->s6_addr)[1] == 0 && \
     (a)->s6_addr[8] == 0 && (a)->s6_addr[9] == 0 && (a)->s6_addr[10] == 0xFF && (a)->s6_addr[11] == 0xFF)
static inline int __in6_is(const struct in6_addr* a, int last) {
    for (int i = 0; i < 15; i++) if (a->s6_addr[i]) return 0;
    return a->s6_addr[15] == last;
}
#ifdef __TINYC__   /* no __builtin_bswap* */
static inline uint16_t htons(uint16_t v) { return (uint16_t)(v << 8 | v >> 8); }
static inline uint32_t htonl(uint32_t v) {
    return v << 24 | (v & 0xff00) << 8 | (v >> 8 & 0xff00) | v >> 24;
}
#else
static inline uint16_t htons(uint16_t v) { return __builtin_bswap16(v); }
static inline uint32_t htonl(uint32_t v) { return __builtin_bswap32(v); }
#endif
static inline uint16_t ntohs(uint16_t v) { return htons(v); }
static inline uint32_t ntohl(uint32_t v) { return htonl(v); }
#ifdef __cplusplus
}
#endif
#endif
