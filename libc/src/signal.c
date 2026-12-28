/* Signals, fork and exec for MOS libc. */
#include <signal.h>
#include <setjmp.h>
#include <unistd.h>
#include <string.h>
#include <stdarg.h>
#include <stdlib.h>
#include <errno.h>
#include <time.h>
#include <mos/usys.h>
#include "libc_internal.h"

#define R(x) __mos_ret(x)

extern void __mos_sigreturn(void);   /* crt/setjmp.asm: issues SYS_SIGRETURN */
extern char** environ;

int kill(pid_t pid, int sig) { return (int)R(mos_syscall2(SYS_KILL, pid, sig)); }
int raise(int sig) { return kill(getpid(), sig); }

int sigaction(int sig, const struct sigaction* act, struct sigaction* old) {
    mos_sigaction k, ko;
    if (act) {
        k.handler = (uint64_t)act->sa_handler;
        k.flags = (uint64_t)(unsigned)act->sa_flags | MOS_SA_RESTORER;
        k.mask = act->sa_mask;
        k.restorer = (uint64_t)__mos_sigreturn;
    }
    long r = R(mos_syscall3(SYS_SIGACTION, sig, act ? &k : 0, old ? &ko : 0));
    if (r < 0) return -1;
    if (old) {
        old->sa_handler = (void (*)(int))ko.handler;
        old->sa_mask = ko.mask;
        old->sa_flags = (int)(ko.flags & ~(uint64_t)MOS_SA_RESTORER);
        old->sa_restorer = (void (*)(void))ko.restorer;
    }
    return 0;
}

sighandler_t signal(int sig, sighandler_t handler) {
    struct sigaction sa, old;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = handler;
    sa.sa_flags = SA_RESTART;
    if (sigaction(sig, &sa, &old) < 0) return SIG_ERR;
    return old.sa_handler;
}

int sigprocmask(int how, const sigset_t* set, sigset_t* old) {
    return (int)R(mos_syscall3(SYS_SIGPROCMASK, how, set, old));
}

int pthread_sigmask(int how, const sigset_t* set, sigset_t* old) {
    long r = mos_syscall3(SYS_SIGPROCMASK, how, set, old);
    return r < 0 ? (int)-r : 0;
}

#if defined(__arm__)
/* ILP32: stack_t has 32-bit fields, the kernel's mos_stack 64-bit ones */
int sigaltstack(const stack_t* ss, stack_t* old) {
    mos_stack k, ko;
    if (ss) {
        memset(&k, 0, sizeof k);
        k.sp = (uintptr_t)ss->ss_sp;
        k.flags = ss->ss_flags;
        k.size = ss->ss_size;
    }
    long r = R(mos_syscall2(SYS_SIGALTSTACK, ss ? &k : 0, old ? &ko : 0));
    if (r == 0 && old) {
        old->ss_sp = (void*)(uintptr_t)ko.sp;
        old->ss_flags = ko.flags;
        old->ss_size = (size_t)ko.size;
    }
    return (int)r;
}
#else
_Static_assert(sizeof(stack_t) == sizeof(mos_stack), "stack_t matches mos_stack");
int sigaltstack(const stack_t* ss, stack_t* old) {
    return (int)R(mos_syscall2(SYS_SIGALTSTACK, ss, old));
}
#endif

_Static_assert(sizeof(siginfo_t) == sizeof(mos_siginfo), "siginfo_t matches mos_siginfo");
int sigqueue(pid_t pid, int sig, const union sigval value) {
    return (int)R(mos_syscall3(SYS_SIGQUEUE, pid, sig, (long)(intptr_t)value.sival_ptr));
}

int sigtimedwait(const sigset_t* set, siginfo_t* info, const struct timespec* ts) {
    long ms = -1;
    if (ts) {
        if (ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000L) { errno = EINVAL; return -1; }
        ms = (long)ts->tv_sec * 1000 + (ts->tv_nsec + 999999) / 1000000;
    }
    return (int)R(mos_syscall3(SYS_SIGTIMEDWAIT, set, info, ms));
}

int sigwaitinfo(const sigset_t* set, siginfo_t* info) { return sigtimedwait(set, info, 0); }

int sigwait(const sigset_t* set, int* sig) {
    long r;
    do r = mos_syscall3(SYS_SIGTIMEDWAIT, set, 0, -1); while (r == -EINTR);
    if (r < 0) return (int)-r;
    *sig = (int)r;
    return 0;
}

int sigpending(sigset_t* set) { return (int)R(mos_syscall1(SYS_SIGPENDING, set)); }
int sigsuspend(const sigset_t* mask) {
    /* the second word is the mask's high half for 32-bit registers (ignored on 64-bit) */
    return (int)R(mos_syscall2(SYS_SIGSUSPEND, (long)*mask, (long)(*mask >> 32)));
}
int pause(void) {
    sigset_t cur;
    sigprocmask(SIG_BLOCK, 0, &cur);
    return sigsuspend(&cur);
}

