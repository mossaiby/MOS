/* MOS system call ABI (version 1). Shared by the kernel and the SDK.
 *
 * Invocation: `syscall` (or `int 0x80`), RAX = number,
 * arguments RDI, RSI, RDX, R10, R8, R9. Result in RAX; values in
 * [-4095, -1] are negated MOS_E* error codes. RCX and R11 are clobbered.
 * Numbers are stable: new calls are appended, never renumbered. */
#ifndef MOS_SYSCALL_H
#define MOS_SYSCALL_H

#include <stdint.h>

/* process / thread */
#define SYS_EXIT          0
#define SYS_WRITE         1
#define SYS_READ          2
#define SYS_OPEN          3
#define SYS_CLOSE         4
#define SYS_SEEK          5
#define SYS_STAT          6
#define SYS_FSTAT         7
#define SYS_MKDIR         8
#define SYS_RMDIR         9
#define SYS_UNLINK        10
#define SYS_RENAME        11
#define SYS_READDIR       12
#define SYS_CHDIR         13
#define SYS_GETCWD        14
#define SYS_SPAWN         15
#define SYS_WAITPID       16
#define SYS_GETPID        17
#define SYS_KILL          18   /* (pid, sig): sig 0 checks existence */
#define SYS_SLEEP_MS      19
#define SYS_YIELD         20
#define SYS_MMAP          21
#define SYS_MUNMAP        22
#define SYS_THREAD_CREATE 23
#define SYS_THREAD_EXIT   24
#define SYS_FUTEX_WAIT    25
#define SYS_FUTEX_WAKE    26
#define SYS_UPTIME_MS     27
#define SYS_SYSINFO       28
#define SYS_PROC_LIST     29
#define SYS_DUP2          30
#define SYS_PIPE          31
#define SYS_IOCTL         32
#define SYS_THREAD_JOIN   33
#define SYS_GETPPID       34
#define SYS_UNAME         35
#define SYS_GETTID        36
#define SYS_TRUNCATE      37
#define SYS_DEBUG_LOG     38
#define SYS_POWEROFF      39
/* GUI (window system) */
/* 40-44, 47, 49, 50: retired (kernel window system, replaced by the user-space compositor) */
#define SYS_SCREEN_INFO   45   /* (mos_screen_info*): framebuffer size */
#define SYS_GET_FONT      46   /* (buf, 4096): the 8x16 bitmap font */
#define SYS_SET_TLS       48   /* set FS base of calling thread */
#define SYS_PTY_OPEN      51   /* fds[0] = master, fds[1] = slave (a terminal) */
#define SYS_CLOCK_REALTIME 52  /* seconds since the Unix epoch (CMOS RTC based) */
#define SYS_FORK          53   /* copy-on-write duplicate of the calling process (calling thread only) */
#define SYS_EXECVE        54   /* (path, argv, envp): replace the process image; single-threaded callers */
#define SYS_SIGACTION     55   /* (sig, const mos_sigaction* act, mos_sigaction* old) */
#define SYS_SIGPROCMASK   56   /* (how, const uint64_t* set, uint64_t* old) */
#define SYS_SIGRETURN     57   /* return from a signal handler (used by the libc restorer only) */
#define SYS_SIGPENDING    58   /* (uint64_t* set) */
#define SYS_SIGSUSPEND    59   /* (uint64_t mask): wait for a signal with a temporary mask */
/* networking */
#define SYS_SOCKET        60
#define SYS_BIND          61
#define SYS_CONNECT       62
#define SYS_LISTEN        63
#define SYS_ACCEPT        64
#define SYS_SENDTO        65
#define SYS_RECVFROM      66
#define SYS_NET_INFO      67
#define SYS_NET_CONFIG    68
#define SYS_DNS_RESOLVE   69
#define SYS_PING          70
#define SYS_SOCK_SHUTDOWN 71
#define SYS_SET_AFFINITY  72   /* (tid or 0, mask): CPUs the thread may run on */
#define SYS_GET_AFFINITY  73   /* (tid or 0) -> mask */
#define SYS_GETCPU        74   /* -> CPU the caller runs on */
#define SYS_GETRANDOM     75   /* (buf, len, flags) -> bytes (kernel RNG: RDRAND or TSC-seeded) */
/* IPC (mos/ipc.h) */
#define SYS_PORT_CREATE   76   /* (name or 0, capacity bytes) -> port id */
#define SYS_PORT_DESTROY  77   /* (id) */
#define SYS_PORT_LOOKUP   78   /* (name) -> port id */
#define SYS_PORT_SEND     79   /* (id, msg, len) */
#define SYS_PORT_RECV     80   /* (id, buf, cap, timeout_ms, mos_port_msg_info*) -> len */
#define SYS_SHM_CREATE    81   /* (size) -> shm id */
#define SYS_SHM_MAP       82   /* (id, mos_map_info*) -> address */
#define SYS_SHM_UNMAP     83   /* (address) */
#define SYS_SHM_GRANT     84   /* (id, pid): allow pid to map it */
#define SYS_SHM_RELEASE   85   /* (id): creator gives up its handle */
#define SYS_FB_ACQUIRE    86   /* (mos_map_info*): exclusive framebuffer mapping */
#define SYS_INPUT_ATTACH  87   /* (port): keyboard/mouse events become MOS_KMSG_* messages */
#define SYS_PROC_WATCH    88   /* (port): MOS_KMSG_PROC_EXIT for every exiting process */
/* users and permissions */
#define SYS_GETCRED       89   /* (mos_cred*) */
#define SYS_SETUID        90   /* (uid) */
#define SYS_SETGID        91   /* (gid) */
#define SYS_SETGROUPS     92   /* (n, const uint32_t* gids): root only */
#define SYS_CHMOD         93   /* (path, mode) */
#define SYS_CHOWN         94   /* (path, uid, gid): -1 keeps a value */
#define SYS_UMASK         95   /* (mask) -> old mask */
#define SYS_ACCESS        96   /* (path, MOS_R_OK|MOS_W_OK|MOS_X_OK or 0) with the real ids */
#define SYS_KLOG          97   /* (from, buf, len, uint64_t* next) -> bytes of the kernel log ring */
/* process groups, sessions, timers, descriptors */
#define SYS_SETPGID       98   /* (pid or 0, pgid or 0) */
#define SYS_GETPGID       99   /* (pid or 0) */
#define SYS_SETSID        100  /* new session and process group; -> sid */
#define SYS_GETSID        101  /* (pid or 0) */
#define SYS_SETITIMER     102  /* (MOS_ITIMER_REAL, const mos_itimer* new or 0, mos_itimer* old or 0) */
#define SYS_POLL          103  /* (mos_pollfd*, n, int timeout_ms; negative = forever) -> ready count */
#define SYS_FCNTL         104  /* (fd, MOS_F_*, arg) */
#define SYS_PIPE2         105  /* (int fds[2], MOS_O_CLOEXEC | MOS_O_NONBLOCK) */
#define SYS_MSYNC         106  /* (addr, len, flags): write back MAP_SHARED file pages */
#define SYS_SOCKETPAIR    107  /* (domain, type, int sv[2]) */
#define SYS_SOCKNAME      108  /* (fd, addr, socklen_t* len, peer): getsockname / getpeername */
#define SYS_EPOLL_CREATE  109  /* (MOS_O_CLOEXEC or 0) */
#define SYS_EPOLL_CTL     110  /* (epfd, op, fd, mos_epoll_event*) */
#define SYS_EPOLL_WAIT    111  /* (epfd, mos_epoll_event*, max, timeout_ms; -1 forever) */
#define SYS_REBOOT        112  /* () root or wheel: sync, then reset the machine */
#define SYS_PING6         113  /* (const uint8_t addr[16], seq, timeout_ms, uint32_t* rtt_ms) */
#define SYS_NET_INFO6     114  /* (mos_netinfo6*) IPv6 state of the default interface */
#define SYS_SYNC          115  /* () write every file system's cached data to its disk */
#define SYS_FSYNC         116  /* (fd, datasync): the file's data (and metadata) on disk; pipes/sockets EINVAL */
#define SYS_SIGALTSTACK   117  /* (const mos_stack* new, mos_stack* old) */
#define SYS_SENDMSG       118  /* (fd, mos_msghdr*, flags) */
#define SYS_RECVMSG       119  /* (fd, mos_msghdr*, flags) */
#define SYS_SETSOCKOPT    120  /* (fd, level, name, const void* value, len) */
#define SYS_GETSOCKOPT    121  /* (fd, level, name, void* value, uint32_t* len) */
#define SYS_PTRACE        122  /* (MOS_PTRACE_*, pid, addr, data): debugging, see below */
#define SYS_MPROTECT      123  /* (addr, len, MOS_PROT_*): change an mmap range's protection */
#define SYS_MADVISE       124  /* (addr, len, MOS_MADV_*) */
#define SYS_DISPLAY_INFO  125  /* (mos_display_info*): driver, mode, modes */
#define SYS_DISPLAY_SET_MODE 126 /* (w, h, mos_map_info*): root. The framebuffer's owner gets its new
                                    mapping in *info (the old one is gone); anyone else: the owner is
                                    sent MOS_KMSG_DISPLAY and 1 is returned */
