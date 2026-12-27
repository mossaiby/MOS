/* Thin wrappers around MOS system calls (unistd, fcntl, stat, dirent, mos/mos.h). */
#include <unistd.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <dirent.h>
#include <signal.h>
#include <time.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <sys/ptrace.h>
#include <mos/mos.h>
#include <mos/usys.h>
#include "libc_internal.h"

#define R(x) __mos_ret(x)

ssize_t read(int fd, void* buf, size_t n) { return R(mos_syscall3(SYS_READ, fd, buf, n)); }
ssize_t write(int fd, const void* buf, size_t n) { return R(mos_syscall3(SYS_WRITE, fd, buf, n)); }
int close(int fd) { return (int)R(mos_syscall1(SYS_CLOSE, fd)); }
off_t lseek(int fd, off_t off, int whence) { return R(mos_syscall3(SYS_SEEK, fd, off, whence)); }
int dup2(int a, int b) { return (int)R(mos_syscall2(SYS_DUP2, a, b)); }
int pipe(int fds[2]) { return (int)R(mos_syscall1(SYS_PIPE, fds)); }
int unlink(const char* p) { return (int)R(mos_syscall1(SYS_UNLINK, p)); }
int rmdir(const char* p) { return (int)R(mos_syscall1(SYS_RMDIR, p)); }
int chdir(const char* p) { return (int)R(mos_syscall1(SYS_CHDIR, p)); }
int truncate(const char* p, off_t len) { return (int)R(mos_syscall2(SYS_TRUNCATE, p, len)); }
/* no system call truncates by descriptor */
int ftruncate(int fd, off_t len) {
    (void)fd;
    (void)len;
    errno = ENOSYS;
    return -1;
}
pid_t getpid(void) { return (pid_t)mos_syscall0(SYS_GETPID); }
pid_t getppid(void) { return (pid_t)mos_syscall0(SYS_GETPPID); }
int rename(const char* a, const char* b) { return (int)R(mos_syscall2(SYS_RENAME, a, b)); }
int remove(const char* p) {
    struct stat st;
    if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) return rmdir(p);
    return unlink(p);
}

char* getcwd(char* buf, size_t n) {
    long r = R(mos_syscall2(SYS_GETCWD, buf, n));
    return r < 0 ? 0 : buf;
}

int open(const char* path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    int mode = (flags & O_CREAT) ? va_arg(ap, int) : 0;
    va_end(ap);
    return (int)R(mos_syscall3(SYS_OPEN, path, flags, mode));
}

int mkdir(const char* path, mode_t mode) { return (int)R(mos_syscall2(SYS_MKDIR, path, mode)); }

static void conv_stat(const mos_stat* m, struct stat* st) {
    memset(st, 0, sizeof *st);
    st->st_ino = m->inode;
    st->st_size = (off_t)m->size;
    st->st_nlink = m->links;
    st->st_mtime = (time_t)m->mtime;
    st->st_ctime = (time_t)m->ctime;
    st->st_atime = (time_t)m->mtime;
    mode_t t = m->type == MOS_FT_DIR ? S_IFDIR : m->type == MOS_FT_DEV ? S_IFCHR : m->type == MOS_FT_PIPE ? S_IFIFO
             : m->type == MOS_FT_LINK ? S_IFLNK : S_IFREG;
    st->st_mode = t | (m->mode & 07777);
    st->st_uid = m->uid;
    st->st_gid = m->gid;
}

int stat(const char* path, struct stat* st) {
    mos_stat m;
    long r = R(mos_syscall2(SYS_STAT, path, &m));
    if (r < 0) return -1;
    conv_stat(&m, st);
    return 0;
}

int fstat(int fd, struct stat* st) {
    mos_stat m;
    long r = R(mos_syscall2(SYS_FSTAT, fd, &m));
    if (r < 0) return -1;
    conv_stat(&m, st);
    return 0;
}

int lstat(const char* path, struct stat* st) { return stat(path, st); }

static long pc_value(int name) {
    switch (name) {
    case _PC_LINK_MAX: return 127;
    case _PC_MAX_CANON: case _PC_MAX_INPUT: return 255;
    case _PC_NAME_MAX: return 255;
    case _PC_PATH_MAX: return 4096;
    case _PC_PIPE_BUF: return 4096;
    }
    errno = EINVAL;
    return -1;
}