static int bad(int sig) { return sig <= 0 || sig >= NSIG; }
int sigemptyset(sigset_t* s) { *s = 0; return 0; }
int sigfillset(sigset_t* s) { *s = ~(sigset_t)0; return 0; }
int sigaddset(sigset_t* s, int sig) {
    if (bad(sig)) { errno = EINVAL; return -1; }
    *s |= 1ull << (sig - 1);
    return 0;
}
int sigdelset(sigset_t* s, int sig) {
    if (bad(sig)) { errno = EINVAL; return -1; }
    *s &= ~(1ull << (sig - 1));
    return 0;
}
int sigismember(const sigset_t* s, int sig) {
    if (bad(sig)) { errno = EINVAL; return -1; }
    return (*s >> (sig - 1)) & 1;
}

static const char* const k_names[NSIG] = {
    "0", "SIGHUP", "SIGINT", "SIGQUIT", "SIGILL", "SIGTRAP", "SIGABRT", "SIGBUS", "SIGFPE", "SIGKILL",
    "SIGUSR1", "SIGSEGV", "SIGUSR2", "SIGPIPE", "SIGALRM", "SIGTERM", "SIGSTKFLT", "SIGCHLD", "SIGCONT",
    "SIGSTOP", "SIGTSTP", "SIGTTIN", "SIGTTOU", "SIGURG", "SIGXCPU", "SIGXFSZ", "SIGVTALRM", "SIGPROF",
    "SIGWINCH", "SIGIO", "SIGPWR", "SIGSYS", "SIGRTMIN"};
const char* strsignal_name(int sig) {
    static char rt[16];
    if (bad(sig)) return "SIG?";
    if (sig <= SIGRTMIN) return k_names[sig];
    if (sig == SIGRTMAX) return "SIGRTMAX";
    strcpy(rt, "SIGRTMIN+");
    rt[9] = (char)('0' + (sig - SIGRTMIN) / 10);
    rt[10] = (char)('0' + (sig - SIGRTMIN) % 10);
    rt[11] = 0;
    if (rt[9] == '0') { rt[9] = rt[10]; rt[10] = 0; }
    return rt;
}

/* sigsetjmp/siglongjmp: the mask is saved by the sigsetjmp macro in <setjmp.h>. */
void siglongjmp(sigjmp_buf env, int val) {
    if (env->__saved) sigprocmask(SIG_SETMASK, &env->__mask, 0);
    longjmp(env->__jb, val);
}

/* ---- fork / exec */
pid_t fork(void) { return (pid_t)R(mos_syscall0(SYS_FORK)); }

int execve(const char* path, char* const argv[], char* const envp[]) {
    return (int)R(mos_syscall3(SYS_EXECVE, path, argv, envp));
}

int execv(const char* path, char* const argv[]) { return execve(path, argv, environ); }

int execvpe(const char* file, char* const argv[], char* const envp[]) {
    if (!file || !*file) { errno = ENOENT; return -1; }
    if (strchr(file, '/')) return execve(file, argv, envp);
    const char* path = getenv("PATH");
    if (!path || !*path) path = "/bin";
    char buf[512];
    int saw_eacces = 0;
    while (*path) {
        const char* end = strchr(path, ':');
        size_t n = end ? (size_t)(end - path) : strlen(path);
        if (n + strlen(file) + 2 <= sizeof buf) {
            memcpy(buf, path, n);
            buf[n] = 0;
            if (n == 0) strcpy(buf, ".");
            strcat(buf, "/");
            strcat(buf, file);
            execve(buf, argv, envp);
            if (errno == EACCES) saw_eacces = 1;
            else if (errno != ENOENT && errno != ENOTDIR) return -1;
        }
        if (!end) break;
        path = end + 1;
    }
    errno = saw_eacces ? EACCES : ENOENT;
    return -1;
}

int execvp(const char* file, char* const argv[]) { return execvpe(file, argv, environ); }

#define MAX_EXEC_ARGS 128
static int collect(const char* arg0, va_list ap, char** argv, char*** envp_out) {
    int n = 0;
    argv[n++] = (char*)arg0;
    while (arg0) {
        char* a = va_arg(ap, char*);
        if (n >= MAX_EXEC_ARGS) { errno = E2BIG; return -1; }
        argv[n++] = a;
        if (!a) break;
    }
    if (envp_out) *envp_out = va_arg(ap, char**);
    return 0;
}

int execl(const char* path, const char* arg0, ...) {
    char* argv[MAX_EXEC_ARGS + 1];
    va_list ap;
    va_start(ap, arg0);
    int r = collect(arg0, ap, argv, 0);
    va_end(ap);
    return r < 0 ? -1 : execv(path, argv);
}

int execlp(const char* file, const char* arg0, ...) {
    char* argv[MAX_EXEC_ARGS + 1];
    va_list ap;
    va_start(ap, arg0);
    int r = collect(arg0, ap, argv, 0);
    va_end(ap);
    return r < 0 ? -1 : execvp(file, argv);
}

int execle(const char* path, const char* arg0, ...) {
    char* argv[MAX_EXEC_ARGS + 1];
    char** envp;
    va_list ap;
    va_start(ap, arg0);
    int r = collect(arg0, ap, argv, &envp);
    va_end(ap);
    return r < 0 ? -1 : execve(path, argv, envp);
}
