#ifndef _SYS_TIME_H
#define _SYS_TIME_H
#include <sys/types.h>
#include <mos/syscall.h>
struct timeval {
    time_t tv_sec;
    suseconds_t tv_usec;
};
struct itimerval {
    struct timeval it_interval, it_value;
};
#define ITIMER_REAL MOS_ITIMER_REAL   /* the only timer: SIGALRM, 1 ms resolution */
#ifdef __cplusplus
extern "C" {
#endif
int setitimer(int which, const struct itimerval* set, struct itimerval* old);
int getitimer(int which, struct itimerval* cur);
int gettimeofday(struct timeval* tv, void* tz);   /* whole seconds (CMOS clock) */
#ifdef __cplusplus
}
#endif
#endif
