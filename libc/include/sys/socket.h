#ifndef _SYS_SOCKET_H
#define _SYS_SOCKET_H
#include <sys/types.h>
#include <mos/net.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef uint32_t socklen_t;
typedef uint16_t sa_family_t;
struct sockaddr {
    sa_family_t sa_family;
    char sa_data[14];
};
#define AF_UNSPEC 0
#define AF_UNIX MOS_AF_UNIX
#define AF_LOCAL AF_UNIX
#define PF_UNIX AF_UNIX
#define PF_LOCAL AF_UNIX
#define AF_INET MOS_AF_INET
#define PF_INET AF_INET
#define AF_INET6 MOS_AF_INET6
#define PF_INET6 AF_INET6
#define SOCK_STREAM MOS_SOCK_STREAM
#define SOCK_DGRAM MOS_SOCK_DGRAM
#define SOCK_NONBLOCK MOS_SOCK_NONBLOCK
#define SOCK_CLOEXEC MOS_SOCK_CLOEXEC
#define SHUT_RD MOS_SHUT_RD
#define SHUT_WR MOS_SHUT_WR
#define SHUT_RDWR MOS_SHUT_RDWR
#define MSG_DONTWAIT MOS_MSG_DONTWAIT
#define MSG_PEEK MOS_MSG_PEEK
#define MSG_NOSIGNAL MOS_MSG_NOSIGNAL
/* large enough for any address family MOS supports */
struct sockaddr_storage {
    sa_family_t ss_family;
    char __ss_data[126];
};
#define SOL_SOCKET 1
#define SO_REUSEADDR 2
#define SO_RCVTIMEO 20
int socket(int domain, int type, int protocol);
int bind(int fd, const struct sockaddr* addr, socklen_t len);
int connect(int fd, const struct sockaddr* addr, socklen_t len);
int listen(int fd, int backlog);
int socketpair(int domain, int type, int protocol, int sv[2]);
int getsockname(int fd, struct sockaddr* addr, socklen_t* len);
int getpeername(int fd, struct sockaddr* addr, socklen_t* len);
int accept(int fd, struct sockaddr* addr, socklen_t* len);
ssize_t send(int fd, const void* buf, size_t len, int flags);
ssize_t recv(int fd, void* buf, size_t len, int flags);
ssize_t sendto(int fd, const void* buf, size_t len, int flags, const struct sockaddr* addr, socklen_t alen);
ssize_t recvfrom(int fd, void* buf, size_t len, int flags, struct sockaddr* addr, socklen_t* alen);
int shutdown(int fd, int how);
int setsockopt(int fd, int level, int opt, const void* val, socklen_t len);
/* MOS extension: recvfrom with a timeout in milliseconds (UDP), 0 = forever */
ssize_t mos_recvfrom_timeout(int fd, void* buf, size_t len, struct sockaddr* addr, unsigned timeout_ms);
#ifdef __cplusplus
}
#endif
#endif