long pathconf(const char* path, int name) { (void)path; return pc_value(name); }
long fpathconf(int fd, int name) { (void)fd; return pc_value(name); }

int isatty(int fd) {
    return mos_ioctl(fd, MOS_TTY_GET_RAW, 0) >= 0; /* other devices have no terminal ioctls */
}


unsigned sleep(unsigned s) {
    long end = mos_syscall0(SYS_UPTIME_MS) + (long)s * 1000;
    if (mos_syscall1(SYS_SLEEP_MS, (long)s * 1000) >= 0) return 0;
    long left = end - mos_syscall0(SYS_UPTIME_MS); /* a handler ran */
    return left > 0 ? (unsigned)((left + 999) / 1000) : 0;
}

int usleep(unsigned long us) {
    return (int)R(mos_syscall1(SYS_SLEEP_MS, (us + 999) / 1000));
}

/* ---- dirent */
struct DIR {
    int fd;
    int pos, count;
    mos_dirent buf[16];
    struct dirent cur;
};

DIR* opendir(const char* path) {
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return 0;
    DIR* d = (DIR*)calloc(1, sizeof(DIR));
    if (!d) { close(fd); errno = ENOMEM; return 0; }
    d->fd = fd;
    return d;
}

struct dirent* readdir(DIR* d) {
    if (d->pos >= d->count) {
        long n = mos_syscall3(SYS_READDIR, d->fd, d->buf, 16);
        if (n <= 0) return 0;
        d->count = (int)n;
        d->pos = 0;
    }
    mos_dirent* e = &d->buf[d->pos++];
    d->cur.d_ino = e->inode;
    d->cur.d_type = e->type == MOS_FT_DIR ? DT_DIR : e->type == MOS_FT_DEV ? DT_CHR : e->type == MOS_FT_LINK ? DT_LNK : DT_REG;
    strlcpy(d->cur.d_name, e->name, sizeof d->cur.d_name);
    return &d->cur;
}

int closedir(DIR* d) {
    close(d->fd);
    free(d);
    return 0;
}