#define SYS_DISPLAY_FLUSH 127  /* (const mos_rect*, n): owner; show these changed areas */
#define SYS_DISPLAY_CURSOR 128 /* (MOS_CURSOR_*, a, b, c): owner; hardware mouse pointer */
#define SYS_ACL_GET       129  /* (path, mos_acl_entry* out, max): the access control list; entries,
                                  -ERANGE if more than max, -EOPNOTSUPP off MOSFS */
#define SYS_ACL_SET       130  /* (path, const mos_acl_entry*, n): owner or root; replaces the list */
#define SYS_SWAPCTL       131  /* (MOS_SWAP_*, arg, out): swap space, see mos_swapinfo */
#define SYS_SIGQUEUE      132  /* (pid, sig, value): queue a signal with a value (SI_QUEUE) */
#define SYS_SIGTIMEDWAIT  133  /* (const uint64_t* set, mos_siginfo* out, timeout_ms; -1 forever)
                                  -> signal taken from the pending set; EAGAIN on timeout */
#define SYS_CAPCTL        134  /* (MOS_CAP_*, pid, arg): capabilities, see mos_caps */
#define SYS_QUOTACTL      135  /* (MOS_QUOTA_*, path, mos_quota*, n): disk quotas, see mos_quota */
#define SYS_FTRUNCATE     136  /* (fd, len): truncate or extend a file open for writing */
#define SYS_FCHMOD        137  /* (fd, mode): chmod of an open file */
#define SYS_UTIME         138  /* (path, const uint64_t times[2] or 0): access and modification times
                                  (seconds since the epoch); 0 sets both to now */
