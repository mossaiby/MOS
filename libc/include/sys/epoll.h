#ifndef _SYS_EPOLL_H
#define _SYS_EPOLL_H
#include <stdint.h>
#include <mos/syscall.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Level-triggered by default. EPOLLET reports an entry once per wake-up of its object (new data,
   a connection, room to write, a hang-up), so read or write until EAGAIN. Closing a descriptor
   removes it. */
#define EPOLLIN MOS_EPOLLIN
#define EPOLLPRI MOS_EPOLLPRI
#define EPOLLOUT MOS_EPOLLOUT
#define EPOLLERR MOS_EPOLLERR
#define EPOLLHUP MOS_EPOLLHUP
#define EPOLLRDHUP MOS_EPOLLRDHUP
#define EPOLLONESHOT MOS_EPOLLONESHOT
#define EPOLLET MOS_EPOLLET
#define EPOLLRDNORM EPOLLIN
#define EPOLLWRNORM EPOLLOUT
#define EPOLL_CTL_ADD MOS_EPOLL_CTL_ADD
#define EPOLL_CTL_DEL MOS_EPOLL_CTL_DEL
#define EPOLL_CTL_MOD MOS_EPOLL_CTL_MOD
#define EPOLL_CLOEXEC MOS_O_CLOEXEC
typedef union epoll_data {
    void* ptr;
    int fd;
    uint32_t u32;
    uint64_t u64;
} epoll_data_t;
struct epoll_event {
    uint32_t events;
    epoll_data_t data;
} __attribute__((packed));
int epoll_create(int size);
int epoll_create1(int flags);
int epoll_ctl(int epfd, int op, int fd, struct epoll_event* ev);
int epoll_wait(int epfd, struct epoll_event* events, int max, int timeout_ms);
#ifdef __cplusplus
}
#endif
#endif
