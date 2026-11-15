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
#define EAI_NONAME -2
#define EAI_AGAIN -3
#define EAI_FAIL -4
#define EAI_MEMORY -10
/* DNS server: $MOS_DNS ("a.b.c.d" or "a.b.c.d:port") overrides the interface's DNS server. */
struct hostent* gethostbyname(const char* name);
int getaddrinfo(const char* node, const char* service, const struct addrinfo* hints, struct addrinfo** res);
void freeaddrinfo(struct addrinfo* ai);
const char* gai_strerror(int err);
/* MOS: resolve an IPv4 address (network order) with an explicit server; returns 0 or -errno */
int mos_dns_resolve(const char* name, uint32_t server_be, uint16_t port, uint32_t* out_be, unsigned timeout_ms);
#ifdef __cplusplus
}
#endif
#endif