#define SYS_FUTIME        139  /* (fd, const uint64_t times[2] or 0): SYS_UTIME of an open file */
#define SYS_PREAD         140  /* (fd, buf, n, off): read at off without moving the file offset */
#define SYS_PWRITE        141  /* (fd, buf, n, off): write at off (O_APPEND ignored), offset kept */
#define SYS_DISPLAY_READ  142  /* (uint32_t* buf, len, uint32_t wh[2]): root; copy the screen's pixels
                                  (0x00RRGGBB, rows of width) into buf; wh gets width and height;
                                  -ERANGE if len is short */
#define SYS_DISPLAY_BRIGHTNESS 143 /* (level): the backlight in percent (1..100); -1 only reads it.
                                  Returns the level; -ENODEV without a backlight control */
#define SYS_CLOCK_SET     144 /* (seconds since the epoch): sets the wall clock; needs SYS_ADMIN.
                                  Written to the hardware clock only on the LT29i */
#define SYS_COUNT         145

/* error codes (returned negated) */
#define MOS_EPERM    1
#define MOS_ENOENT   2
#define MOS_ESRCH    3
#define MOS_EINTR    4
#define MOS_EIO      5
#define MOS_E2BIG    7
#define MOS_ENOEXEC  8
#define MOS_EBADF    9
#define MOS_ECHILD   10
#define MOS_EAGAIN   11
#define MOS_ENOMEM   12
#define MOS_EACCES   13
#define MOS_EFAULT   14
#define MOS_EBUSY    16
#define MOS_EEXIST   17
#define MOS_EXDEV    18
#define MOS_ENODEV   19
#define MOS_ENOTDIR  20
#define MOS_EISDIR   21
#define MOS_EINVAL   22
#define MOS_ENFILE   23
#define MOS_EMFILE   24
#define MOS_ENOTTY   25
#define MOS_ETXTBSY  26
#define MOS_EFBIG    27
#define MOS_ENOSPC   28
#define MOS_ESPIPE   29
#define MOS_EROFS    30
#define MOS_EPIPE    32
#define MOS_ERANGE   34
#define MOS_EDEADLK  35
#define MOS_ENAMETOOLONG 36
#define MOS_ENOLCK   37
#define MOS_ENOSYS   38
#define MOS_ENOTEMPTY 39
#define MOS_ENOTSOCK 88
#define MOS_EMSGSIZE 90
#define MOS_EPROTOTYPE 91
#define MOS_ENOPROTOOPT 92
#define MOS_EOPNOTSUPP 95
#define MOS_EAFNOSUPPORT 97
#define MOS_EADDRINUSE 98
#define MOS_EADDRNOTAVAIL 99
#define MOS_ENETUNREACH 101
#define MOS_ECONNRESET 104
#define MOS_EISCONN 106
#define MOS_ENOTCONN 107
#define MOS_ETOOMANYREFS 109
#define MOS_ETIMEDOUT 110
#define MOS_ECONNREFUSED 111
#define MOS_EHOSTUNREACH 113
#define MOS_EALREADY 114
#define MOS_EINPROGRESS 115
#define MOS_EDQUOT 122

/* open flags */
#define MOS_O_RDONLY  0x0
#define MOS_O_WRONLY  0x1
#define MOS_O_RDWR    0x2
#define MOS_O_ACCMODE 0x3
#define MOS_O_CREAT   0x40
#define MOS_O_EXCL    0x80
#define MOS_O_TRUNC   0x200
#define MOS_O_APPEND  0x400
#define MOS_O_NONBLOCK 0x800
#define MOS_O_DIRECTORY 0x10000
#define MOS_O_CLOEXEC 0x80000    /* descriptor flag: closed by execve */

