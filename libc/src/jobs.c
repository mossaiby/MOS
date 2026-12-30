/* Process groups, sessions, terminal ioctls, timers, fcntl, poll and select. */
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <errno.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/time.h>
#include <time.h>
#include <mos/mos.h>
#include <mos/usys.h>
#include "libc_internal.h"

#define R(x) __mos_ret(x)

int setpgid(pid_t pid, pid_t pgid) { return (int)R(mos_syscall2(SYS_SETPGID, pid, pgid)); }
pid_t getpgid(pid_t pid) { return (pid_t)R(mos_syscall1(SYS_GETPGID, pid)); }
pid_t getpgrp(void) { return getpgid(0); }
pid_t setsid(void) { return (pid_t)R(mos_syscall0(SYS_SETSID)); }
pid_t getsid(pid_t pid) { return (pid_t)R(mos_syscall1(SYS_GETSID, pid)); }
int tcsetpgrp(int fd, pid_t pgid) { return mos_ioctl(fd, MOS_TTY_SET_FG, (unsigned long)pgid); }
pid_t tcgetpgrp(int fd) { return mos_ioctl(fd, MOS_TTY_GET_FG, 0); }

int ioctl(int fd, unsigned long req, ...) {
    va_list ap;
    va_start(ap, req);
    void* argp = va_arg(ap, void*);
    va_end(ap);
    switch (req) {
    case TIOCGWINSZ: {
        int r = mos_ioctl(fd, MOS_TTY_GET_WINSZ, 0);
        if (r < 0) return -1;
        struct winsize* w = argp;
        w->ws_row = (unsigned short)(r >> 16);
        w->ws_col = (unsigned short)r;
        w->ws_xpixel = w->ws_ypixel = 0;
        return 0;
    }
    case TIOCSWINSZ: {
        const struct winsize* w = argp;
        if (w->ws_row > 0x7fff) { errno = EINVAL; return -1; }
        return mos_ioctl(fd, MOS_TTY_SET_WINSZ, (unsigned long)w->ws_row << 16 | w->ws_col) < 0 ? -1 : 0;
    }
    case TIOCGPGRP: {
        pid_t p = tcgetpgrp(fd);
        if (p < 0) return -1;
        *(pid_t*)argp = p;
        return 0;
    }
    case TIOCSPGRP: return tcsetpgrp(fd, *(const pid_t*)argp);
    case TIOCSCTTY: return mos_ioctl(fd, MOS_TTY_SET_CTTY, 0);
    }
    return mos_ioctl(fd, req, (unsigned long)argp);
}

int killpg(pid_t pgid, int sig) {
    if (pgid <= 1) { errno = EINVAL; return -1; }
    return kill(-pgid, sig);
}

int fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    if (cmd == F_GETLK || cmd == F_SETLK || cmd == F_SETLKW) {
        struct flock* fl = va_arg(ap, struct flock*);
        va_end(ap);
        mos_flock m = {fl->l_type, fl->l_whence, 0, fl->l_start, fl->l_len};
        int r = (int)R(mos_syscall3(SYS_FCNTL, fd, cmd, &m));
        if (r == 0 && cmd == F_GETLK) {
            fl->l_type = m.type;
            fl->l_whence = m.whence;
            fl->l_start = (off_t)m.start;
            fl->l_len = (off_t)m.len;
            fl->l_pid = m.pid;
        }
        return r;
    }
    long arg = cmd == F_GETFD || cmd == F_GETFL ? 0 : va_arg(ap, int);
    va_end(ap);
    return (int)R(mos_syscall3(SYS_FCNTL, fd, cmd, arg));
}

int lockf(int fd, int cmd, off_t len) {
    struct flock fl = {F_WRLCK, SEEK_CUR, 0, len, 0};
    switch (cmd) {
    case F_ULOCK: fl.l_type = F_UNLCK; return fcntl(fd, F_SETLK, &fl);
    case F_LOCK: return fcntl(fd, F_SETLKW, &fl);
    case F_TLOCK: return fcntl(fd, F_SETLK, &fl);
    case F_TEST:
        fl.l_type = F_WRLCK;
        if (fcntl(fd, F_GETLK, &fl) < 0) return -1;
        if (fl.l_type == F_UNLCK || fl.l_pid == getpid()) return 0;
        errno = EACCES;
        return -1;
    }
    errno = EINVAL;
    return -1;
}
int dup(int fd) { return fcntl(fd, F_DUPFD, 0); }
int pipe2(int fds[2], int flags) { return (int)R(mos_syscall2(SYS_PIPE2, fds, flags)); }