/* ---- time */
clock_t clock(void) { return (clock_t)mos_syscall0(SYS_UPTIME_MS); }
time_t time(time_t* t) {
    time_t v = (time_t)mos_syscall0(SYS_CLOCK_REALTIME);
    if (t) *t = v;
    return v;
}
int clock_gettime(int clk, struct timespec* ts) {
    if (clk == CLOCK_REALTIME) {
        ts->tv_sec = (time_t)mos_syscall0(SYS_CLOCK_REALTIME);
        ts->tv_nsec = 0;
        return 0;
    }
    long ms = mos_syscall0(SYS_UPTIME_MS);
    ts->tv_sec = ms / 1000;
    ts->tv_nsec = (ms % 1000) * 1000000L;
    return 0;
}
int nanosleep(const struct timespec* req, struct timespec* rem) {
    long ms = req->tv_sec * 1000 + (req->tv_nsec + 999999) / 1000000;
    if (req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec > 999999999L) { errno = EINVAL; return -1; }
    long end = mos_syscall0(SYS_UPTIME_MS) + ms;
    long r = mos_syscall1(SYS_SLEEP_MS, ms);
    if (rem) {
        long left = r < 0 ? end - mos_syscall0(SYS_UPTIME_MS) : 0;
        if (left < 0) left = 0;
        rem->tv_sec = left / 1000;
        rem->tv_nsec = left % 1000 * 1000000L;
    }
    return (int)R(r);
}
struct tm* gmtime(const time_t* t) {
    static struct tm tm;
    long v = (long)*t;
    long days = v / 86400, rem = v % 86400;
    memset(&tm, 0, sizeof tm);
    tm.tm_sec = (int)(rem % 60);
    tm.tm_min = (int)(rem / 60 % 60);
    tm.tm_hour = (int)(rem / 3600);
    tm.tm_wday = (int)((days + 4) % 7);
    long z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
    long doe = z - era * 146097, yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    long m = mp < 10 ? mp + 3 : mp - 9;
    tm.tm_mday = (int)(doy - (153 * mp + 2) / 5 + 1);
    tm.tm_mon = (int)m - 1;
    tm.tm_year = (int)(yoe + era * 400 + (m <= 2)) - 1900;
    return &tm;
}
struct tm* localtime(const time_t* t) { return gmtime(t); }
static long days_from_civil(long y, long mo, long d) { /* mo 0..11 */
    long yy = mo < 2 ? y - 1 : y, era = (yy >= 0 ? yy : yy - 399) / 400, yoe = yy - era * 400;
    long mp = mo < 2 ? mo + 10 : mo - 2, doy = (153 * mp + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}
/* MOS keeps UTC as local time, so mktime is timegm. Out-of-range fields are normalised, and
 * tm_wday and tm_yday are filled in. */
time_t timegm(struct tm* tm) {
    long y = tm->tm_year + 1900L, mo = tm->tm_mon;
    y += mo / 12;
    mo %= 12;
    if (mo < 0) { mo += 12; y--; }
    long days = days_from_civil(y, mo, tm->tm_mday);
    time_t t = (time_t)(days * 86400L + tm->tm_hour * 3600L + tm->tm_min * 60L + tm->tm_sec);
    *tm = *gmtime(&t);
    tm->tm_yday = (int)(days_from_civil(tm->tm_year + 1900L, tm->tm_mon, tm->tm_mday) -
                        days_from_civil(tm->tm_year + 1900L, 0, 1));
    return t;
}
time_t mktime(struct tm* tm) { return timegm(tm); }
double difftime(time_t a, time_t b) { return (double)a - (double)b; }
size_t strftime(char* s, size_t max, const char* fmt, const struct tm* tm) {
    static const char* const wd[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char* const mn[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    size_t o = 0;
    for (; *fmt && o + 1 < max; fmt++) {
        if (*fmt != '%') { s[o++] = *fmt; continue; }
        fmt++;
        char tmp[32];
        tmp[0] = 0;
        switch (*fmt) {
        case 'Y': snprintf(tmp, sizeof tmp, "%d", tm->tm_year + 1900); break;
        case 'm': snprintf(tmp, sizeof tmp, "%02d", tm->tm_mon + 1); break;
        case 'd': snprintf(tmp, sizeof tmp, "%02d", tm->tm_mday); break;
        case 'H': snprintf(tmp, sizeof tmp, "%02d", tm->tm_hour); break;
        case 'M': snprintf(tmp, sizeof tmp, "%02d", tm->tm_min); break;
        case 'S': snprintf(tmp, sizeof tmp, "%02d", tm->tm_sec); break;
        case 'a': snprintf(tmp, sizeof tmp, "%s", wd[tm->tm_wday % 7]); break;
        case 'b': snprintf(tmp, sizeof tmp, "%s", mn[tm->tm_mon % 12]); break;
        case '%': tmp[0] = '%'; tmp[1] = 0; break;
        }
        for (char* q = tmp; *q && o + 1 < max; q++) s[o++] = *q;
    }
    s[o] = 0;
    return o;
}

/* ---- MOS API */
pid_t mos_spawn(const char* path, char* const argv[], char* const envp[], const int* stdio_fds, int flags) {
    return (pid_t)R(mos_syscall5(SYS_SPAWN, path, argv, envp ? envp : environ, flags, stdio_fds));
}
pid_t mos_spawn_group(const char* path, char* const argv[], char* const envp[], const int* stdio_fds, int flags,
                      pid_t pgid) {
    return (pid_t)R(__mos_syscall6(SYS_SPAWN, (long)path, (long)argv, (long)(envp ? envp : environ), flags, (long)stdio_fds, pgid));
}
pid_t waitpid(pid_t pid, int* status, int flags) { return (pid_t)R(mos_syscall3(SYS_WAITPID, pid, status, flags)); }
pid_t wait(int* status) { return waitpid(-1, status, 0); }
int mos_get_sysinfo(mos_sysinfo* i) { return (int)R(mos_syscall1(SYS_SYSINFO, i)); }
int mos_proc_list(mos_procinfo* out, int max) { return (int)R(mos_syscall2(SYS_PROC_LIST, out, max)); }
int mos_uname(mos_utsname* u) { return (int)R(mos_syscall1(SYS_UNAME, u)); }
long mos_uptime_ms(void) { return mos_syscall0(SYS_UPTIME_MS); }
int mos_thread_create(void (*fn)(void*), void* arg, void* stack_top) {
    return (int)R(mos_syscall3(SYS_THREAD_CREATE, fn, arg, stack_top));
}
int mos_thread_join(int tid, int* code) { return (int)R(mos_syscall2(SYS_THREAD_JOIN, tid, code)); }
int mos_gettid(void) { return (int)mos_syscall0(SYS_GETTID); }
void mos_yield(void) { mos_syscall0(SYS_YIELD); }
int sched_yield(void) { mos_syscall0(SYS_YIELD); return 0; }
int mos_sleep_ms(unsigned ms) { return (int)mos_syscall1(SYS_SLEEP_MS, ms); }
int mos_port_create(const char* name, unsigned cap) { return (int)R(mos_syscall2(SYS_PORT_CREATE, name, cap)); }
int mos_port_destroy(int port) { return (int)R(mos_syscall1(SYS_PORT_DESTROY, port)); }
int mos_port_lookup(const char* name) { return (int)R(mos_syscall1(SYS_PORT_LOOKUP, name)); }
int mos_port_send(int port, const void* msg, unsigned len) { return (int)R(mos_syscall3(SYS_PORT_SEND, port, msg, len)); }
int mos_port_recv(int port, void* buf, unsigned cap, unsigned timeout, mos_port_msg_info* info) {
    return (int)R(mos_syscall5(SYS_PORT_RECV, port, buf, cap, timeout, info));
}
int mos_shm_create(unsigned long size) { return (int)R(mos_syscall1(SYS_SHM_CREATE, size)); }
void* mos_shm_map(int shm, mos_map_info* info) {
    long r = R(mos_syscall2(SYS_SHM_MAP, shm, info));
    return r == -1 ? 0 : (void*)r;
}
int mos_shm_unmap(void* addr) { return (int)R(mos_syscall1(SYS_SHM_UNMAP, addr)); }
int mos_shm_grant(int shm, int pid) { return (int)R(mos_syscall2(SYS_SHM_GRANT, shm, pid)); }
int mos_shm_release(int shm) { return (int)R(mos_syscall1(SYS_SHM_RELEASE, shm)); }
int mos_fb_acquire(mos_map_info* info) { return (int)R(mos_syscall1(SYS_FB_ACQUIRE, info)); }
int mos_display_get_info(mos_display_info* info) { return (int)R(mos_syscall1(SYS_DISPLAY_INFO, info)); }
int mos_display_set_mode(unsigned w, unsigned h, mos_map_info* info) { return (int)R(mos_syscall3(SYS_DISPLAY_SET_MODE, w, h, info)); }
int mos_display_flush(const mos_rect* rects, int n) { return (int)R(mos_syscall2(SYS_DISPLAY_FLUSH, rects, n)); }
int mos_display_cursor(int op, long a, long b, long c) { return (int)R(mos_syscall4(SYS_DISPLAY_CURSOR, op, a, b, c)); }
int mos_acl_get(const char* path, mos_acl_entry* out, int max) { return (int)R(mos_syscall3(SYS_ACL_GET, path, out, max)); }
int mos_acl_set(const char* path, const mos_acl_entry* e, int n) { return (int)R(mos_syscall3(SYS_ACL_SET, path, e, n)); }
int mos_quotactl(int op, const char* path, mos_quota* q, int n) { return (int)R(mos_syscall4(SYS_QUOTACTL, op, path, q, n)); }
int mos_input_attach(int port) { return (int)R(mos_syscall1(SYS_INPUT_ATTACH, port)); }
int mos_proc_watch(int port) { return (int)R(mos_syscall1(SYS_PROC_WATCH, port)); }
int mos_set_affinity(int tid, unsigned long mask) { return (int)R(mos_syscall2(SYS_SET_AFFINITY, tid, mask)); }
int mos_get_affinity_mask(int tid, unsigned long* mask) { return (int)R(mos_syscall2(SYS_GET_AFFINITY, tid, mask)); }
long mos_get_affinity(int tid) {
    unsigned long mask;
    return mos_get_affinity_mask(tid, &mask) ? -1 : (long)mask;
}
int sched_getcpu(void) { return (int)mos_syscall0(SYS_GETCPU); }
ssize_t getrandom(void* buf, size_t len, unsigned flags) {
    size_t done = 0;
    while (done < len) {
        long r = mos_syscall3(SYS_GETRANDOM, (char*)buf + done, len - done, flags);
        if (r < 0) return R(r);
        done += (size_t)r;
    }
    return (ssize_t)done;
}
int mos_futex_wait(volatile int* a, int v, unsigned t) { return (int)mos_syscall3(SYS_FUTEX_WAIT, a, v, t); }
int mos_futex_wake(volatile int* a, int n) { return (int)mos_syscall2(SYS_FUTEX_WAKE, a, n); }
void* mos_mmap(size_t len, int prot) {
    long r = R(mos_syscall6(SYS_MMAP, 0, len, prot, 0, 0, 0));
    return r < 0 ? 0 : (void*)r;
}
int mos_munmap(void* p, size_t len) { return (int)R(mos_syscall2(SYS_MUNMAP, p, len)); }
void* mmap(void* addr, size_t len, int prot, int flags, int fd, off_t off) {
    long r = R(mos_syscall6(SYS_MMAP, addr, len, prot, flags, fd, off));
    return r < 0 ? MAP_FAILED : (void*)r;
}
int munmap(void* addr, size_t len) { return (int)R(mos_syscall2(SYS_MUNMAP, addr, len)); }
int msync(void* addr, size_t len, int flags) { return (int)R(mos_syscall3(SYS_MSYNC, addr, len, flags)); }
int mprotect(void* addr, size_t len, int prot) { return (int)R(mos_syscall3(SYS_MPROTECT, addr, len, prot)); }
int madvise(void* addr, size_t len, int advice) { return (int)R(mos_syscall3(SYS_MADVISE, addr, len, advice)); }
int posix_madvise(void* addr, size_t len, int advice) {
    long r = mos_syscall3(SYS_MADVISE, addr, len, advice);
    return r < 0 ? (int)-r : 0;
}
int fsync(int fd) { return (int)R(mos_syscall2(SYS_FSYNC, fd, 0)); }
int fdatasync(int fd) { return (int)R(mos_syscall2(SYS_FSYNC, fd, 1)); }
void sync(void) { mos_syscall0(SYS_SYNC); }
int mos_ioctl(int fd, unsigned long req, unsigned long arg) { return (int)R(mos_syscall3(SYS_IOCTL, fd, req, arg)); }
int mos_readdir(int fd, mos_dirent* out, int max) { return (int)R(mos_syscall3(SYS_READDIR, fd, out, max)); }
void mos_debug_log(const char* s) { mos_syscall1(SYS_DEBUG_LOG, s); }
int mos_poweroff(int code) { return (int)R(mos_syscall1(SYS_POWEROFF, code)); }
int mos_reboot(void) { return (int)R(mos_syscall0(SYS_REBOOT)); }
long mos_swapctl(int op, const void* arg, void* out) { return R(mos_syscall3(SYS_SWAPCTL, op, arg, out)); }
int mos_capctl(int op, int pid, void* arg) { return (int)R(mos_syscall3(SYS_CAPCTL, op, pid, arg)); }
int mos_cap_get(int pid, mos_caps* out) { return mos_capctl(MOS_CAP_GET, pid, out); }
int mos_cap_set(const mos_caps* in) { return mos_capctl(MOS_CAP_SET, 0, (void*)in); }
int mos_cap_bound_drop(uint64_t mask) { return mos_capctl(MOS_CAP_BOUND_DROP, 0, (void*)(uintptr_t)mask); }
int mos_cap_keep(int on) { return mos_capctl(MOS_CAP_KEEPCAPS, 0, (void*)(uintptr_t)on); }
static const char* const cap_names[MOS_CAP_LAST + 1] = {
    "chown", "dac_override", "dac_read_search", "fowner", "fsetid", "kill", "setgid", "setuid", "setpcap",
    0, "net_bind_service", 0, "net_admin", 0, 0, 0, 0, 0, 0, "sys_ptrace", 0, "sys_admin", "sys_boot", 0,
    "sys_resource"};
const char* mos_cap_name(int cap) { return cap >= 0 && cap <= MOS_CAP_LAST ? cap_names[cap] : 0; }
int mos_cap_from_name(const char* name) {
    if (!strncasecmp(name, "cap_", 4)) name += 4;
    for (int c = 0; c <= MOS_CAP_LAST; c++)
        if (cap_names[c] && !strcasecmp(name, cap_names[c])) return c;
    return -1;
}
long mos_klog(unsigned long from, char* buf, unsigned long len, unsigned long* next) {
    return (long)R(mos_syscall4(SYS_KLOG, from, buf, len, next));
}
int mos_set_tls(void* tp) { return (int)R(mos_syscall1(SYS_SET_TLS, tp)); }
int mos_pty_open(int fds[2]) { return (int)R(mos_syscall1(SYS_PTY_OPEN, fds)); }

/* ---- internal lock */
void __mos_lock_acquire(__mos_lock* l) {
    int c = __sync_val_compare_and_swap(&l->v, 0, 1);
    if (c == 0) return;
    do {
        if (c == 2 || __sync_val_compare_and_swap(&l->v, 1, 2) != 0) mos_futex_wait(&l->v, 2, 0);
    } while ((c = __sync_val_compare_and_swap(&l->v, 0, 2)) != 0);
}

void __mos_lock_release(__mos_lock* l) {
    if (__sync_fetch_and_sub(&l->v, 1) != 1) {
        l->v = 0;
        mos_futex_wake(&l->v, 1);
    }
}

/* readv/writev: one read or write per buffer; a short transfer ends the call */
ssize_t readv(int fd, const struct iovec* iov, int n) {
    if (n < 0 || n > IOV_MAX) { errno = EINVAL; return -1; }
    ssize_t total = 0;
    for (int i = 0; i < n; i++) {
        ssize_t r = read(fd, iov[i].iov_base, iov[i].iov_len);
        if (r < 0) return total ? total : -1;
        total += r;
        if ((size_t)r < iov[i].iov_len) break;
    }
    return total;
}

ssize_t writev(int fd, const struct iovec* iov, int n) {
    if (n < 0 || n > IOV_MAX) { errno = EINVAL; return -1; }
    ssize_t total = 0;
    for (int i = 0; i < n; i++) {
        ssize_t r = write(fd, iov[i].iov_base, iov[i].iov_len);
        if (r < 0) return total ? total : -1;
        total += r;
        if ((size_t)r < iov[i].iov_len) break;
    }
    return total;
}

long ptrace(int request, pid_t pid, void* addr, void* data) {
    if (request == MOS_PTRACE_PEEKDATA) { /* the kernel stores the word; the caller gets it back */
        uint64_t word = 0;
        long r = R(mos_syscall4(SYS_PTRACE, request, pid, addr, &word));
        if (r < 0) return -1;
        errno = 0;
        return (long)word;
    }
    return R(mos_syscall4(SYS_PTRACE, request, pid, addr, data));
}

char* asctime(const struct tm* tm) {
    static char buf[32];
    char wb[8];
    strftime(wb, sizeof wb, "%a %b", tm);
    snprintf(buf, sizeof buf, "%s %2d %02d:%02d:%02d %d\n", wb, tm->tm_mday, tm->tm_hour, tm->tm_min, tm->tm_sec,
             tm->tm_year + 1900);
    return buf;
}
char* ctime(const time_t* t) { return asctime(localtime(t)); }

/* No syscall sets a file's mode by descriptor or a file's times: both fail with ENOSYS. */
int fchmod(int fd, mode_t mode) { (void)fd; (void)mode; errno = ENOSYS; return -1; }
#include <utime.h>
int utime(const char* path, const struct utimbuf* times) { (void)path; (void)times; errno = ENOSYS; return -1; }