/* fcntl commands */
#define MOS_F_DUPFD  0
#define MOS_F_GETFD  1
#define MOS_F_SETFD  2
#define MOS_F_GETFL  3
#define MOS_F_SETFL  4           /* changes MOS_O_NONBLOCK and MOS_O_APPEND only */
#define MOS_F_DUPFD_CLOEXEC 1030
#define MOS_F_GETLK  5           /* record locks: arg is a mos_flock* */
#define MOS_F_SETLK  6
#define MOS_F_SETLKW 7
#define MOS_F_RDLCK  0
#define MOS_F_WRLCK  1
#define MOS_F_UNLCK  2
typedef struct {
    int16_t type, whence;    /* MOS_F_*LCK; 0 start, 1 current offset, 2 end of file */
    int32_t pid;             /* F_GETLK: the holder of a conflicting lock */
    int64_t start, len;      /* len 0: to the end of the file, however long; < 0: before start */
} mos_flock;
#define MOS_FD_CLOEXEC 1

/* poll */
#define MOS_POLLIN   0x001
#define MOS_POLLPRI  0x002       /* never reported */
#define MOS_POLLOUT  0x004
#define MOS_POLLERR  0x008       /* always reported, like HUP and NVAL */
#define MOS_POLLHUP  0x010
#define MOS_POLLNVAL 0x020
#define MOS_POLL_MAX 256         /* descriptors per call */

/* epoll */
#define MOS_EPOLLIN      0x001
#define MOS_EPOLLPRI     0x002
#define MOS_EPOLLOUT     0x004
#define MOS_EPOLLERR     0x008
#define MOS_EPOLLHUP     0x010
#define MOS_EPOLLRDHUP   0x2000
#define MOS_EPOLLONESHOT (1u << 30)
#define MOS_EPOLLET      (1u << 31)
#define MOS_EPOLL_CTL_ADD 1
#define MOS_EPOLL_CTL_DEL 2
#define MOS_EPOLL_CTL_MOD 3
typedef struct __attribute__((packed)) {
    uint32_t events;
    uint64_t data;
} mos_epoll_event;
typedef struct {
    int32_t fd;                  /* negative: entry ignored */
    int16_t events;
    int16_t revents;
} mos_pollfd;

/* interval timers */
#define MOS_ITIMER_REAL 0        /* SIGALRM; wall-clock, 1 ms resolution */
typedef struct {
    uint64_t interval_us;        /* 0: one shot */
    uint64_t value_us;           /* time to the next expiry; 0 disarms */
} mos_itimer;

/* mmap prot / flags */
#define MOS_PROT_NONE  0
#define MOS_PROT_READ  1
#define MOS_PROT_WRITE 2
#define MOS_PROT_EXEC  4
#define MOS_MAP_SHARED    0x01  /* file pages: changes are written back to the file */
#define MOS_MAP_PRIVATE   0x02  /* file pages: a private copy */
#define MOS_MAP_FIXED     0x10  /* exactly at addr (inside the mmap area), replacing what is there */
#define MOS_MAP_ANONYMOUS 0x20  /* zeroed memory, no file (also when flags are 0) */
#define MOS_MAP_POPULATE  0x8000 /* fill every page now instead of on first touch */
#define MOS_MADV_NORMAL     0
#define MOS_MADV_RANDOM     1
#define MOS_MADV_SEQUENTIAL 2
#define MOS_MADV_WILLNEED   3  /* fill the pages now */
#define MOS_MADV_DONTNEED   4  /* drop the pages: the next touch gives zeros or the file's data */
#define MOS_MS_ASYNC      1
#define MOS_MS_INVALIDATE 2
#define MOS_MS_SYNC       4

/* auxiliary vector entries passed on the initial stack */
#define MOS_AT_NULL  0
#define MOS_AT_PHDR  3
#define MOS_AT_PHENT 4
#define MOS_AT_PHNUM 5
#define MOS_AT_PAGESZ 6
#define MOS_AT_BASE  7           /* load bias of a PIE image (0 for a fixed-address one) */
#define MOS_AT_ENTRY 9

/* waitpid flags */
#define MOS_WNOHANG 1
#define MOS_WUNTRACED 2          /* also report stopped children */
#define MOS_WCONTINUED 8         /* also report continued children */

/* Wait status (as returned by waitpid): POSIX layout.
 * exited normally: (code & 0xff) << 8; terminated by a signal: signal number (1..127);
 * stopped: (signal << 8) | 0x7f; continued: 0xffff. */
#define MOS_WSTATUS_EXIT(code) (((code) & 0xff) << 8)
#define MOS_WSTATUS_STOP(sig)  (((sig) << 8) | 0x7f)
#define MOS_WSTATUS_CONT       0xffff

/* SYS_PTRACE requests (Linux numbering). A tracee stops when a signal is about to be
 * delivered to it, when it hits a breakpoint or finishes a single step (SIGTRAP), and right
 * after a successful execve (SIGTRAP); its tracer sees the stop through waitpid (with or
 * without WUNTRACED) and then inspects and resumes it. All requests but TRACEME, ATTACH and
 * KILL need the tracee to be stopped. The registers are those of the thread that stopped. */