/* ---- timers */
static uint64_t to_us(const struct timeval* t) { return (uint64_t)t->tv_sec * 1000000u + (uint64_t)t->tv_usec; }
static struct timeval from_us(uint64_t us) {
    struct timeval t = {(time_t)(us / 1000000u), (suseconds_t)(us % 1000000u)};
    return t;
}
static int bad_time(const struct timeval* t) { return t->tv_sec < 0 || t->tv_usec < 0 || t->tv_usec >= 1000000; }

int setitimer(int which, const struct itimerval* set, struct itimerval* old) {
    mos_itimer n, o;
    if (set) {
        if (bad_time(&set->it_value) || bad_time(&set->it_interval)) { errno = EINVAL; return -1; }
        n.value_us = to_us(&set->it_value);
        n.interval_us = to_us(&set->it_interval);
    }
    if (R(mos_syscall3(SYS_SETITIMER, which, set ? &n : 0, old ? &o : 0)) < 0) return -1;
    if (old) {
        old->it_value = from_us(o.value_us);
        old->it_interval = from_us(o.interval_us);
    }
    return 0;
}
int getitimer(int which, struct itimerval* cur) { return setitimer(which, 0, cur); }

unsigned alarm(unsigned seconds) {
    mos_itimer n = {0, (uint64_t)seconds * 1000000u}, o = {0, 0};
    mos_syscall3(SYS_SETITIMER, MOS_ITIMER_REAL, &n, &o);
    return (unsigned)((o.value_us + 999999u) / 1000000u);
}

int settimeofday(const struct timeval* tv, const void* tz) {
    (void)tz;
    struct timespec ts = { tv->tv_sec, 0 };
    return clock_settime(CLOCK_REALTIME, &ts);
}

int gettimeofday(struct timeval* tv, void* tz) {
    (void)tz;
    tv->tv_sec = time(0);
    tv->tv_usec = 0;
    return 0;
}

/* ---- poll, select */
int poll(struct pollfd* fds, nfds_t n, int timeout_ms) {
    return (int)R(mos_syscall3(SYS_POLL, fds, n, (long)timeout_ms));
}

int select(int n, fd_set* rd, fd_set* wr, fd_set* ex, struct timeval* timeout) {
    struct pollfd p[FD_SETSIZE];
    int k = 0, ready = 0;
    if (n < 0 || n > FD_SETSIZE || (timeout && bad_time(timeout))) { errno = EINVAL; return -1; }
    for (int fd = 0; fd < n; fd++) {
        short ev = 0;
        if (rd && FD_ISSET(fd, rd)) ev |= POLLIN;
        if (wr && FD_ISSET(fd, wr)) ev |= POLLOUT;
        if (ex && FD_ISSET(fd, ex)) ev |= POLLPRI;
        if (!ev) continue;
        p[k].fd = fd;
        p[k++].events = ev;
    }
    long ms = -1;
    if (timeout) {
        uint64_t v = (to_us(timeout) + 999) / 1000;
        ms = v > 0x7fffffff ? 0x7fffffff : (long)v;
    }
    if (poll(p, (nfds_t)k, (int)ms) < 0) return -1;
    for (int i = 0; i < k; i++)
        if (p[i].revents & POLLNVAL) { errno = EBADF; return -1; }
    if (rd) FD_ZERO(rd);
    if (wr) FD_ZERO(wr);
    if (ex) FD_ZERO(ex);
    for (int i = 0; i < k; i++) {
        short ev = p[i].events, re = p[i].revents;
        if ((ev & POLLIN) && (re & (POLLIN | POLLHUP | POLLERR))) { FD_SET(p[i].fd, rd); ready++; }
        if ((ev & POLLOUT) && (re & (POLLOUT | POLLERR | POLLHUP))) { FD_SET(p[i].fd, wr); ready++; }
    }
    return ready;
}
