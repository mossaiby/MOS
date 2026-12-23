#ifndef _SYS_SELECT_H
#define _SYS_SELECT_H
#include <sys/time.h>
#define FD_SETSIZE 256
typedef struct {
    unsigned long fds_bits[FD_SETSIZE / 64];
} fd_set;
#define FD_ZERO(s)      do { for (int i_ = 0; i_ < FD_SETSIZE / 64; i_++) (s)->fds_bits[i_] = 0; } while (0)
#define FD_SET(fd, s)   ((void)((s)->fds_bits[(fd) / 64] |= 1UL << ((fd) % 64)))
#define FD_CLR(fd, s)   ((void)((s)->fds_bits[(fd) / 64] &= ~(1UL << ((fd) % 64))))
#define FD_ISSET(fd, s) (((s)->fds_bits[(fd) / 64] >> ((fd) % 64)) & 1)
#ifdef __cplusplus
extern "C" {
#endif
int select(int n, fd_set* rd, fd_set* wr, fd_set* ex, struct timeval* timeout);
#ifdef __cplusplus
}
#endif
#endif