#define MOS_PTRACE_TRACEME    0   /* the parent becomes the tracer */
#define MOS_PTRACE_PEEKDATA   2   /* addr: tracee address; data: uint64_t* that receives the word */
#define MOS_PTRACE_POKEDATA   5   /* addr: tracee address; data: the word to store (also into code) */
#define MOS_PTRACE_CONT       7   /* data: signal to deliver (0: none) */
#define MOS_PTRACE_KILL       8
#define MOS_PTRACE_SINGLESTEP 9   /* like CONT, stopping again after one instruction */
#define MOS_PTRACE_GETREGS    12  /* data: mos_regs* */
#define MOS_PTRACE_SETREGS    13  /* data: const mos_regs* */
#define MOS_PTRACE_ATTACH     16  /* trace pid (same user or root); it is sent SIGSTOP */
#define MOS_PTRACE_DETACH     17  /* data: signal to deliver; the process runs on untraced */
#define MOS_PTRACE_GETSIGINFO 0x4202 /* data: mos_siginfo* of the signal that stopped it */
#define MOS_PTRACE_SETWATCH   0x4280 /* addr: slot (0..MOS_WATCH_SLOTS-1); data: const mos_watch*:
                                      * a hardware watchpoint for all threads of the tracee; it
                                      * stops with SIGTRAP, si_code MOS_TRAP_HWBKPT, si_addr the
                                      * watched address and si_errno the slot, after the access */

/* MOS_PTRACE_SETWATCH: len 1, 2, 4 or 8 bytes at an address aligned to len; type
 * MOS_WATCH_OFF clears the slot. Cleared on exec and when the tracer detaches. */
#define MOS_WATCH_SLOTS 4
#define MOS_WATCH_OFF   0
#define MOS_WATCH_WRITE 1   /* stores */
#define MOS_WATCH_RW    3   /* loads and stores */
typedef struct {
    uint64_t addr;
    uint32_t len;
    uint32_t type;
} mos_watch;

/* Signals (Linux numbering). */
#define MOS_SIGHUP    1
#define MOS_SIGINT    2
#define MOS_SIGQUIT   3
#define MOS_SIGILL    4
#define MOS_SIGTRAP   5
#define MOS_SIGABRT   6
#define MOS_SIGBUS    7
#define MOS_SIGFPE    8
#define MOS_SIGKILL   9
#define MOS_SIGUSR1   10
#define MOS_SIGSEGV   11
#define MOS_SIGUSR2   12
#define MOS_SIGPIPE   13
#define MOS_SIGALRM   14
#define MOS_SIGTERM   15
#define MOS_SIGSTKFLT 16
#define MOS_SIGCHLD   17
#define MOS_SIGCONT   18
#define MOS_SIGSTOP   19
#define MOS_SIGTSTP   20
#define MOS_SIGTTIN   21
#define MOS_SIGTTOU   22
#define MOS_SIGURG    23
#define MOS_SIGXCPU   24
#define MOS_SIGXFSZ   25
#define MOS_SIGVTALRM 26
#define MOS_SIGPROF   27
#define MOS_SIGWINCH  28
#define MOS_SIGIO     29
#define MOS_SIGPWR    30
#define MOS_SIGSYS    31
#define MOS_SIGRTMIN  32   /* real-time signals 32..64: queued, each with its own siginfo */
#define MOS_SIGRTMAX  64
#define MOS_NSIG      65   /* valid signals: 1 .. MOS_NSIG-1; bit (sig - 1) of a 64-bit mask */
#define MOS_SIGQUEUE_MAX 64 /* queued real-time signals per process (more: EAGAIN) */

#define MOS_SIG_DFL   0
#define MOS_SIG_IGN   1

/* mos_sigaction.flags */
#define MOS_SA_NOCLDSTOP 0x00000001
#define MOS_SA_SIGINFO   0x00000004
#define MOS_SA_RESTORER  0x04000000
#define MOS_SA_ONSTACK   0x08000000
#define MOS_SA_RESTART   0x10000000   /* interrupted read/write/wait... calls resume after the handler */
#define MOS_SA_NODEFER   0x40000000
#define MOS_SA_RESETHAND 0x80000000

/* sigaltstack: mos_stack.flags */
#define MOS_SS_ONSTACK    1   /* reported: the thread is running on the alternate stack */
#define MOS_SS_DISABLE    2
#define MOS_MINSIGSTKSZ   2048
#define MOS_SIGSTKSZ      8192

typedef struct {
    uint64_t sp;         /* lowest address of the alternate signal stack */
    int32_t flags;
    int32_t pad;
    uint64_t size;
} mos_stack;

/* sigprocmask how */
#define MOS_SIG_BLOCK   0
#define MOS_SIG_UNBLOCK 1
#define MOS_SIG_SETMASK 2

typedef struct {
    uint64_t handler;    /* MOS_SIG_DFL, MOS_SIG_IGN or a function address */
    uint64_t flags;
    uint64_t mask;       /* bit (sig - 1): additionally blocked while the handler runs */
    uint64_t restorer;   /* code that issues SYS_SIGRETURN (required for handlers) */
} mos_sigaction;

