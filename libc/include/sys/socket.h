#ifndef _SYS_SOCKET_H
#define _SYS_SOCKET_H
#include <sys/types.h>
#include <mos/net.h>
#include <sys/uio.h>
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
#define MSG_CTRUNC MOS_MSG_CTRUNC
#define MSG_TRUNC MOS_MSG_TRUNC
#define MSG_CMSG_CLOEXEC MOS_MSG_CMSG_CLOEXEC
/* large enough for any address family MOS supports */
struct sockaddr_storage {
    sa_family_t ss_family;
    char __ss_data[126];
};
#define SOL_SOCKET MOS_SOL_SOCKET
#define SO_REUSEADDR MOS_SO_REUSEADDR
#define SO_TYPE MOS_SO_TYPE
#define SO_ERROR MOS_SO_ERROR
#define SO_SNDBUF MOS_SO_SNDBUF
#define SO_RCVBUF MOS_SO_RCVBUF
#define SO_KEEPALIVE MOS_SO_KEEPALIVE
#define SO_PASSCRED MOS_SO_PASSCRED
#define SO_PEERCRED MOS_SO_PEERCRED
#define SO_RCVTIMEO MOS_SO_RCVTIMEO
#define SO_SNDTIMEO MOS_SO_SNDTIMEO
#define SO_ACCEPTCONN MOS_SO_ACCEPTCONN
#define SO_DOMAIN MOS_SO_DOMAIN
/* SO_PEERCRED, SCM_CREDENTIALS */
struct ucred {
    pid_t pid;
    uid_t uid;
    gid_t gid;
};
#define SCM_RIGHTS MOS_SCM_RIGHTS
#define SCM_CREDENTIALS MOS_SCM_CREDENTIALS

struct msghdr {
    void* msg_name;
    socklen_t msg_namelen;
    struct iovec* msg_iov;
    size_t msg_iovlen;
    void* msg_control;
    size_t msg_controllen;
    int msg_flags;
};

#if defined(__arm__)
/* ILP32: the kernel's mos_cmsghdr layout (a 64-bit length; sendmsg clears the high half) */
struct cmsghdr {
    size_t cmsg_len;     /* header and data, unpadded */
    unsigned int __cmsg_len_hi;
    int cmsg_level;
    int cmsg_type;
};
#define CMSG_ALIGN(n) (((size_t)(n) + 7) & ~(size_t)7)
#else
struct cmsghdr {
    size_t cmsg_len;     /* header and data, unpadded */
    int cmsg_level;
    int cmsg_type;
};

#define CMSG_ALIGN(n) (((size_t)(n) + sizeof(size_t) - 1) & ~(sizeof(size_t) - 1))
#endif
#define CMSG_SPACE(n) (CMSG_ALIGN(sizeof(struct cmsghdr)) + CMSG_ALIGN(n))
#define CMSG_LEN(n) (CMSG_ALIGN(sizeof(struct cmsghdr)) + (n))
#define CMSG_DATA(c) ((unsigned char*)(c) + CMSG_ALIGN(sizeof(struct cmsghdr)))
#define CMSG_FIRSTHDR(m) \
    ((m)->msg_controllen >= sizeof(struct cmsghdr) ? (struct cmsghdr*)(m)->msg_control : (struct cmsghdr*)0)
#define CMSG_NXTHDR(m, c) __cmsg_nxthdr((m), (c))
static inline struct cmsghdr* __cmsg_nxthdr(struct msghdr* m, struct cmsghdr* c) {
    unsigned char* end = (unsigned char*)m->msg_control + m->msg_controllen;
    if (c->cmsg_len < sizeof(struct cmsghdr)) return (struct cmsghdr*)0;
    unsigned char* n = (unsigned char*)c + CMSG_ALIGN(c->cmsg_len);
    if (n + sizeof(struct cmsghdr) > end || n + CMSG_ALIGN(((struct cmsghdr*)n)->cmsg_len) > end)
        return (struct cmsghdr*)0;
    return (struct cmsghdr*)n;
}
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
ssize_t sendmsg(int fd, const struct msghdr* msg, int flags);
ssize_t recvmsg(int fd, struct msghdr* msg, int flags);
int setsockopt(int fd, int level, int opt, const void* val, socklen_t len);
int getsockopt(int fd, int level, int opt, void* val, socklen_t* len);
/* MOS extension: recvfrom with a timeout in milliseconds (UDP), 0 = forever */
ssize_t mos_recvfrom_timeout(int fd, void* buf, size_t len, struct sockaddr* addr, unsigned timeout_ms);
#ifdef __cplusplus
}
#endif
#endif
