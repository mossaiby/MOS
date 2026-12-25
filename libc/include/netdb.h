#ifndef _NETDB_H
#define _NETDB_H
#include <netinet/in.h>
#ifdef __cplusplus
extern "C" {
#endif
struct hostent {
    char* h_name;
    char** h_aliases;
    int h_addrtype;
    int h_length;
    char** h_addr_list;
};
#define h_addr h_addr_list[0]
struct addrinfo {
    int ai_flags, ai_family, ai_socktype, ai_protocol;
    socklen_t ai_addrlen;
    struct sockaddr* ai_addr;
    char* ai_canonname;
    struct addrinfo* ai_next;
};
#define AI_PASSIVE 0x01       /* node null: the "any" address instead of loopback */
#define AI_NUMERICHOST 0x04   /* node must be a numeric address */
#define EAI_FAMILY -6
#define EAI_NONAME -2
#define EAI_AGAIN -3
#define EAI_FAIL -4
#define EAI_MEMORY -10
/* getaddrinfo: numeric IPv4 and IPv6 addresses, and names: A and AAAA records. AF_UNSPEC
   lists the IPv4 addresses first, then the IPv6 ones; AF_INET6 falls back to the A records
   as IPv4-mapped addresses when a name has no AAAA record. */
/* DNS server: $MOS_DNS ("a.b.c.d[:port]", an IPv6 address or "[v6]:port") overrides the
   interface's DNS server (from DHCP, else one an IPv6 router advertised). */
struct hostent* gethostbyname(const char* name);
int getaddrinfo(const char* node, const char* service, const struct addrinfo* hints, struct addrinfo** res);
void freeaddrinfo(struct addrinfo* ai);
const char* gai_strerror(int err);
/* MOS: resolve an IPv4 address (network order) with an explicit server; returns 0 or -errno */
int mos_dns_resolve(const char* name, uint32_t server_be, uint16_t port, uint32_t* out_be, unsigned timeout_ms);
/* MOS: ask `server` for `type` records (1: A, 28: AAAA); up to `max` addresses of 4 or 16
   bytes go to out. Returns how many, or -errno (-ENOENT: the name has none) */
int mos_dns_query(const char* name, int type, const struct sockaddr* server, socklen_t slen, void* out, int max,
                  unsigned timeout_ms);
#ifdef __cplusplus
}
#endif
#endif