/* siginfo si_code values */
#define MOS_SI_USER   0      /* kill() */
#define MOS_SI_QUEUE  (-1)   /* sigqueue(): si_value carries the sender's value */
#define MOS_SI_KERNEL 0x80   /* generated by the kernel (fault, SIGCHLD, SIGPIPE, ^C) */
#define MOS_TRAP_HWBKPT 4    /* SIGTRAP: a hardware watchpoint (MOS_PTRACE_SETWATCH) */

typedef struct {
    int32_t si_signo;
    int32_t si_errno;
    int32_t si_code;
    int32_t si_pid;      /* sender (kill) or child (SIGCHLD) */
    uint64_t si_addr;    /* faulting address (SIGSEGV/SIGBUS/SIGFPE/SIGILL) */
    int32_t si_status;   /* SIGCHLD: wait status */
    uint32_t si_uid;     /* sender's real user id (kill, sigqueue) */
    uint64_t si_value;   /* sigqueue: the value (union sigval) */
    uint64_t reserved;   /* keeps mos_ucontext a multiple of 16 bytes */
} mos_siginfo;

/* Signal frame pushed on the user stack: handler(signo, &info, &uc) is entered with
 * [rsp] = restorer (return address). When the handler returns into the restorer, rsp
 * points at uc; SYS_SIGRETURN restores everything from it. */
#if defined(__aarch64__)
/* AArch64: handler(signo, &info, &uc) is entered with x30 = restorer and sp = &uc; the
 * restorer runs with sp still at uc. */
typedef struct {
    uint64_t x[31];
    uint64_t sp, pc, pstate;
    uint64_t mask;       /* signal mask to restore */
    uint64_t pad;
    uint8_t fpstate[528];  /* q0..q31, fpsr, fpcr; 16-byte aligned */
    mos_siginfo info;
} mos_ucontext;
#elif defined(__arm__)
/* ARMv7: handler(signo, &info, &uc) is entered with lr = restorer and sp = &uc; the restorer
 * runs with sp still at uc. */
typedef struct {
    uint32_t r[16];      /* r0..r12, sp, lr, pc */
    uint32_t cpsr, pad0;
    uint64_t mask;       /* signal mask to restore */
    uint64_t pad[2];
    uint8_t fpstate[272];  /* d0..d31, fpscr; 16-byte aligned */
    mos_siginfo info;
} mos_ucontext;
#else
typedef struct {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t rip, rflags, rsp;
    uint64_t mask;       /* signal mask to restore */
    uint64_t pad;
    uint8_t fxstate[512];  /* FXSAVE image, 16-byte aligned */
    mos_siginfo info;
} mos_ucontext;
#endif

/* General-purpose registers of a stopped tracee (MOS_PTRACE_GETREGS/SETREGS); the
 * same order as the start of mos_ucontext. */
#if defined(__aarch64__)
typedef struct {
    uint64_t x[31];
    uint64_t sp, pc, pstate;
} mos_regs;
#elif defined(__arm__)
typedef struct {
    uint32_t r[16];      /* r0..r12, sp, lr, pc */
    uint32_t cpsr, pad0;
} mos_regs;
#else
typedef struct {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t rip, rflags, rsp;
} mos_regs;
#endif

/* spawn flags */
#define MOS_SPAWN_DETACH 1   /* do not keep as child of caller */
#define MOS_SPAWN_PGROUP 2   /* join process group arg 6 (0: a new group led by the child) */
#define MOS_SPAWN_FOREGROUND 4 /* with PGROUP: the group gets the terminal before the child runs */
#define MOS_SPAWN_SETSID 8   /* new session */
#define MOS_SPAWN_CTTY   16  /* with SETSID: the child's stdin becomes its controlling terminal */
#define MOS_SPAWN_INHERIT 32 /* the child also gets the caller's fds 3 and up that are not close-on-exec */

/* file types (mos_stat.type) */
#define MOS_FT_FILE 1
#define MOS_FT_DIR  2
#define MOS_FT_DEV  3
#define MOS_FT_PIPE 4
#define MOS_FT_LINK 5   /* symbolic link (foreign file systems) */

/* mode bits (mos_stat.mode) */
#define MOS_S_ISUID 04000    /* run with the owner's user id */
#define MOS_S_ISGID 02000    /* run with the file's group id */
#define MOS_S_ISVTX 01000    /* sticky directory: only owners may delete entries */
/* access() / permission check bits */
#define MOS_R_OK 4
#define MOS_W_OK 2
#define MOS_X_OK 1

typedef struct {
    uint64_t size;
    uint32_t type;
    uint32_t mode;       /* permission bits (07777: suid, sgid, sticky, rwxrwxrwx) */
    uint32_t inode;
    uint32_t links;
    uint64_t mtime;      /* seconds since the Unix epoch */
    uint64_t ctime;
    uint32_t uid;        /* owner */
    uint32_t gid;        /* group */
} mos_stat;

