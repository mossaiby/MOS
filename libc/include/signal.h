#ifndef _SIGNAL_H
#define _SIGNAL_H
/* POSIX signals on MOS (see docs/KERNEL.md "Signals"). Linux signal numbers.
 * With SA_RESTART (which signal() sets) interrupted reads, writes and waits resume after the
 * handler; sleeps, poll, select and sigsuspend always fail with EINTR. */
#include <sys/types.h>
#include <mos/syscall.h>

#define SIGHUP    MOS_SIGHUP
#define SIGINT    MOS_SIGINT
#define SIGQUIT   MOS_SIGQUIT
#define SIGILL    MOS_SIGILL
#define SIGTRAP   MOS_SIGTRAP
#define SIGABRT   MOS_SIGABRT
#define SIGIOT    MOS_SIGABRT
#define SIGBUS    MOS_SIGBUS
#define SIGFPE    MOS_SIGFPE
#define SIGKILL   MOS_SIGKILL
#define SIGUSR1   MOS_SIGUSR1
#define SIGSEGV   MOS_SIGSEGV
#define SIGUSR2   MOS_SIGUSR2
#define SIGPIPE   MOS_SIGPIPE
#define SIGALRM   MOS_SIGALRM
#define SIGTERM   MOS_SIGTERM
#define SIGSTKFLT MOS_SIGSTKFLT
#define SIGCHLD   MOS_SIGCHLD
#define SIGCONT   MOS_SIGCONT
#define SIGSTOP   MOS_SIGSTOP
#define SIGTSTP   MOS_SIGTSTP
#define SIGTTIN   MOS_SIGTTIN
#define SIGTTOU   MOS_SIGTTOU
#define SIGURG    MOS_SIGURG
#define SIGXCPU   MOS_SIGXCPU
#define SIGXFSZ   MOS_SIGXFSZ
#define SIGVTALRM MOS_SIGVTALRM
#define SIGPROF   MOS_SIGPROF
#define SIGWINCH  MOS_SIGWINCH
#define SIGIO     MOS_SIGIO
#define SIGPOLL   MOS_SIGIO
#define SIGPWR    MOS_SIGPWR
#define SIGSYS    MOS_SIGSYS
#define SIGRTMIN  MOS_SIGRTMIN   /* real-time signals: queued, delivered lowest first */
#define SIGRTMAX  MOS_SIGRTMAX
#define NSIG      MOS_NSIG
#define _NSIG     MOS_NSIG
#define SIGQUEUE_MAX MOS_SIGQUEUE_MAX

#define SA_NOCLDSTOP MOS_SA_NOCLDSTOP
#define SA_SIGINFO   MOS_SA_SIGINFO
#define SA_ONSTACK   MOS_SA_ONSTACK
#define SA_RESTART   MOS_SA_RESTART
#define SA_NODEFER   MOS_SA_NODEFER
#define SA_RESETHAND MOS_SA_RESETHAND

#define SIG_BLOCK   MOS_SIG_BLOCK
#define SIG_UNBLOCK MOS_SIG_UNBLOCK
#define SIG_SETMASK MOS_SIG_SETMASK

#define SI_USER   MOS_SI_USER
#define SI_KERNEL MOS_SI_KERNEL
#define SI_QUEUE  MOS_SI_QUEUE
#define TRAP_HWBKPT MOS_TRAP_HWBKPT

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*sighandler_t)(int);
#define SIG_DFL ((sighandler_t)MOS_SIG_DFL)
#define SIG_IGN ((sighandler_t)MOS_SIG_IGN)
#define SIG_ERR ((sighandler_t)-1)

typedef uint64_t sigset_t;
typedef int sig_atomic_t;

#if defined(__arm__)
/* ILP32 (ARMv7): the kernel's mos_siginfo layout, a pointer in the low half of a 64-bit field */
union sigval {
    int sival_int;
    void* sival_ptr;
    unsigned long long __sival_u64;
};

typedef struct {
    int si_signo;
    int si_errno;
    int si_code;
    pid_t si_pid;
    union {
        void* si_addr;
        unsigned long long __si_addr_u64;
    };
    int si_status;
    uid_t si_uid;
    union sigval si_value;
    long long __reserved;
} siginfo_t;
#else
union sigval {
    int sival_int;
    void* sival_ptr;
};

typedef struct {
    int si_signo;
    int si_errno;
    int si_code;
    pid_t si_pid;
    void* si_addr;
    int si_status;
    uid_t si_uid;
    union sigval si_value;
    long __reserved;
} siginfo_t;
#endif
#define si_int si_value.sival_int
#define si_ptr si_value.sival_ptr

struct timespec;

typedef struct {
    void* ss_sp;
    int ss_flags;
    size_t ss_size;
} stack_t;

#define SS_ONSTACK  MOS_SS_ONSTACK
#define SS_DISABLE  MOS_SS_DISABLE
#define MINSIGSTKSZ MOS_MINSIGSTKSZ
#define SIGSTKSZ    MOS_SIGSTKSZ

typedef mos_ucontext ucontext_t;

struct sigaction {
    union {
        void (*sa_handler)(int);
        void (*sa_sigaction)(int, siginfo_t*, void*);
    };
    sigset_t sa_mask;
    int sa_flags;
    void (*sa_restorer)(void);
};

int kill(pid_t pid, int sig);
int killpg(pid_t pgid, int sig);
int raise(int sig);
sighandler_t signal(int sig, sighandler_t handler);
int sigaction(int sig, const struct sigaction* act, struct sigaction* old);
int sigprocmask(int how, const sigset_t* set, sigset_t* old);
int sigaltstack(const stack_t* ss, stack_t* old);
int pthread_sigmask(int how, const sigset_t* set, sigset_t* old);
int sigpending(sigset_t* set);
int sigsuspend(const sigset_t* mask);
int sigqueue(pid_t pid, int sig, const union sigval value);
int sigwaitinfo(const sigset_t* set, siginfo_t* info);
int sigtimedwait(const sigset_t* set, siginfo_t* info, const struct timespec* timeout);
int sigwait(const sigset_t* set, int* sig);
int sigemptyset(sigset_t* set);
int sigfillset(sigset_t* set);
int sigaddset(sigset_t* set, int sig);
int sigdelset(sigset_t* set, int sig);
int sigismember(const sigset_t* set, int sig);
const char* strsignal_name(int sig);   /* "SIGINT", ... (MOS extension) */

#ifdef __cplusplus
}
#endif
#endif
