#ifndef _POLL_H
#define _POLL_H
#include <mos/syscall.h>
#define POLLIN   MOS_POLLIN
#define POLLPRI  MOS_POLLPRI   /* never reported */
#define POLLOUT  MOS_POLLOUT
#define POLLERR  MOS_POLLERR
#define POLLHUP  MOS_POLLHUP
#define POLLNVAL MOS_POLLNVAL
struct pollfd {
    int fd;
    short events;
    short revents;
};
typedef unsigned long nfds_t;
#ifdef __cplusplus
extern "C" {
#endif
int poll(struct pollfd* fds, nfds_t n, int timeout_ms); /* at most MOS_POLL_MAX descriptors */
#ifdef __cplusplus
}
#endif
#endif