/* Access control lists (SYS_ACL_GET/SET), POSIX.1e style. A full list has one USER_OBJ,
 * GROUP_OBJ and OTHER entry; named USER and GROUP entries need a MASK, which limits them and
 * the owning group, and which is the group part of the file's mode. SYS_ACL_GET returns the
 * entries in the order of the tags below. */
#define MOS_ACL_USER_OBJ  0x01
#define MOS_ACL_USER      0x02
#define MOS_ACL_GROUP_OBJ 0x04
#define MOS_ACL_GROUP     0x08
#define MOS_ACL_MASK      0x10
#define MOS_ACL_OTHER     0x20
#define MOS_ACL_NAMED_MAX 31     /* named USER + GROUP entries per file */
#define MOS_ACL_MAX       (MOS_ACL_NAMED_MAX + 4)
typedef struct {
    uint16_t tag;        /* MOS_ACL_* */
    uint16_t perm;       /* MOS_R_OK | MOS_W_OK | MOS_X_OK */
    uint32_t id;         /* uid or gid of USER and GROUP entries */
} mos_acl_entry;

#define MOS_NGROUPS 16
typedef struct {
    uint32_t uid, euid, suid;
    uint32_t gid, egid, sgid;
    uint32_t ngroups;
    uint32_t umask;
    uint32_t groups[MOS_NGROUPS];
} mos_cred;

/* Capabilities: the privileges of root, split up (bit numbers as on Linux). Each process has
 * an effective set (what is checked), a permitted set (the most the effective set may hold),
 * an inheritable set and a bounding set. A program run as root (real or effective uid 0, or
 * setuid root) starts with the bounding set permitted and, with effective uid 0, effective;
 * any other program keeps only what is in its inheritable, permitted and bounding sets.
 * Changing the uids so that none is 0 any more clears the permitted and effective sets
 * (unless keepcaps is on); the effective uid going from 0 to non-zero clears the effective
 * set, and back to 0 sets it to the permitted set. */
#define MOS_CAP_CHOWN            0   /* change a file's owner and group */
#define MOS_CAP_DAC_OVERRIDE     1   /* pass read, write and execute checks on files */
#define MOS_CAP_DAC_READ_SEARCH  2   /* pass read checks and directory searches */
#define MOS_CAP_FOWNER           3   /* act as a file's owner (chmod, ACLs, sticky directories) */
#define MOS_CAP_FSETID           4   /* keep the set-group-id bit on chmod */
#define MOS_CAP_KILL             5   /* signal any process */
#define MOS_CAP_SETGID           6   /* set any group id, setgroups, SCM_CREDENTIALS gid */
#define MOS_CAP_SETUID           7   /* set any user id, SCM_CREDENTIALS uid */
#define MOS_CAP_SETPCAP          8   /* drop capabilities from the bounding set, any inheritable */
#define MOS_CAP_NET_BIND_SERVICE 10  /* bind TCP and UDP ports below 1024 */
#define MOS_CAP_NET_ADMIN        12  /* configure the network */
#define MOS_CAP_SYS_PTRACE       19  /* trace any process */
#define MOS_CAP_SYS_ADMIN        21  /* swap, the display and input, SCM_CREDENTIALS pid */
#define MOS_CAP_SYS_BOOT         22  /* power off and reboot (members of group wheel also may) */
#define MOS_CAP_SYS_RESOURCE     24  /* go over disk quotas */
#define MOS_CAP_LAST             24
#define MOS_CAP_ALL  0x16815FFull    /* the capabilities above */
#define MOS_CAP_BIT(c) (1ull << (c))

/* SYS_CAPCTL operations
 *   MOS_CAP_GET        (pid or 0, mos_caps* out)
 *   MOS_CAP_SET        (0, const mos_caps* in): new effective, permitted and inheritable sets;
 *                      permitted only shrinks, effective within the new permitted set,
 *                      inheritable within the old inheritable and permitted sets (any, with
 *                      MOS_CAP_SETPCAP) and the bounding set; bounding and keepcaps ignored
 *   MOS_CAP_BOUND_DROP (0, uint64_t mask): remove capabilities from the bounding set for good
 *                      (needs MOS_CAP_SETPCAP)
 *   MOS_CAP_KEEPCAPS   (0, 0 or 1): keep the permitted set when the uids stop being 0;
 *                      cleared by execve */
#define MOS_CAP_GET        1
#define MOS_CAP_SET        2
#define MOS_CAP_BOUND_DROP 3
#define MOS_CAP_KEEPCAPS   4

/* Disk quotas (SYS_QUOTACTL) on the MOSFS volume holding path: per-user limits on space and
 * inodes; 0 means no limit. A user over a limit gets EDQUOT when a file or directory would
 * grow or be made (unless it has MOS_CAP_SYS_RESOURCE). Space is in KiB, counted in whole
 * blocks (data, index and ACL blocks). EOPNOTSUPP on other file systems.
 *   MOS_QUOTA_GET  (path, mos_quota* q, 0): q->uid in; usage and limits out (own uid, or
 *                  MOS_CAP_SYS_ADMIN)
 *   MOS_QUOTA_SET  (path, const mos_quota* q, 0): set q->uid's limits (MOS_CAP_SYS_ADMIN);
 *                  both 0 removes the user's quota
 *   MOS_QUOTA_LIST (path, mos_quota* out, max): every user with a limit (MOS_CAP_SYS_ADMIN);
 *                  the count, -ERANGE if more than max */
#define MOS_QUOTA_GET  1
#define MOS_QUOTA_SET  2
#define MOS_QUOTA_LIST 3
#define MOS_QUOTA_MAX  255
typedef struct {
    uint32_t uid;
    uint32_t reserved;
    uint64_t space;       /* KiB in use */
    uint64_t space_limit; /* KiB, 0: none */
    uint64_t inodes;      /* files and directories owned */
    uint64_t inode_limit; /* 0: none */
} mos_quota;
typedef struct {
    uint64_t effective, permitted, inheritable, bounding;
    uint32_t keepcaps;
    uint32_t reserved;
} mos_caps;

#define MOS_NAME_MAX 255  /* bytes of UTF-8 in one path component */
typedef struct {
    uint32_t inode;
    uint32_t type;
    char name[MOS_NAME_MAX + 1];
} mos_dirent;

typedef struct {
    uint64_t total_mem;
    uint64_t free_mem;
    uint64_t kernel_heap;
    uint64_t uptime_ms;
    uint32_t cpus;
    uint32_t procs;
    char cpu_vendor[16];
    char cpu_brand[48];
} mos_sysinfo;

/* SYS_SWAPCTL operations. ON, OFF, MKSWAP and PAGEOUT need root. Up to MOS_SWAP_AREAS swap
 * areas are on at once; pages go to the area of highest priority with room, round robin among
 * areas of equal priority.
 *   MOS_SWAP_ON      (const char* device or file, flags): page to a block device, or to a
 *                    file on a MOSFS volume (an absolute path outside /dev, every page
 *                    allocated), with a MOS swap header in its first page; "" picks the first
 *                    partition of MBR/GPT swap type not yet on. flags: MOS_SWAP_PREFER | prio
 *                    (0 .. 32767); without it areas get -1, -2, ... in the order they come on.
 *                    A swap file cannot be opened, written, truncated, renamed or removed
 *                    (-ETXTBSY) while it is on, and must not be open elsewhere (-EBUSY).
 *   MOS_SWAP_OFF     (const char* device, file or "" for all): read every page of the area
 *                    back, then stop using it
 *   MOS_SWAP_INFO    (0, mos_swapinfo* out): all areas together; -ENODEV without swap
 *   MOS_SWAP_MKSWAP  (const char* device): write the swap header (the device's data is lost)
 *   MOS_SWAP_PAGEOUT (pid or 0 for the caller, max pages): write that process's pages out now
 *                    (tests); returns the count
 *   MOS_SWAP_LIST    (index, mos_swaparea* out): the index-th area in use; -ENOENT past them */
#define MOS_SWAP_ON      1
#define MOS_SWAP_OFF     2
#define MOS_SWAP_INFO    3
#define MOS_SWAP_MKSWAP  4
#define MOS_SWAP_PAGEOUT 5
#define MOS_SWAP_LIST    6
#define MOS_SWAP_PREFER  0x8000      /* MOS_SWAP_ON flags: the low 15 bits are the priority */
#define MOS_SWAP_AREAS   8
#define MOS_SWAP_PARTITION 0         /* mos_swaparea.type */
#define MOS_SWAP_FILE      1
#define MOS_SWAP_MAGIC   "MOSSWAP1"  /* the first 8 bytes of the device; page 0 is not used */

typedef struct {
    char device[16];        /* the area of highest priority */
    uint64_t total_pages;   /* slots (page 0, the header, not counted) */
    uint64_t used_pages;
    uint64_t pageouts;      /* pages written out since swapon */
    uint64_t pageins;       /* pages read back */
    uint64_t bg_pageouts;   /* of pageouts, those kpaged wrote ahead of need */
    uint64_t low_pages;     /* kpaged pages out while free memory is below this ... */
    uint64_t high_pages;    /* ... until it reaches this */
} mos_swapinfo;

typedef struct {
    char name[64];          /* device name, or the file's path */
    uint32_t type;          /* MOS_SWAP_PARTITION or MOS_SWAP_FILE */
    int32_t prio;
    uint64_t total_pages;
    uint64_t used_pages;
    uint64_t pageouts;
    uint64_t pageins;
    uint32_t extents;       /* runs of device sectors (a file; 1 for a partition) */
    uint32_t draining;      /* swapoff in progress */
} mos_swaparea;

typedef struct {
    int32_t pid;
    int32_t ppid;
    uint32_t threads;
    uint32_t state;      /* 0 running, 1 zombie, 2 stopped */
    uint64_t mem_pages;
    uint64_t cpu_ticks;
    char name[32];
} mos_procinfo;

typedef struct {
    char sysname[16];
    char release[16];
    char version[32];
    char machine[16];
} mos_utsname;

#endif
