/* Process model tests: fork (copy-on-write), exec, wait status, POSIX signals,
 * job control, timers, descriptor flags, poll.
 * Output: "PTEST name PASS|FAIL" lines, then "PTEST-DONE fail=N"; exit status = N. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <setjmp.h>
#include <sys/wait.h>
#include <sys/random.h>
#include <sys/select.h>
#include <poll.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <utime.h>
#include <sys/time.h>
#include <grp.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/ioctl.h>
#include <sys/un.h>
#include <sys/epoll.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sys/ptrace.h>
#include <mos/mos.h>
#include <pwd.h>

static int g_fail;
#define CHECK(name, cond)                                     \
    do {                                                      \
        int ok_ = (cond);                                     \
        printf("PTEST %s %s\n", name, ok_ ? "PASS" : "FAIL"); \
        if (!ok_) g_fail++;                                   \
    } while (0)

static int wait_status(pid_t pid) {
    int st = -1;
    if (waitpid(pid, &st, 0) != pid) return -1;
    return st;
}

static int g_global = 42;
static volatile sig_atomic_t g_hits, g_last_sig;
static volatile int g_info_ok;

static void on_signal(int sig) {
    g_hits++;
    g_last_sig = sig;
}

static void on_siginfo(int sig, siginfo_t* si, void* uc) {
    g_info_ok = sig == SIGUSR2 && si->si_signo == SIGUSR2 && si->si_pid == getpid() && si->si_code == SI_USER &&
                uc != 0;
    g_hits++;
}

static sigjmp_buf g_jb;
static volatile int* volatile g_bad_ptr = (volatile int*)0x10; // unmapped
static void* volatile g_fault_addr;
static void on_segv(int sig, siginfo_t* si, void* uc) {
    (void)sig; (void)uc;
    g_fault_addr = si->si_addr;
    siglongjmp(g_jb, 1);
}

static volatile double g_fpu_in_handler;
static void on_fpu(int sig) {
    (void)sig;
    double x = 1.0;
    for (int i = 0; i < 10; i++) x = x * 3.0 + 0.5; // clobbers xmm registers
    g_fpu_in_handler = x;
}

static void set_handler(int sig, void (*fn)(int), int flags) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = fn;
    sa.sa_flags = flags;
    sigaction(sig, &sa, 0);
}

static void test_fork_basic(void) {
    pid_t parent = getpid();
    pid_t pid = fork();
    if (pid == 0) _exit(getppid() == parent ? 7 : 1);
    int st = wait_status(pid);
    CHECK("fork_returns_child_pid", pid > parent);
    CHECK("fork_child_exit_status", WIFEXITED(st) && WEXITSTATUS(st) == 7);
}

static void test_cow(void) {
    size_t n = 1 << 20;
    unsigned char* buf = malloc(n);
    for (size_t i = 0; i < n; i++) buf[i] = (unsigned char)(i * 7);
    int fds[2];
    pipe(fds);
    pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        g_global = 1000;
        for (size_t i = 0; i < n; i++) buf[i] ^= 0xFF;     // every page copied on write


        int ok = g_global == 1000 && buf[1] == (unsigned char)(7 ^ 0xFF);
        write(fds[1], &ok, sizeof ok);
        _exit(0);
    }
    close(fds[1]);
    int child_ok = 0;
    read(fds[0], &child_ok, sizeof child_ok);
    close(fds[0]);
    int st = wait_status(pid);
    int intact = g_global == 42;
    for (size_t i = 0; i < n && intact; i++) intact = buf[i] == (unsigned char)(i * 7);
    CHECK("cow_child_sees_its_writes", child_ok && WEXITSTATUS(st) == 0);
    CHECK("cow_parent_memory_intact", intact);
    // parent writes after the child exited: pages are exclusively owned again
    buf[0] = 1;
    CHECK("cow_parent_write_after_exit", buf[0] == 1);
    free(buf);
}

static void test_fork_memory_returned(void) {
    mos_sysinfo before, after;
    mos_get_sysinfo(&before);
    for (int k = 0; k < 16; k++) {
        pid_t pid = fork();
        if (pid == 0) {
            char* p = malloc(256 * 1024);
            memset(p, k, 256 * 1024);
            g_global = k;
            _exit(0);
        }
        wait_status(pid);
    }
    mos_sleep_ms(30); // reaper returns kernel stacks
    mos_get_sysinfo(&after);
    long lost_kib = ((long)before.free_mem - (long)after.free_mem) / 1024;
    printf("  16 forks: %ld KiB not returned\n", lost_kib);
    CHECK("fork_exit_releases_memory", lost_kib < 256);
}

static void test_exec(void) {
    int fds[2];
    pipe(fds);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(fds[1], 1);
        close(fds[0]);
        close(fds[1]);
        execl("/bin/echo", "echo", "exec", "works", (char*)0);
        _exit(99);
    }
    close(fds[1]);
    char out[64] = {0};
    int total = 0, r;
    while ((r = read(fds[0], out + total, sizeof out - 1 - total)) > 0) total += r;
    close(fds[0]);
    int st = wait_status(pid);
    CHECK("exec_replaces_image", !strcmp(out, "exec works\n") && WIFEXITED(st) && WEXITSTATUS(st) == 0);

    pid = fork();
    if (pid == 0) {
        char* argv[] = {"sh", "-c", "exit 5", 0};
        execvp("sh", argv);               // PATH search
        _exit(98);
    }
    st = wait_status(pid);
    CHECK("execvp_path_search", WIFEXITED(st) && WEXITSTATUS(st) == 5);

    errno = 0;
    int er = execl("/bin/does-not-exist", "x", (char*)0);
    CHECK("exec_failure_returns", er == -1 && errno == ENOENT);
}

static void test_handlers(void) {
    set_handler(SIGUSR1, on_signal, 0);
    g_hits = 0;
    raise(SIGUSR1);
    CHECK("handler_runs", g_hits == 1 && g_last_sig == SIGUSR1);

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_siginfo;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGUSR2, &sa, 0);
    g_hits = 0;
    kill(getpid(), SIGUSR2);
    CHECK("siginfo_delivered", g_hits == 1 && g_info_ok);

    // blocked signals stay pending until unblocked
    sigset_t s, pend;
    sigemptyset(&s);
    sigaddset(&s, SIGUSR1);
    sigprocmask(SIG_BLOCK, &s, 0);
    g_hits = 0;
    raise(SIGUSR1);
    sigpending(&pend);
    int was_pending = sigismember(&pend, SIGUSR1) == 1 && g_hits == 0;
    sigprocmask(SIG_UNBLOCK, &s, 0);
    CHECK("blocked_signal_pending_then_delivered", was_pending && g_hits == 1);

    signal(SIGUSR1, SIG_IGN);
    g_hits = 0;
    raise(SIGUSR1);
    CHECK("ignored_signal_discarded", g_hits == 0);
    signal(SIGUSR1, SIG_DFL);

    errno = 0;
    CHECK("sigkill_not_catchable", sigaction(SIGKILL, &sa, 0) == -1 && errno == EINVAL);
    CHECK("kill_sig0_probe", kill(getpid(), 0) == 0 && kill(99999, 0) == -1 && errno == ESRCH);

    // FPU/SSE state survives a handler that uses it
    set_handler(SIGUSR1, on_fpu, 0);
    volatile double acc = 0.25;
    for (int i = 0; i < 5; i++) acc = acc * 1.5;
    raise(SIGUSR1);
    for (int i = 0; i < 5; i++) acc = acc * 1.5;
    double expect = 0.25;
    for (int i = 0; i < 10; i++) expect *= 1.5;
    CHECK("fpu_state_preserved", acc == expect && g_fpu_in_handler > 1000.0);
    signal(SIGUSR1, SIG_DFL);
}

static int g_rt_vals[16], g_rt_n;
static void on_rt(int sig, siginfo_t* si, void* uc) {
    (void)uc;
    if (g_rt_n < 16) g_rt_vals[g_rt_n++] = si->si_code == SI_QUEUE && si->si_signo == sig ? si->si_value.sival_int : -1;
}

/* Real-time signals: queued with values, lowest number first, sigtimedwait. */
static void test_rtsignals(void) {
    pid_t me = getpid();
    sigset_t s, old, pend;
    sigemptyset(&s);
    sigaddset(&s, SIGRTMIN);
    sigaddset(&s, SIGRTMIN + 1);
    sigaddset(&s, SIGUSR2);
    sigprocmask(SIG_BLOCK, &s, &old);

    union sigval v;
    int ok = 1;
    for (int i = 1; i <= 3; i++) {
        v.sival_int = i;
        ok = ok && sigqueue(me, SIGRTMIN + 1, v) == 0;
    }
    v.sival_int = 10;
    ok = ok && sigqueue(me, SIGRTMIN, v) == 0 && kill(me, SIGRTMIN) == 0;
    sigpending(&pend);
    ok = ok && sigismember(&pend, SIGRTMIN) == 1 && sigismember(&pend, SIGRTMIN + 1) == 1;
    siginfo_t si;
    int got[5], vals[5], codes[5];
    for (int i = 0; i < 5; i++) {
        memset(&si, 0, sizeof si);
        got[i] = sigwaitinfo(&s, &si);
        vals[i] = si.si_value.sival_int;
        codes[i] = si.si_code;
        ok = ok && si.si_pid == me && si.si_uid == getuid();
    }
    ok = ok && got[0] == SIGRTMIN && vals[0] == 10 && codes[0] == SI_QUEUE;
    ok = ok && got[1] == SIGRTMIN && codes[1] == SI_USER;
    for (int i = 2; i < 5; i++) ok = ok && got[i] == SIGRTMIN + 1 && vals[i] == i - 1 && codes[i] == SI_QUEUE;
    sigpending(&pend);
    ok = ok && sigismember(&pend, SIGRTMIN) == 0 && sigismember(&pend, SIGRTMIN + 1) == 0;
    CHECK("rt_queue_order", ok);

    /* a standard signal is not queued: two raises leave one pending */
    raise(SIGUSR2);
    raise(SIGUSR2);
    struct timespec zero = {0, 0};
    int first = sigtimedwait(&s, &si, &zero);
    errno = 0;
    int second = sigtimedwait(&s, &si, &zero);
    CHECK("rt_standard_not_queued", first == SIGUSR2 && second == -1 && errno == EAGAIN);

    /* the timeout */
    struct timespec t50 = {0, 50 * 1000000L}, a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    errno = 0;
    int r = sigtimedwait(&s, &si, &t50);
    clock_gettime(CLOCK_MONOTONIC, &b);
    long ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
    CHECK("rt_timedwait_timeout", r == -1 && errno == EAGAIN && ms >= 40);

    /* handlers: every queued instance runs, in order */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_rt;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGRTMIN + 2, &sa, 0);
    sigset_t s2;
    sigemptyset(&s2);
    sigaddset(&s2, SIGRTMIN + 2);
    sigprocmask(SIG_BLOCK, &s2, 0);
    g_rt_n = 0;
    for (int i = 0; i < 5; i++) {
        v.sival_int = 100 + i;
        sigqueue(me, SIGRTMIN + 2, v);
    }
    sigprocmask(SIG_UNBLOCK, &s2, 0);
    ok = g_rt_n == 5;
    for (int i = 0; ok && i < 5; i++) ok = g_rt_vals[i] == 100 + i;
    CHECK("rt_handler_each", ok);
    signal(SIGRTMIN + 2, SIG_DFL);

    /* the queue limit, and SIG_IGN discards what is queued */
    sigemptyset(&s2);
    sigaddset(&s2, SIGRTMIN + 3);
    sigprocmask(SIG_BLOCK, &s2, 0);
    int queued = 0;
    for (int i = 0; i < SIGQUEUE_MAX; i++) {
        v.sival_int = i;
        if (sigqueue(me, SIGRTMIN + 3, v) == 0) queued++;
    }
    errno = 0;
    int over = sigqueue(me, SIGRTMIN + 3, v);
    CHECK("rt_queue_limit", queued == SIGQUEUE_MAX && over == -1 && errno == EAGAIN);
    signal(SIGRTMIN + 3, SIG_IGN);
    sigpending(&pend);
    int dropped = sigismember(&pend, SIGRTMIN + 3) == 0;
    signal(SIGRTMIN + 3, SIG_DFL);
    v.sival_int = 7;
    CHECK("rt_ignore_discards", dropped && sigqueue(me, SIGRTMIN + 3, v) == 0 &&
                                    sigtimedwait(&s2, &si, &zero) == SIGRTMIN + 3 && si.si_value.sival_int == 7);
    sigprocmask(SIG_UNBLOCK, &s2, 0);

    /* another process: the child waits with the signal blocked (inherited mask) */
    pid_t c = fork();
    if (c == 0) {
        siginfo_t ci;
        int g = sigwaitinfo(&s, &ci);
        _exit(g == SIGRTMIN && ci.si_value.sival_int == 4242 && ci.si_pid == getppid() ? 0 : 1);
    }
    v.sival_int = 4242;
    sigqueue(c, SIGRTMIN, v);
    int st = wait_status(c);
    CHECK("rt_sigqueue_child", WIFEXITED(st) && WEXITSTATUS(st) == 0);

    /* default action of a real-time signal: terminate */
    c = fork();
    if (c == 0) {
        sigprocmask(SIG_SETMASK, &old, 0);
        for (;;) pause();
    }
    v.sival_int = 1;
    sigqueue(c, SIGRTMAX, v);
    st = wait_status(c);
    CHECK("rt_default_terminates", WIFSIGNALED(st) && WTERMSIG(st) == SIGRTMAX &&
                                       !strcmp(strsignal_name(SIGRTMAX), "SIGRTMAX") &&
                                       !strcmp(strsignal_name(SIGRTMIN + 5), "SIGRTMIN+5"));
    sigprocmask(SIG_SETMASK, &old, 0);
}

static void test_fault_signal(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, 0);
    int caught = 0;
    for (int round = 0; round < 2; round++) {   // twice: the mask must be restored by siglongjmp
        if (sigsetjmp(g_jb, 1) == 0) {
            *g_bad_ptr = 1;
        } else if (g_fault_addr == (void*)0x10) {
            caught++;
        }
    }
    CHECK("segv_handler_and_siglongjmp", caught == 2);
    signal(SIGSEGV, SIG_DFL);

    pid_t pid = fork();
    if (pid == 0) {
        *g_bad_ptr = 1; // default action: terminate
        _exit(0);
    }
    int st = wait_status(pid);
    CHECK("segv_default_terminates", WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);
}

/* ---- sigaltstack: SA_ONSTACK handlers run on the alternate stack, even after a stack overflow */
static char g_altstack[16384] __attribute__((aligned(16)));
static volatile uintptr_t g_alt_local;
static volatile int g_alt_flags;
static void on_alt(int sig) {
    (void)sig;
    volatile char here = 0;
    g_alt_local = (uintptr_t)&here;
    stack_t cur;
    g_alt_flags = sigaltstack(0, &cur) == 0 ? cur.ss_flags : -1;
}
static void on_overflow(int sig) { _exit(sig == SIGSEGV ? 42 : 1); }
static volatile int g_recurse_limit = 1 << 30;   // never reached: the stack overflows first
static int recurse_forever(int n) {
    volatile char pad[1024];
    pad[0] = (char)n;
    if (n >= g_recurse_limit) return 0;
    return recurse_forever(n + 1) + pad[0];
}

static void test_sigaltstack(void) {
    stack_t ss, old;
    CHECK("sigaltstack_initially_disabled", sigaltstack(0, &old) == 0 && (old.ss_flags & SS_DISABLE));
    ss.ss_sp = g_altstack;
    ss.ss_size = 1000;
    ss.ss_flags = 0;
    CHECK("sigaltstack_too_small", sigaltstack(&ss, 0) == -1 && errno == ENOMEM);
    ss.ss_size = sizeof g_altstack;
    int ok = sigaltstack(&ss, 0) == 0 && sigaltstack(0, &old) == 0 && old.ss_sp == g_altstack &&
             old.ss_size == sizeof g_altstack && old.ss_flags == 0;
    CHECK("sigaltstack_set", ok);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_alt;
    sa.sa_flags = SA_ONSTACK;
    sigaction(SIGUSR1, &sa, 0);
    g_alt_local = 0;
    raise(SIGUSR1);
    uintptr_t lo = (uintptr_t)g_altstack, hi = lo + sizeof g_altstack;
    CHECK("sigaltstack_handler_on_alt", g_alt_local > lo && g_alt_local < hi && g_alt_flags == SS_ONSTACK);
    sa.sa_flags = 0;   // without SA_ONSTACK the handler stays on the normal stack
    sigaction(SIGUSR1, &sa, 0);
    raise(SIGUSR1);
    CHECK("sigaltstack_needs_sa_onstack", (g_alt_local < lo || g_alt_local >= hi) && g_alt_flags == 0);
    signal(SIGUSR1, SIG_DFL);

    pid_t pid = fork();
    if (pid == 0) {   // the alternate stack is inherited; the handler survives the overflow
        sa.sa_handler = on_overflow;
        sa.sa_flags = SA_ONSTACK;
        sigaction(SIGSEGV, &sa, 0);
        _exit(recurse_forever(0) == 7 ? 2 : 3);
    }
    int st = wait_status(pid);
    CHECK("sigaltstack_stack_overflow", WIFEXITED(st) && WEXITSTATUS(st) == 42);

    ss.ss_flags = SS_DISABLE;
    CHECK("sigaltstack_disable", sigaltstack(&ss, 0) == 0 && sigaltstack(0, &old) == 0 && (old.ss_flags & SS_DISABLE));
}

static void test_default_actions(void) {
    pid_t pid = fork();
    if (pid == 0) {
        for (;;) pause();
    }
    mos_sleep_ms(20);
    kill(pid, SIGTERM);
    int st = wait_status(pid);
    CHECK("sigterm_default_terminates", WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM);

    pid = fork();
    if (pid == 0) {
        for (;;) mos_sleep_ms(1000);
    }
    kill(pid, SIGKILL);
    st = wait_status(pid);
    CHECK("sigkill_terminates", WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);

    pid = fork();
    if (pid == 0) abort();
    st = wait_status(pid);
    CHECK("abort_raises_sigabrt", WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT);

    // SIGPIPE: default terminates, ignored -> EPIPE
    int fds[2];
    pipe(fds);
    close(fds[0]);
    pid = fork();
    if (pid == 0) {
        write(fds[1], "x", 1);
        _exit(0);
    }
    st = wait_status(pid);
    CHECK("sigpipe_default_terminates", WIFSIGNALED(st) && WTERMSIG(st) == SIGPIPE);
    signal(SIGPIPE, SIG_IGN);
    errno = 0;
    CHECK("sigpipe_ignored_gives_epipe", write(fds[1], "x", 1) == -1 && errno == EPIPE);
    signal(SIGPIPE, SIG_DFL);
    close(fds[1]);
}

/* ---- job control: stop, continue, process groups, sessions */
static void test_stop_continue(void) {
    int fds[2], st = 0;
    pipe(fds);
    pid_t pid = fork();
    if (pid == 0) { // blocked in read() while stopped: the program must not notice
        char c = 0;
        _exit(read(fds[0], &c, 1) == 1 && c == 'k' ? 3 : 1);
    }
    mos_sleep_ms(30);
    kill(pid, SIGSTOP);
    CHECK("stop_reported_by_waitpid", waitpid(pid, &st, WUNTRACED) == pid && WIFSTOPPED(st) && WSTOPSIG(st) == SIGSTOP);
    CHECK("stop_reported_once", waitpid(pid, &st, WUNTRACED | WNOHANG) == 0);
    write(fds[1], "k", 1);
    mos_sleep_ms(50);
    CHECK("stopped_process_does_not_run", waitpid(pid, &st, WNOHANG) == 0);
    kill(pid, SIGCONT);
    CHECK("continue_reported", waitpid(pid, &st, WCONTINUED) == pid && (WIFCONTINUED(st) || WIFEXITED(st)));
    if (WIFCONTINUED(st)) st = wait_status(pid);
    CHECK("read_restarts_after_stop", WIFEXITED(st) && WEXITSTATUS(st) == 3);

    // a busy process stops too, and SIGKILL ends it while it is stopped
    pid = fork();
    if (pid == 0) for (;;) {}
    kill(pid, SIGSTOP);
    int stopped = waitpid(pid, &st, WUNTRACED) == pid && WIFSTOPPED(st);
    kill(pid, SIGTERM); // stays pending
    mos_sleep_ms(30);
    stopped = stopped && waitpid(pid, &st, WNOHANG) == 0;
    kill(pid, SIGKILL);
    st = wait_status(pid);
    CHECK("sigkill_ends_stopped_process", stopped && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);

    // a sleep keeps its deadline: 1 s in total although 0.7 s of it were spent stopped
    long t0 = mos_uptime_ms();
    pid = fork();
    if (pid == 0) _exit(mos_sleep_ms(1000) == 0 ? 0 : 1);
    mos_sleep_ms(100);
    kill(pid, SIGSTOP);
    mos_sleep_ms(700);
    kill(pid, SIGCONT);
    st = wait_status(pid);
    long dt = mos_uptime_ms() - t0;
    CHECK("sleep_keeps_deadline_after_stop", st == 0 && dt >= 1000 && dt < 1700);
}

static void test_groups(void) {
    int st;
    pid_t a = fork();
    if (a == 0) { setpgid(0, 0); for (;;) pause(); }
    setpgid(a, a);
    pid_t b = fork();
    if (b == 0) for (;;) pause();
    CHECK("setpgid_joins_group", setpgid(b, a) == 0 && getpgid(b) == a && getpgid(a) == a && getpgrp() != a);
    errno = 0;
    CHECK("setpgid_rejects_foreign_group", setpgid(b, 99999) == -1 && errno == EPERM);
    CHECK("waitpid_group_filter", waitpid(-a, &st, WNOHANG) == 0 && waitpid(-getpid() - 5000, &st, WNOHANG) == -1);
    killpg(a, SIGTERM);
    int ended = 0;
    for (int i = 0; i < 2; i++) ended += waitpid(-a, &st, 0) > 0 && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM;
    CHECK("killpg_reaches_every_member", ended == 2);

    pid_t pid = fork();
    if (pid == 0) {
        pid_t me = getpid();
        int ok = setsid() == me && getsid(0) == me && getpgrp() == me && getsid(getppid()) != me;
        ok = ok && setsid() == -1 && errno == EPERM && setpgid(0, 0) == -1;
        // no one could continue this orphaned group: the terminal stop signal is ignored
        kill(me, SIGTSTP);
        _exit(ok ? 0 : 1);
    }
    CHECK("setsid_and_orphaned_group", wait_status(pid) == 0);
}

/* Session leader on a pty: background read -> SIGTTIN, foreground -> read, ^Z, ^C. */
static int pty_session(int slave) {
    int st;
    char buf[16];
    if (setsid() < 0 || mos_ioctl(slave, MOS_TTY_SET_CTTY, 0) || tcgetpgrp(slave) != getpid()) return 1;
    signal(SIGTTOU, SIG_IGN);
    pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        int n = read(slave, buf, sizeof buf);
        if (n != 3 || memcmp(buf, "hi\n", 3)) _exit(9);
        write(slave, "got\n", 4);
        for (;;) pause();
    }
    setpgid(pid, pid);
    if (waitpid(pid, &st, WUNTRACED) != pid || !WIFSTOPPED(st) || WSTOPSIG(st) != SIGTTIN) return 2;
    if (tcsetpgrp(slave, pid) || tcgetpgrp(slave) != pid) return 3;
    kill(pid, SIGCONT);
    write(slave, "ready\n", 6);
    if (waitpid(pid, &st, WUNTRACED) != pid || !WIFSTOPPED(st) || WSTOPSIG(st) != SIGTSTP) return 4; // ^Z
    kill(pid, SIGCONT);
    write(slave, "again\n", 6);
    if (waitpid(pid, &st, 0) != pid || !WIFSIGNALED(st) || WTERMSIG(st) != SIGINT) return 5;         // ^C
    if (tcsetpgrp(slave, getpgrp())) return 6;
    write(slave, "last\n", 5);
    for (;;) pause(); // until the terminal hangs up
}

static int expect_output(int master, const char* s) {
    static char all[1024];
    static size_t len;
    long end = mos_uptime_ms() + 10000;
    for (;;) {
        all[len] = 0;
        char* hit = strstr(all, s);
        if (hit) {
            len -= (size_t)(hit - all) + strlen(s);
            memmove(all, hit + strlen(s), len);
            return 1;
        }
        struct pollfd p = {master, POLLIN, 0};
        long left = end - mos_uptime_ms();
        if (left <= 0 || poll(&p, 1, (int)left) <= 0 || len > sizeof all - 200) return 0;
        ssize_t n = read(master, all + len, 100);
        if (n <= 0) return 0;
        len += (size_t)n;
    }
}

static void test_terminal_jobs(void) {
    int fds[2], st = 0;
    CHECK("pty_open", mos_pty_open(fds) == 0 && isatty(fds[1]));
    pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        _exit(pty_session(fds[1]));
    }
    close(fds[1]);
    int ok = expect_output(fds[0], "ready");
    write(fds[0], "hi\r", 3);
    ok = ok && expect_output(fds[0], "got");
    write(fds[0], "\x1a", 1);
    ok = ok && expect_output(fds[0], "again");
    write(fds[0], "\x03", 1);
    ok = ok && expect_output(fds[0], "last");
    CHECK("terminal_foreground_background", ok);
    close(fds[0]);
    if (!ok) { mos_sleep_ms(200); kill(pid, SIGKILL); }
    st = wait_status(pid);
    if (WIFEXITED(st)) printf("  pty session failed at step %d\n", WEXITSTATUS(st));
    CHECK("terminal_hangup_sighup", WIFSIGNALED(st) && WTERMSIG(st) == SIGHUP);
}

/* Window size: the emulator sets it on the master, the job sees SIGWINCH and reads it on its side. */
static volatile sig_atomic_t g_winch;
static void on_winch(int sig) { (void)sig; g_winch++; }

static int winsize_session(int slave) {
    struct winsize w;
    char msg[32];
    if (setsid() < 0 || mos_ioctl(slave, MOS_TTY_SET_CTTY, 0)) return 1;
    signal(SIGWINCH, on_winch);
    if (ioctl(slave, TIOCGWINSZ, &w) || w.ws_row || w.ws_col) return 2; /* not known yet */
    write(slave, "ready\n", 6);
    long end = mos_uptime_ms() + 10000;
    while (!g_winch && mos_uptime_ms() < end) mos_sleep_ms(10);
    if (!g_winch || ioctl(slave, TIOCGWINSZ, &w)) return 3;
    snprintf(msg, sizeof msg, "size %ux%u\n", w.ws_row, w.ws_col);
    write(slave, msg, strlen(msg));
    w.ws_row = 50;  /* the same size again: no signal */
    ioctl(slave, TIOCSWINSZ, &w);
    ioctl(slave, TIOCSWINSZ, &w);
    mos_sleep_ms(50);
    return g_winch == 2 ? 0 : 4;
}

static void test_winsize(void) {
    int fds[2], p[2];
    struct winsize w = {30, 100, 0, 0};
    CHECK("winsize_not_a_tty", pipe(p) == 0 && ioctl(p[0], TIOCGWINSZ, &w) == -1);
    close(p[0]);
    close(p[1]);
    if (mos_pty_open(fds)) { CHECK("winsize_pty", 0); return; }
    pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        _exit(winsize_session(fds[1]));
    }
    close(fds[1]);
    int ok = expect_output(fds[0], "ready");
    w.ws_row = 30;
    w.ws_col = 100;
    ok = ok && ioctl(fds[0], TIOCSWINSZ, &w) == 0 && expect_output(fds[0], "size 30x100");
    struct winsize m = {0, 0, 0, 0};
    int st = wait_status(pid);
    ok = ok && ioctl(fds[0], TIOCGWINSZ, &m) == 0 && m.ws_row == 50 && m.ws_col == 100;
    CHECK("winsize_sigwinch", ok && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    if (!(WIFEXITED(st) && WEXITSTATUS(st) == 0)) printf("  winsize session: status %#x\n", st);
    close(fds[0]);
}

/* ---- timers, descriptor flags, poll */
static void test_timers(void) {
    set_handler(SIGALRM, on_signal, 0);
    g_hits = 0;
    alarm(100);
    unsigned left = alarm(0);
    CHECK("alarm_cancel_returns_rest", left >= 99 && left <= 101 && alarm(0) == 0);
    long t0 = mos_uptime_ms();
    alarm(1);
    unsigned unslept = sleep(20);
    long dt = mos_uptime_ms() - t0;
    CHECK("alarm_interrupts_sleep", g_hits == 1 && g_last_sig == SIGALRM && dt >= 1000 && dt < 10000 && unslept > 9);

    struct itimerval it = {{0, 20000}, {0, 20000}}, off = {{0, 0}, {0, 0}}, cur;
    g_hits = 0;
    t0 = mos_uptime_ms();
    setitimer(ITIMER_REAL, &it, 0);
    while (g_hits < 5 && mos_uptime_ms() - t0 < 10000) pause();
    dt = mos_uptime_ms() - t0;
    getitimer(ITIMER_REAL, &cur);
    setitimer(ITIMER_REAL, &off, 0);
    CHECK("itimer_repeats", g_hits >= 5 && dt >= 100 && cur.it_interval.tv_usec == 20000 && cur.it_value.tv_usec <= 21000);
    signal(SIGALRM, SIG_DFL);

    pid_t pid = fork();
    if (pid == 0) {
        struct itimerval once = {{0, 0}, {0, 10000}};
        setitimer(ITIMER_REAL, &once, 0);
        for (;;) {}
    }
    int st = wait_status(pid);
    CHECK("sigalrm_default_terminates", WIFSIGNALED(st) && WTERMSIG(st) == SIGALRM);
}

static void test_restart(void) {
    struct itimerval once = {{0, 0}, {0, 50000}};
    int fds[2];
    char c = 0;
    pipe(fds);
    pid_t pid = fork();
    if (pid == 0) {
        mos_sleep_ms(300);
        write(fds[1], "r", 1);
        _exit(0);
    }
    set_handler(SIGALRM, on_signal, SA_RESTART);
    g_hits = 0;
    setitimer(ITIMER_REAL, &once, 0);
    ssize_t n = read(fds[0], &c, 1);
    CHECK("sa_restart_resumes_read", n == 1 && c == 'r' && g_hits == 1);
    wait_status(pid);
    signal(SIGALRM, SIG_DFL);
    close(fds[0]);
    close(fds[1]);
}

static void test_descriptors(void) {
    int p[2], q[2];
    int ok = pipe2(p, O_CLOEXEC) == 0 && fcntl(p[0], F_GETFD) == FD_CLOEXEC && fcntl(p[1], F_GETFD) == FD_CLOEXEC;
    pipe(q);
    ok = ok && fcntl(q[0], F_GETFD) == 0;
    CHECK("pipe2_cloexec", ok);
    int f = open("/etc/passwd", O_RDONLY | O_CLOEXEC);
    int d = fcntl(f, F_DUPFD, 40), e = fcntl(f, F_DUPFD_CLOEXEC, 40);
    CHECK("fcntl_dupfd", d == 40 && e == 41 && fcntl(d, F_GETFD) == 0 && fcntl(e, F_GETFD) == FD_CLOEXEC &&
                             fcntl(f, F_GETFD) == FD_CLOEXEC);
    int k = dup2(f, 42);
    fcntl(q[1], F_SETFD, FD_CLOEXEC);
    pid_t pid = fork(); // fork keeps them all; exec closes f, e, p[0], p[1], q[1]
    if (pid == 0) {
        char a[7][8];
        int v[7] = {f, e, p[0], p[1], q[1], q[0], k};
        for (int i = 0; i < 7; i++) snprintf(a[i], sizeof a[i], "%d", v[i]);
        execl("/bin/ptest", "ptest", "--fds", a[0], a[1], a[2], a[3], a[4], a[5], a[6], (char*)0);
        _exit(99);
    }
    int st = wait_status(pid);
    CHECK("exec_closes_cloexec_only", WIFEXITED(st) && WEXITSTATUS(st) == 0x60); // bits 5, 6 open
    CHECK("fork_and_parent_keep_cloexec", fcntl(p[0], F_GETFD) == FD_CLOEXEC);
    char c;
    errno = 0;
    ok = fcntl(q[0], F_SETFL, O_NONBLOCK) == 0 && (fcntl(q[0], F_GETFL) & O_NONBLOCK) && read(q[0], &c, 1) == -1 &&
         errno == EAGAIN;
    CHECK("fcntl_nonblock", ok);
    errno = 0;
    CHECK("fcntl_bad_fd", fcntl(63, F_GETFD) == -1 && errno == EBADF);
    close(f); close(d); close(e); close(k);
    close(p[0]); close(p[1]); close(q[0]); close(q[1]);
}

static int check_fds(int argc, char** argv) {
    int open_mask = 0;
    for (int i = 2; i < argc; i++)
        if (fcntl(atoi(argv[i]), F_GETFD) >= 0) open_mask |= 1 << (i - 2);
    return open_mask;
}

static void test_poll(void) {
    int a[2], b[2];
    char c;
    pipe(a);
    pipe(b);
    struct pollfd p[4] = {{a[0], POLLIN, 0}, {b[0], POLLIN, 0}, {a[1], POLLOUT, 0}, {-1, POLLIN, 7}};
    CHECK("poll_writable_and_ignored", poll(p, 4, 0) == 1 && p[2].revents == POLLOUT && !p[0].revents && !p[3].revents);
    long t0 = mos_uptime_ms();
    int r = poll(p, 2, 50);
    long dt = mos_uptime_ms() - t0;
    CHECK("poll_timeout", r == 0 && dt >= 50);
    pid_t pid = fork();
    if (pid == 0) {
        mos_sleep_ms(50);
        write(b[1], "x", 1);
        _exit(0);
    }
    r = poll(p, 2, 10000);
    CHECK("poll_wakes_on_data", r == 1 && p[1].revents == POLLIN && !p[0].revents);
    wait_status(pid);
    read(b[0], &c, 1);
    close(b[1]);
    CHECK("poll_hangup", poll(&p[1], 1, 10000) == 1 && p[1].revents == POLLHUP);
    struct pollfd bad = {63, POLLIN, 0};
    CHECK("poll_nval", poll(&bad, 1, -1) == 1 && bad.revents == POLLNVAL);

    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(a[0], &rd);
    struct timeval tv = {0, 20000};
    r = select(a[0] + 1, &rd, 0, 0, &tv);
    int empty = r == 0 && !FD_ISSET(a[0], &rd);
    write(a[1], "y", 1);
    FD_SET(a[0], &rd);
    r = select(a[0] + 1, &rd, 0, 0, 0);
    CHECK("select_timeout_and_ready", empty && r == 1 && FD_ISSET(a[0], &rd));
    read(a[0], &c, 1);

    set_handler(SIGALRM, on_signal, SA_RESTART); // poll reports EINTR even so
    struct itimerval once = {{0, 0}, {0, 30000}};
    setitimer(ITIMER_REAL, &once, 0);
    errno = 0;
    r = poll(p, 1, 10000);
    CHECK("poll_eintr", r == -1 && errno == EINTR);
    signal(SIGALRM, SIG_DFL);
    close(a[0]); close(a[1]); close(b[0]);
}

static void test_eintr_and_sigchld(void) {
    set_handler(SIGUSR1, on_signal, 0);
    int fds[2];
    pipe(fds);
    pid_t parent = getpid();
    pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        mos_sleep_ms(50);
        kill(parent, SIGUSR1);
        mos_sleep_ms(100); // keep the write end open: the parent's read stays blocked
        _exit(0);
    }
    close(fds[1]);
    g_hits = 0;
    char c;
    errno = 0;
    ssize_t r = read(fds[0], &c, 1);
    CHECK("blocking_read_eintr", r == -1 && errno == EINTR && g_hits == 1);
    close(fds[0]);
    wait_status(pid);

    // sigsuspend with SIGUSR1 blocked outside it
    sigset_t blk, empty, now;
    sigemptyset(&blk);
    sigaddset(&blk, SIGUSR1);
    sigemptyset(&empty);
    sigprocmask(SIG_BLOCK, &blk, 0);
    pid = fork();
    if (pid == 0) {
        mos_sleep_ms(30);
        kill(parent, SIGUSR1);
        _exit(0);
    }
    g_hits = 0;
    int sr = sigsuspend(&empty);
    sigprocmask(SIG_BLOCK, 0, &now);
    CHECK("sigsuspend_waits_and_restores_mask", sr == -1 && errno == EINTR && g_hits == 1 &&
                                                    sigismember(&now, SIGUSR1) == 1);
    sigprocmask(SIG_UNBLOCK, &blk, 0);
    wait_status(pid);
    signal(SIGUSR1, SIG_DFL);

    // SIGCHLD on child exit
    set_handler(SIGCHLD, on_signal, 0);
    g_hits = 0;
    pid = fork();
    if (pid == 0) _exit(0);
    for (int i = 0; i < 200 && !g_hits; i++) mos_sleep_ms(5);
    CHECK("sigchld_on_child_exit", g_hits >= 1 && g_last_sig == SIGCHLD);
    wait_status(pid);
    signal(SIGCHLD, SIG_DFL);
}

/* ---- address space layout, CPU affinity, random bytes */
static int print_addresses(void) {
    int local = 0;
    void* heap = malloc(64);
    printf("%p %p %p\n", (void*)&local, heap, (void*)print_addresses);
    return 0;
}

static int exec_addresses(char* out, size_t n) {
    int fds[2];
    pipe(fds);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(fds[1], 1);
        close(fds[0]);
        close(fds[1]);
        execl("/bin/ptest", "ptest", "--addr", (char*)0);
        _exit(99);
    }
    close(fds[1]);
    int total = 0, r;
    while ((r = read(fds[0], out + total, (int)n - 1 - total)) > 0) total += r;
    out[total] = 0;
    close(fds[0]);
    return wait_status(pid);
}

static void test_layout(void) {
    char a[128], b[128];
    exec_addresses(a, sizeof a);
    exec_addresses(b, sizeof b);
    void *sa, *ha, *ca, *sb, *hb, *cb;
    int ok = sscanf(a, "%p %p %p", &sa, &ha, &ca) == 3 && sscanf(b, "%p %p %p", &sb, &hb, &cb) == 3;
    printf("  exec 1: %s  exec 2: %s", a, b);
    CHECK("aslr_stack_and_heap_differ", ok && sa != sb && ha != hb);
    CHECK("aslr_code_moves", ok && ca != cb); // a static PIE image is relocated too
    // fork keeps the layout (the child is a copy)
    int local = 0;
    int fds[2];
    pipe(fds);
    pid_t pid = fork();
    if (pid == 0) {
        void* p = (void*)&local;
        write(fds[1], &p, sizeof p);
        _exit(0);
    }
    void* child = 0;
    read(fds[0], &child, sizeof child);
    close(fds[0]);
    close(fds[1]);
    wait_status(pid);
    CHECK("fork_keeps_layout", child == (void*)&local);
}

/* ---- IPC: ports and shared memory between processes */
static void test_ipc(void) {
    char name[32];
    snprintf(name, sizeof name, "ptest-%d", getpid());
    int port = mos_port_create(name, 0);
    CHECK("port_create_named", port > 0 && mos_port_lookup(name) == port);
    errno = 0;
    CHECK("port_name_unique", mos_port_create(name, 0) == -1 && errno == EEXIST);
    char buf[64];
    mos_port_msg_info info;
    errno = 0;
    CHECK("port_nowait_empty", mos_port_recv(port, buf, sizeof buf, MOS_PORT_NOWAIT, &info) == -1 && errno == EAGAIN);
    errno = 0;
    CHECK("port_timeout", mos_port_recv(port, buf, sizeof buf, 30, &info) == -1 && errno == ETIMEDOUT);
    /* a child sends two messages and shares memory; the kernel stamps its pid */
    int shm = mos_shm_create(8192);
    mos_map_info mi;
    char* mem = (char*)mos_shm_map(shm, &mi);
    pid_t parent = getpid();
    pid_t pid = fork();
    if (pid == 0) {
        int p = mos_port_lookup(name);
        if (mos_shm_map(shm, 0) || errno != EACCES) _exit(4); /* not granted to us (yet) */
        mos_port_send(p, "hello", 6);
        /* the parent grants us the shared memory, then tells us its id */
        char req[16];
        int reply_port = mos_port_create(0, 0);
        mos_port_send(p, &reply_port, sizeof reply_port);
        int id = -1;
        mos_port_msg_info ri;
        if (mos_port_recv(reply_port, &id, sizeof id, 3000, &ri) != sizeof id || ri.sender_pid != parent) _exit(2);
        char* m = (char*)mos_shm_map(id, 0);
        if (!m) _exit(3);
        strcpy(m + 4096, "written by the child");
        snprintf(req, sizeof req, "done");
        mos_port_send(p, req, 5);
        _exit(0);
    }
    int ok = mos_port_recv(port, buf, sizeof buf, 3000, &info) == 6 && !strcmp(buf, "hello") && info.sender_pid == pid;
    CHECK("port_message_and_sender_pid", ok);
    int child_port = 0;
    ok = mos_port_recv(port, &child_port, sizeof child_port, 3000, &info) == sizeof child_port;
    ok = ok && mos_shm_grant(shm, pid) == 0;
    mos_port_send(child_port, &shm, sizeof shm);
    ok = ok && mos_port_recv(port, buf, sizeof buf, 3000, &info) == 5 && !strcmp(buf, "done");
    CHECK("shm_shared_between_processes", ok && mi.size == 8192 && !strcmp(mem + 4096, "written by the child"));
    int st = wait_status(pid);
    CHECK("shm_grant_required_and_child_ok", WIFEXITED(st) && WEXITSTATUS(st) == 0);
    /* the child's port died with it */
    errno = 0;
    CHECK("port_dies_with_owner", mos_port_send(child_port, "x", 1) == -1 && errno == ENOENT);
    errno = 0;
    char big[MOS_PORT_MSG_MAX + 1];
    memset(big, 0, sizeof big);
    CHECK("port_message_size_limit", mos_port_send(port, big, sizeof big) == -1 && errno == EINVAL);
    /* a full queue reports EAGAIN */
    int sent = 0;
    while (mos_port_send(port, big, MOS_PORT_MSG_MAX) == 0 && sent < 1000) sent++;
    CHECK("port_full_queue_eagain", errno == EAGAIN && sent > 10 && sent < 1000);
    mos_shm_unmap(mem);
    mos_shm_release(shm);
    CHECK("port_destroy", mos_port_destroy(port) == 0 && mos_port_lookup(name) == -1);
}

/* ---- users and permissions: a child drops to uid 1000 / gid 100 (ptest runs as root) */
static int try_open(const char* path, int flags) {
    int fd = open(path, flags, 0644);
    if (fd >= 0) { close(fd); return 0; }
    return errno;
}

static int perm_child(void) {
    int bad = 0;
#define EXPECT(cond) do { if (!(cond)) { printf("  permission check failed: %s\n", #cond); bad++; } } while (0)
    gid_t none[1] = {0};
    EXPECT(setgroups(0, none) == 0);
    EXPECT(setgid(100) == 0 && setuid(1000) == 0);
    EXPECT(getuid() == 1000 && geteuid() == 1000 && getgid() == 100);
    errno = 0;
    EXPECT(setuid(0) == -1 && errno == EPERM);               /* no way back */
    EXPECT(setgroups(0, none) == -1 && errno == EPERM);
    EXPECT(try_open("/etc/shadow", O_RDONLY) == EACCES);
    EXPECT(access("/etc/shadow", R_OK) == -1 && access("/etc/passwd", R_OK) == 0);
    EXPECT(try_open("/etc/passwd", O_RDONLY) == 0 && try_open("/etc/passwd", O_WRONLY) == EACCES);
    EXPECT(try_open("/bin/new-file", O_WRONLY | O_CREAT) == EACCES);   /* /bin not writable */
    EXPECT(unlink("/bin/sh") == -1 && errno == EACCES);
    EXPECT(chdir("/root") == -1 && errno == EACCES);                  /* 0700 root */
    EXPECT(try_open("/root/.x", O_RDONLY) == EACCES);                 /* no search permission */
    /* own files in sticky /tmp, with the umask applied */
    umask(077);
    EXPECT(try_open("/tmp/pt-user", O_WRONLY | O_CREAT) == 0);
    struct stat st;
    EXPECT(stat("/tmp/pt-user", &st) == 0 && st.st_uid == 1000 && st.st_gid == 100 && (st.st_mode & 0777) == 0600);
    EXPECT(chmod("/tmp/pt-user", 0640) == 0);
    EXPECT(chown("/tmp/pt-user", 0, (gid_t)-1) == -1 && errno == EPERM); /* only root gives files away */
    EXPECT(unlink("/tmp/pt-user") == 0);
    /* root's files in /tmp: sticky bit protects them, mode bits protect their content */
    EXPECT(unlink("/tmp/pt-root") == -1 && errno == EPERM);
    EXPECT(rename("/tmp/pt-root", "/tmp/pt-mine") == -1 && errno == EPERM);
    EXPECT(chmod("/tmp/pt-root", 0666) == -1 && errno == EPERM);
    EXPECT(try_open("/tmp/pt-root", O_RDONLY) == EACCES);              /* 0600 */
    EXPECT(try_open("/tmp/pt-group", O_RDONLY) == 0);                  /* 0640, group users */
    EXPECT(try_open("/tmp/pt-group", O_WRONLY) == EACCES);
    /* execute permission */
    EXPECT(execl("/tmp/pt-noexec", "x", (char*)0) == -1 && errno == EACCES);
    /* signals and privileged calls */
    EXPECT(kill(getppid(), 0) == -1 && errno == EPERM);             /* the parent runs as root */
    EXPECT(mos_poweroff(0) == -1 && errno == EPERM);
    mos_map_info fb;
    EXPECT(mos_fb_acquire(&fb) == -1 && errno == EPERM);
    /* a setuid-root program runs with euid 0 */
    int fds[2];
    pipe(fds);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(fds[1], 1);
        execl("/tmp/pt-suid-whoami", "whoami", (char*)0);
        _exit(9);
    }
    close(fds[1]);
    char out[32] = {0};
    int n, total = 0;
    while ((n = read(fds[0], out + total, sizeof out - 1 - total)) > 0) total += n;
    close(fds[0]);
    EXPECT(wait_status(pid) == 0 && !strcmp(out, "root\n"));
#undef EXPECT
    return bad;
}

static int copy_file(const char* from, const char* to) {
    int in = open(from, O_RDONLY), out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    char buf[4096];
    int n, ok = in >= 0 && out >= 0;
    while (ok && (n = read(in, buf, sizeof buf)) > 0) ok = write(out, buf, n) == n;
    if (in >= 0) close(in);
    if (out >= 0) close(out);
    return ok ? 0 : -1;
}

/* ---- capabilities: each case runs in a child that changes its own sets */
#define CAPB(c) MOS_CAP_BIT(MOS_CAP_##c)

static int cap_eff(uint64_t eff) {
    mos_caps c;
    if (mos_cap_get(0, &c) < 0) return -1;
    c.effective = eff;
    return mos_cap_set(&c);
}

/* bind a TCP (v4) or UDP (v6) socket to port; 0 or errno */
static int try_bind(int v6, int port) {
    int s = socket(v6 ? AF_INET6 : AF_INET, v6 ? SOCK_DGRAM : SOCK_STREAM, 0);
    if (s < 0) return errno;
    int r;
    if (v6) {
        struct sockaddr_in6 a;
        memset(&a, 0, sizeof a);
        a.sin6_family = AF_INET6;
        a.sin6_port = htons(port);
        r = bind(s, (struct sockaddr*)&a, sizeof a);
    } else {
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        r = bind(s, (struct sockaddr*)&a, sizeof a);
    }
    int e = r ? errno : 0;
    close(s);
    return e;
}

/* run argv with stdout into out; the exit status */
static int run_capture(char* const* argv, char* out, int cap, int (*before)(void)) {
    int fds[2];
    if (pipe(fds)) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], 1);
        if (before && before()) _exit(8);
        execv(argv[0], argv);
        _exit(9);
    }
    close(fds[1]);
    int n, total = 0;
    while (total < cap - 1 && (n = read(fds[0], out + total, cap - 1 - total)) > 0) total += n;
    out[total] = 0;
    close(fds[0]);
    return wait_status(pid);
}

static int drop_chown_bound(void) { return mos_cap_bound_drop(CAPB(CHOWN)); }

static int inherit_then_user(void) {
    mos_caps c;
    if (mos_cap_get(0, &c) < 0) return 1;
    c.inheritable = CAPB(KILL) | CAPB(NET_BIND_SERVICE);
    if (mos_cap_set(&c) || mos_cap_keep(1)) return 2;
    gid_t none[1] = {0};
    if (setgroups(0, none) || setgid(100) || setuid(1000)) return 3;
    return 0;
}

static int cap_child(int which) {
    mos_caps c;
    switch (which) {
    case 0: /* without CAP_CHOWN, root may not give files away; raising it again from permitted */
        if (cap_eff(MOS_CAP_ALL & ~CAPB(CHOWN))) return 1;
        if (!(chown("/tmp/pt-cap", 1000, (gid_t)-1) == -1 && errno == EPERM)) return 2;
        if (cap_eff(MOS_CAP_ALL) || chown("/tmp/pt-cap", 1000, (gid_t)-1)) return 3;
        return 0;
    case 1: /* DAC: no override reads nothing; READ_SEARCH reads but does not write */
        if (cap_eff(MOS_CAP_ALL & ~(CAPB(DAC_OVERRIDE) | CAPB(DAC_READ_SEARCH)))) return 1;
        if (try_open("/tmp/pt-cap", O_RDONLY) != EACCES) return 2;
        if (try_open("/root/.profile", O_RDONLY) != EACCES && try_open("/root/.profile", O_RDONLY) != ENOENT)
            return 3;
        if (cap_eff(CAPB(DAC_READ_SEARCH))) return 4;
        if (try_open("/tmp/pt-cap", O_RDONLY) != 0 || try_open("/tmp/pt-cap", O_WRONLY) != EACCES) return 5;
        return 0;
    case 2: { /* setuid away from root clears everything */
        gid_t none[1] = {0};
        if (setgroups(0, none) || setgid(100) || setuid(1000)) return 1;
        if (mos_cap_get(0, &c) || c.effective || c.permitted) return 2;
        if (try_bind(0, 999) != EACCES || try_bind(1, 998) != EACCES) return 3;
        if (cap_eff(CAPB(KILL)) != -1 || errno != EPERM) return 4; /* nothing permitted to raise */
        return 0;
    }
    case 3: { /* keepcaps: the permitted set stays, effective is raised by choice */
        gid_t none[1] = {0};
        if (mos_cap_keep(1) || setgroups(0, none) || setgid(100) || setuid(1000)) return 1;
        if (mos_cap_get(0, &c) || c.effective || c.permitted != MOS_CAP_ALL) return 2;
        if (try_bind(0, 999) != EACCES) return 3;
        if (kill(getppid(), 0) != -1 || errno != EPERM) return 4;
        if (cap_eff(CAPB(NET_BIND_SERVICE) | CAPB(KILL))) return 5;
        if (try_bind(0, 999) || try_bind(1, 998)) return 6;
        if (kill(getppid(), 0)) return 7;
        if (try_open("/etc/shadow", O_RDONLY) != EACCES) return 8; /* DAC not raised */
        return 0;
    }
    case 4: /* permitted only shrinks; dropping from the bounding set needs SETPCAP */
        if (mos_cap_get(0, &c)) return 1;
        c.permitted &= ~CAPB(KILL), c.effective &= ~CAPB(KILL);
        if (mos_cap_set(&c)) return 2;
        c.permitted |= CAPB(KILL);
        if (mos_cap_set(&c) != -1 || errno != EPERM) return 3;
        c.permitted &= ~CAPB(KILL), c.effective = CAPB(KILL);
        if (mos_cap_set(&c) != -1 || errno != EPERM) return 4;  /* effective beyond permitted */
        if (cap_eff(MOS_CAP_ALL & ~CAPB(KILL) & ~CAPB(SETPCAP))) return 5;
        if (mos_cap_bound_drop(CAPB(CHOWN)) != -1 || errno != EPERM) return 6;
        return 0;
    }
    return 99;
}

static void test_capabilities(void) {
    if (geteuid() != 0) return;
    mos_caps c;
    CHECK("caps_root_full", mos_cap_get(0, &c) == 0 && c.effective == MOS_CAP_ALL && c.permitted == MOS_CAP_ALL &&
                                c.bounding == MOS_CAP_ALL && c.inheritable == 0 && !c.keepcaps);
    int fd = open("/proc/self/status", O_RDONLY);
    char buf[2048] = {0};
    if (fd >= 0) {
        int n = read(fd, buf, sizeof buf - 1);
        if (n > 0) buf[n] = 0;
        close(fd);
    }
    CHECK("caps_proc_status", strstr(buf, "CapEff:\t00000000016815ff") && strstr(buf, "CapInh:\t0000000000000000"));
    fd = open("/tmp/pt-cap", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    write(fd, "x", 1);
    close(fd);
    chown("/tmp/pt-cap", 1000, 100);
    static const char* const names[] = {"caps_chown", "caps_dac", "caps_setuid_clears", "caps_keepcaps_bind",
                                        "caps_no_raise"};
    for (int i = 0; i < 5; i++) {
        pid_t pid = fork();
        if (pid == 0) _exit(cap_child(i));
        int st = wait_status(pid);
        if (!(WIFEXITED(st) && WEXITSTATUS(st) == 0)) printf("  %s: step %d\n", names[i], WEXITSTATUS(st));
        CHECK(names[i], WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }
    unlink("/tmp/pt-cap");
    CHECK("caps_root_unchanged", mos_cap_get(0, &c) == 0 && c.effective == MOS_CAP_ALL && try_bind(0, 997) == 0);
    /* execve: the bounding set limits what a root program gets back */
    char out[512];
    char* show[] = {"/bin/caps", 0};
    int st = run_capture(show, out, sizeof out, drop_chown_bound);
    CHECK("caps_bounding_exec", st == 0 && !strstr(out, "chown") && strstr(out, "permitted   dac_override,"));
    /* a non-root program keeps permitted & inheritable */
    st = run_capture(show, out, sizeof out, inherit_then_user);
    CHECK("caps_inheritable_exec", st == 0 && strstr(out, "effective   kill,net_bind_service\n") &&
                                       strstr(out, "permitted   kill,net_bind_service\n"));
    st = run_capture(show, out, sizeof out, 0);
    CHECK("caps_tool_root", st == 0 && strstr(out, "effective   all\n") && strstr(out, "inheritable none\n"));
    if (getpwnam("user")) {
        char* as_user[] = {"/bin/caps", "-u", "user", "-k", "net_bind_service", "/bin/caps", 0};
        st = run_capture(as_user, out, sizeof out, 0);
        CHECK("caps_tool_user", st == 0 && strstr(out, "effective   net_bind_service\n") &&
                                    strstr(out, "bounding    all\n"));
        char* dropped[] = {"/bin/caps", "-d", "chown,kill", "/bin/caps", 0};
        st = run_capture(dropped, out, sizeof out, 0);
        CHECK("caps_tool_drop", st == 0 && strstr(out, "effective   dac_override,") && !strstr(out, "chown") &&
                                    !strstr(out, ",kill"));
    }
}

/* Disk quotas: run as uid 1000 (no capabilities) against limits a little above its usage. */
static int quota_get(uint32_t uid, mos_quota* q) {
    memset(q, 0, sizeof *q);
    q->uid = uid;
    return mos_quotactl(MOS_QUOTA_GET, "/tmp", q, 0);
}

static int quota_set(uint32_t uid, uint64_t kib, uint64_t files) {
    mos_quota q = {0};
    q.uid = uid;
    q.space_limit = kib;
    q.inode_limit = files;
    return mos_quotactl(MOS_QUOTA_SET, "/tmp", &q, 0);
}

static int quota_child(void) {
    gid_t none[1];
    if (setgroups(0, none) || setgid(100) || setuid(1000)) return 1;
    static char blk[4096];
    memset(blk, 'q', sizeof blk);
    int r = 0, fd = open("/tmp/pt-q/a", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    for (int k = 0; k < 4 && fd >= 0; k++)
        if (write(fd, blk, sizeof blk) != (ssize_t)sizeof blk) r |= 2;
    if (fd < 0) r |= 2;
    else close(fd);
    /* more than the space left: stops with EDQUOT */
    fd = open("/tmp/pt-q/b", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    long total = 0;
    int err = 0;
    for (int k = 0; k < 32 && fd >= 0; k++) {
        ssize_t w = write(fd, blk, sizeof blk);
        if (w < 0) { err = errno; break; }
        total += w;
        if (w < (ssize_t)sizeof blk) { err = write(fd, blk, sizeof blk) < 0 ? errno : 0; break; }
    }
    if (fd < 0 || err != EDQUOT || total >= 32 * 4096) r |= 4;
    if (fd >= 0) close(fd);
    /* inodes: two more files fit, the third does not */
    int c = open("/tmp/pt-q/c", O_WRONLY | O_CREAT, 0644), d = open("/tmp/pt-q/d", O_WRONLY | O_CREAT, 0644);
    if (c < 0 || d < 0) r |= 8;
    if (c >= 0) close(c);
    if (d >= 0) close(d);
    errno = 0;
    if (open("/tmp/pt-q/e", O_WRONLY | O_CREAT, 0644) >= 0 || errno != EDQUOT) r |= 8;
    errno = 0;
    if (mkdir("/tmp/pt-q/f", 0755) == 0 || errno != EDQUOT) r |= 8;
    /* its own usage may be read, others' not; no limits may be set */
    mos_quota q;
    if (quota_get(1000, &q) || !q.space_limit || q.space > q.space_limit) r |= 16;
    if (quota_get(0, &q) == 0 || errno != EPERM || quota_set(1000, 0, 0) == 0 || errno != EPERM) r |= 16;
    return r;
}

static void test_quotas(void) {
    if (geteuid() != 0) return;
    mos_quota base, q;
    system("rm -rf /tmp/pt-q");
    int ok = mkdir("/tmp/pt-q", 0755) == 0 && chown("/tmp/pt-q", 1000, 100) == 0;
    ok = ok && quota_get(1000, &base) == 0;
    CHECK("quota_get", ok && base.space_limit == 0 && base.inode_limit == 0 && base.inodes > 0);
    /* 10 blocks and 4 inodes above the current usage */
    ok = ok && quota_set(1000, base.space + 40, base.inodes + 4) == 0 && quota_get(1000, &q) == 0;
    CHECK("quota_set", ok && q.space_limit == base.space + 40 && q.inode_limit == base.inodes + 4);
    static mos_quota list[MOS_QUOTA_MAX];
    int n = mos_quotactl(MOS_QUOTA_LIST, "/tmp", list, MOS_QUOTA_MAX), found = 0;
    for (int k = 0; k < n; k++) found |= list[k].uid == 1000;
    CHECK("quota_list", n >= 1 && found);
    pid_t pid = fork();
    if (pid == 0) _exit(quota_child());
    int st = 0;
    waitpid(pid, &st, 0);
    int code = WIFEXITED(st) ? WEXITSTATUS(st) : 255;
    if (code) printf("  quota child: %d\n", code);
    CHECK("quota_space_edquot", !(code & (1 | 2 | 4)));
    CHECK("quota_inode_edquot", !(code & (1 | 8)));
    CHECK("quota_permissions", !(code & (1 | 16)));
    /* root is not limited: a file given to the user goes over its limit */
    int fd = open("/tmp/pt-q/root", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    static char blk[4096];
    ok = fd >= 0;
    for (int k = 0; k < 16 && ok; k++) ok = write(fd, blk, sizeof blk) == (ssize_t)sizeof blk;
    if (fd >= 0) close(fd);
    mos_quota before;
    ok = ok && quota_get(1000, &before) == 0 && chown("/tmp/pt-q/root", 1000, 100) == 0 && quota_get(1000, &q) == 0;
    CHECK("quota_chown_moves", ok && q.space >= before.space + 64 && q.space <= before.space + 68 &&
                                   q.inodes == before.inodes + 1);
    CHECK("quota_root_exempt", ok && q.space > q.space_limit);
    /* removing the files gives the space and inodes back */
    system("rm -rf /tmp/pt-q/*");
    ok = quota_get(1000, &q) == 0;
    CHECK("quota_freed", ok && q.space <= base.space + 4 && q.inodes == base.inodes); /* the directory keeps its block */
    char out[512] = {0};
    char* qa[] = {"/bin/quota", "-u", "user", "/tmp", 0};
    run_capture(qa, out, sizeof out, 0);
    CHECK("quota_tool", strstr(out, "user ") && strstr(out, "files"));
    ok = quota_set(1000, 0, 0) == 0 && quota_get(1000, &q) == 0;
    CHECK("quota_remove", ok && q.space_limit == 0 && q.inode_limit == 0);
    errno = 0;
    CHECK("quota_not_mosfs", quota_get(0, &q) == 0 && mos_quotactl(MOS_QUOTA_GET, "/proc", &q, 0) < 0 &&
                                 errno == EOPNOTSUPP);
    system("rm -rf /tmp/pt-q");
}

static void test_permissions(void) {
    if (geteuid() != 0) {
        printf("  not root: permission tests skipped\n");
        return;
    }
    int fd = open("/tmp/pt-root", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    write(fd, "secret", 6);
    close(fd);
    fd = open("/tmp/pt-group", O_WRONLY | O_CREAT | O_TRUNC, 0640);
    close(fd);
    chown("/tmp/pt-group", 0, 100);
    fd = open("/tmp/pt-noexec", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    close(fd);
    copy_file("/bin/whoami", "/tmp/pt-suid-whoami");
    chmod("/tmp/pt-suid-whoami", 04755);
    struct stat st;
    CHECK("root_sets_setuid_bit", stat("/tmp/pt-suid-whoami", &st) == 0 && (st.st_mode & 07777) == 04755 &&
                                      stat("/tmp/pt-group", &st) == 0 && st.st_gid == 100);
    pid_t pid = fork();
    if (pid == 0) _exit(perm_child());
    int status = wait_status(pid);
    CHECK("unprivileged_user_restricted", WIFEXITED(status) && WEXITSTATUS(status) == 0);
    unlink("/tmp/pt-root");
    unlink("/tmp/pt-group");
    unlink("/tmp/pt-noexec");
    unlink("/tmp/pt-suid-whoami");
    CHECK("root_cleans_up", access("/tmp/pt-root", F_OK) == -1);
}

static void test_affinity(void) {
    unsigned long mask = 0;
    int cpus = 0, pinned_ok = mos_get_affinity_mask(0, &mask) == 0 && (long)mask == mos_get_affinity(0);
    for (int c = 0; c < 64; c++) {
        if (!(mask & (1UL << c))) continue;
        cpus++;
        if (mos_set_affinity(0, 1UL << c)) { pinned_ok = 0; break; }
        for (int i = 0; i < 200 && pinned_ok; i++) {
            if (sched_getcpu() != c) pinned_ok = 0;
            sched_yield();
        }
    }
    mos_set_affinity(0, mask);
    printf("  %d CPU(s) in the affinity mask\n", cpus);
    CHECK("affinity_pins_thread", mask && cpus >= 1 && pinned_ok);
    errno = 0;
    CHECK("affinity_rejects_empty_mask", mos_set_affinity(0, 0) == -1 && errno == EINVAL);
    unsigned char r1[32], r2[32];
    CHECK("getrandom", getrandom(r1, sizeof r1, 0) == 32 && getrandom(r2, sizeof r2, 0) == 32 && memcmp(r1, r2, 32));
}

/* /proc: generated text files */
static int read_text(const char* path, char* buf, int n) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int k = 0, r;
    while (k < n - 1 && (r = (int)read(fd, buf + k, n - 1 - k)) > 0) k += r;
    buf[k] = 0;
    close(fd);
    return k;
}

static void test_procfs(void) {
    char buf[4096], path[64];
    CHECK("proc_meminfo", read_text("/proc/meminfo", buf, sizeof buf) > 0 && strstr(buf, "MemTotal:"));
    snprintf(path, sizeof path, "/proc/%d/status", (int)getpid());
    int ok = read_text(path, buf, sizeof buf) > 0;
    char want[32];
    snprintf(want, sizeof want, "Pid:\t%d\n", (int)getpid());
    CHECK("proc_pid_status", ok && strstr(buf, "Name:\tptest") && strstr(buf, want));
    long rss = -1;
    char* v = strstr(buf, "VmRSS:");
    if (v) rss = strtol(v + 6, 0, 10);
    CHECK("proc_rss_counted", rss > 0);
    read_text("/proc/self/status", buf, sizeof buf);
    CHECK("proc_self", strstr(buf, want) != 0);
    char* big = mos_mmap(1 << 20, MOS_PROT_READ | MOS_PROT_WRITE);
    read_text("/proc/self/maps", buf, sizeof buf);
    char addr[32];
    snprintf(addr, sizeof addr, "%012lx-%012lx rw-p", (unsigned long)big, (unsigned long)big + (1 << 20));
    CHECK("proc_maps", big && strstr(buf, addr) && strstr(buf, "[stack]"));
    mos_munmap(big, 1 << 20);
    int fd = open("/proc/meminfo", O_RDWR);
    CHECK("proc_read_only", fd < 0);
    CHECK("proc_missing_pid", open("/proc/999999/status", O_RDONLY) < 0 && errno == ENOENT);
    fd = open("/proc", O_RDONLY | O_DIRECTORY);
    int self = 0, mine = 0;
    char me[16];
    snprintf(me, sizeof me, "%d", (int)getpid());
    if (fd >= 0) {
        mos_dirent d[16];
        int n;
        while ((n = mos_readdir(fd, d, 16)) > 0)
            for (int i = 0; i < n; i++) {
                if (!strcmp(d[i].name, "self")) self = 1;
                if (!strcmp(d[i].name, me)) mine = 1;
            }
        close(fd);
    }
    CHECK("proc_readdir", self && mine);
}

/* mmap of files: private copies and shared write-back */
/* ---- Unix domain sockets */
static socklen_t un_addr(struct sockaddr_un* a, const char* name, int abstract) {
    memset(a, 0, sizeof *a);
    a->sun_family = AF_UNIX;
    size_t l = strlen(name);
    if (abstract) {
        memcpy(a->sun_path + 1, name, l);
        return (socklen_t)(2 + 1 + l);
    }
    memcpy(a->sun_path, name, l);
    return (socklen_t)(2 + l + 1);
}

static int read_full(int fd, char* buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, buf + got, n - got);
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

/* ---- sendmsg/recvmsg and SCM_RIGHTS descriptor passing */
static ssize_t send_fds(int sock, const void* data, size_t len, const int* fds, int n) {
    struct iovec iov = {(void*)data, len};
    union { struct cmsghdr h; char buf[CMSG_SPACE(4 * sizeof(int))]; } ctl;
    struct msghdr m;
    memset(&m, 0, sizeof m);
    memset(&ctl, 0, sizeof ctl);
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    if (n) {
        m.msg_control = ctl.buf;
        m.msg_controllen = CMSG_SPACE(n * sizeof(int));
        struct cmsghdr* c = CMSG_FIRSTHDR(&m);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(n * sizeof(int));
        memcpy(CMSG_DATA(c), fds, n * sizeof(int));
    }
    return sendmsg(sock, &m, 0);
}

/* Receive into buf; up to max descriptors land in fds (*n of them); ctlsize 0 = room for max. */
static ssize_t recv_fds(int sock, void* buf, size_t len, int* fds, int max, int* n, size_t ctlsize, int* mflags) {
    struct iovec iov = {buf, len};
    union { struct cmsghdr h; char buf[CMSG_SPACE(4 * sizeof(int))]; } ctl;
    struct msghdr m;
    memset(&m, 0, sizeof m);
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    m.msg_control = ctl.buf;
    m.msg_controllen = ctlsize ? ctlsize : CMSG_SPACE(max * sizeof(int));
    ssize_t r = recvmsg(sock, &m, 0);
    *n = 0;
    if (mflags) *mflags = m.msg_flags;
    for (struct cmsghdr* c = CMSG_FIRSTHDR(&m); r >= 0 && c; c = CMSG_NXTHDR(&m, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
        int k = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        for (int i = 0; i < k && *n < max; i++) memcpy(&fds[(*n)++], CMSG_DATA(c) + i * sizeof(int), sizeof(int));
    }
    return r;
}

static void test_scm_rights(void) {
    int sv[2];
    char buf[64];
    int fds[4], n = 0, mflags = 0;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) { CHECK("scm_setup", 0); return; }

    /* a pipe created after fork reaches the child only through the socket */
    pid_t pid = fork();
    if (pid == 0) {
        close(sv[0]);
        int got = 0, fd = -1;
        ssize_t r = recv_fds(sv[1], buf, sizeof buf, &fd, 1, &got, 0, 0);
        _exit(r == 1 && got == 1 && write(fd, "via-fd", 6) == 6 ? 0 : 1);
    }
    int pf[2];
    int ok = pipe(pf) == 0 && send_fds(sv[0], "p", 1, &pf[1], 1) == 1;
    if (ok) close(pf[1]);
    ok = ok && read_full(pf[0], buf, 6) == 0 && !memcmp(buf, "via-fd", 6);
    int st = wait_status(pid);
    CHECK("scm_rights_to_child", ok && WIFEXITED(st) && WEXITSTATUS(st) == 0 && read(pf[0], buf, 1) == 0);
    close(pf[0]);

    /* two descriptors in one message; a read stops at the next message carrying descriptors */
    int a[2], b[2];
    ok = pipe(a) == 0 && pipe(b) == 0;
    int two[2] = {a[1], b[1]};
    ok = ok && send_fds(sv[0], "A", 1, two, 2) == 1 && send_fds(sv[0], "B", 1, &a[1], 1) == 1;
    ok = ok && recv_fds(sv[1], buf, sizeof buf, fds, 4, &n, 0, 0) == 1 && buf[0] == 'A' && n == 2;
    if (ok) {
        ok = write(fds[0], "1", 1) == 1 && write(fds[1], "2", 1) == 1 && read(a[0], buf, 1) == 1 && buf[0] == '1' &&
             read(b[0], buf + 1, 1) == 1 && buf[1] == '2';
        close(fds[0]);
        close(fds[1]);
    }
    CHECK("scm_rights_two_fds", ok);
    ok = recv_fds(sv[1], buf, sizeof buf, fds, 4, &n, 0, 0) == 1 && buf[0] == 'B' && n == 1;
    if (n) close(fds[0]);
    CHECK("scm_rights_message_boundary", ok);

    /* a plain recv closes the descriptors that came with the data */
    ok = send_fds(sv[0], "x", 1, &b[1], 1) == 1;
    close(b[1]);
    ok = ok && recv(sv[1], buf, sizeof buf, 0) == 1 && read(b[0], buf, 1) == 0;
    CHECK("scm_rights_plain_recv_closes", ok);
    close(b[0]);

    /* not enough control room: MSG_CTRUNC, the extra descriptor is closed */
    int two_a[2] = {a[1], a[1]};
    ok = send_fds(sv[0], "y", 1, two_a, 2) == 1 &&
         recv_fds(sv[1], buf, sizeof buf, fds, 4, &n, CMSG_LEN(sizeof(int)), &mflags) == 1 && n == 1 &&
         (mflags & MSG_CTRUNC);
    if (n) close(fds[0]);
    CHECK("scm_rights_ctrunc", ok);
    close(a[1]);
    CHECK("scm_rights_all_closed", read(a[0], buf, 1) == 0);
    close(a[0]);

    int bad = 999;
    CHECK("scm_rights_bad_fd", send_fds(sv[0], "z", 1, &bad, 1) == -1 && errno == EBADF);

    /* scatter-gather without control data */
    struct iovec out[2] = {{"abc", 3}, {"defg", 4}};
    struct msghdr m;
    memset(&m, 0, sizeof m);
    m.msg_iov = out;
    m.msg_iovlen = 2;
    ok = sendmsg(sv[0], &m, 0) == 7;
    char p1[3], p2[10];
    struct iovec in[2] = {{p1, sizeof p1}, {p2, sizeof p2}};
    memset(&m, 0, sizeof m);
    m.msg_iov = in;
    m.msg_iovlen = 2;
    ok = ok && recvmsg(sv[1], &m, 0) == 7 && !memcmp(p1, "abc", 3) && !memcmp(p2, "defg", 4) && m.msg_controllen == 0;
    CHECK("sendmsg_scatter_gather", ok);
    close(sv[0]);
    close(sv[1]);

    /* sendmsg/recvmsg with addresses on a UDP loopback socket; descriptors are refused there */
    int u = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(5303);
    sa.sin_addr.s_addr = htonl(0x7F000001);
    ok = u >= 0 && bind(u, (struct sockaddr*)&sa, sizeof sa) == 0;
    memset(&m, 0, sizeof m);
    m.msg_name = &sa;
    m.msg_namelen = sizeof sa;
    m.msg_iov = out;
    m.msg_iovlen = 2;
    ok = ok && sendmsg(u, &m, 0) == 7;
    struct sockaddr_in from;
    memset(&from, 0, sizeof from);
    memset(&m, 0, sizeof m);
    m.msg_name = &from;
    m.msg_namelen = sizeof from;
    m.msg_iov = in;
    m.msg_iovlen = 2;
    ok = ok && recvmsg(u, &m, 0) == 7 && !memcmp(p1, "abc", 3) && !memcmp(p2, "defg", 4) &&
         from.sin_addr.s_addr == htonl(0x7F000001) && from.sin_port == htons(5303) && m.msg_namelen == sizeof from;
    CHECK("sendmsg_udp_loopback", ok);
    int zero = 0;
    CHECK("scm_rights_not_on_udp", u >= 0 && send_fds(u, "q", 1, &zero, 1) == -1 && errno == EINVAL);
    if (u >= 0) close(u);
}

static void test_unix_sockets(void) {
    int sv[2];
    int ok = socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0;
    char buf[64];
    if (ok) {
        ok = write(sv[0], "hello", 5) == 5 && read(sv[1], buf, sizeof buf) == 5 && !memcmp(buf, "hello", 5) &&
             write(sv[1], "back", 4) == 4 && read(sv[0], buf, sizeof buf) == 4 && !memcmp(buf, "back", 4);
    }
    CHECK("unix_socketpair_stream", ok);
    if (ok) {
        struct pollfd pf = {sv[1], POLLIN, 0};
        int idle = poll(&pf, 1, 0) == 0;
        write(sv[0], "x", 1);
        CHECK("unix_poll", idle && poll(&pf, 1, 0) == 1 && (pf.revents & POLLIN));
        read(sv[1], buf, 1);
        int fl = fcntl(sv[1], F_GETFL);
        fcntl(sv[1], F_SETFL, fl | O_NONBLOCK);
        CHECK("unix_nonblock", read(sv[1], buf, 1) == -1 && errno == EAGAIN);
        fcntl(sv[1], F_SETFL, fl);
        shutdown(sv[0], SHUT_WR);
        CHECK("unix_shutdown_eof", read(sv[1], buf, 1) == 0 && write(sv[1], "y", 1) == 1 && read(sv[0], buf, 1) == 1);
        close(sv[0]);
        CHECK("unix_epipe", send(sv[1], "z", 1, MSG_NOSIGNAL) == -1 && errno == EPIPE);
        close(sv[1]);
    }

    /* a large transfer through the 64 KiB ring, from a child */
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0) {
        enum { BIG = 300000 };
        pid_t pid = fork();
        if (pid == 0) {
            close(sv[0]);
            static char out[BIG];
            for (int i = 0; i < BIG; i++) out[i] = (char)(i * 7);
            _exit(write(sv[1], out, BIG) == BIG ? 0 : 1);
        }
        close(sv[1]);
        static char in[BIG];
        ok = read_full(sv[0], in, BIG) == 0;
        for (int i = 0; ok && i < BIG; i++) ok = in[i] == (char)(i * 7);
        int st = 0;
        waitpid(pid, &st, 0);
        CHECK("unix_large_transfer", ok && WIFEXITED(st) && WEXITSTATUS(st) == 0 && read(sv[0], buf, 1) == 0);
        close(sv[0]);
    }

    /* named stream socket: listen, connect from a child, accept */
    const char* path = "/tmp/ptest.sock";
    struct sockaddr_un a;
    socklen_t al = un_addr(&a, path, 0);
    int l = socket(AF_UNIX, SOCK_STREAM, 0);
    ok = l >= 0 && bind(l, (struct sockaddr*)&a, al) == 0 && listen(l, 4) == 0;
    CHECK("unix_bind_listen", ok);
    if (ok) {
        int l2 = socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK("unix_addr_in_use", bind(l2, (struct sockaddr*)&a, al) == -1 && errno == EADDRINUSE);
        close(l2);
        struct sockaddr_un got;
        socklen_t gl = sizeof got;
        CHECK("unix_getsockname", getsockname(l, (struct sockaddr*)&got, &gl) == 0 && got.sun_family == AF_UNIX &&
                                      !strcmp(got.sun_path, path));
        pid_t pid = fork();
        if (pid == 0) {
            int c = socket(AF_UNIX, SOCK_STREAM, 0);
            if (connect(c, (struct sockaddr*)&a, al) < 0) _exit(2);
            if (write(c, "ping", 4) != 4) _exit(3);
            char r[8];
            if (read_full(c, r, 4) < 0 || memcmp(r, "pong", 4)) _exit(4);
            _exit(0);
        }
        struct sockaddr_un peer;
        socklen_t pl = sizeof peer;
        int c = accept(l, (struct sockaddr*)&peer, &pl);
        ok = c >= 0 && pl == 2 && read_full(c, buf, 4) == 0 && !memcmp(buf, "ping", 4) && write(c, "pong", 4) == 4;
        int st = 0;
        waitpid(pid, &st, 0);
        CHECK("unix_accept_exchange", ok && WIFEXITED(st) && WEXITSTATUS(st) == 0);
        CHECK("unix_peer_closed_eof", c >= 0 && read(c, buf, 1) == 0);
        if (c >= 0) close(c);
        close(l);
        /* the name goes away with the socket */
        int c2 = socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK("unix_connect_refused", connect(c2, (struct sockaddr*)&a, al) == -1 && errno == ECONNREFUSED);
        l = socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK("unix_rebind_after_close", bind(l, (struct sockaddr*)&a, al) == 0);
        close(l);
        close(c2);
    }

    /* datagrams between abstract names keep message boundaries */
    struct sockaddr_un da, db;
    socklen_t dal = un_addr(&da, "ptest-a", 1), dbl = un_addr(&db, "ptest-b", 1);
    int x = socket(AF_UNIX, SOCK_DGRAM, 0), y = socket(AF_UNIX, SOCK_DGRAM, 0);
    ok = x >= 0 && y >= 0 && bind(x, (struct sockaddr*)&da, dal) == 0 && bind(y, (struct sockaddr*)&db, dbl) == 0 &&
         sendto(x, "abc", 3, 0, (struct sockaddr*)&db, dbl) == 3 && sendto(x, "defgh", 5, 0, (struct sockaddr*)&db, dbl) == 5;
    if (ok) {
        struct sockaddr_un from;
        socklen_t fl = sizeof from;
        ok = recvfrom(y, buf, sizeof buf, 0, (struct sockaddr*)&from, &fl) == 3 && !memcmp(buf, "abc", 3) &&
             fl == dal && from.sun_path[0] == 0 && !memcmp(from.sun_path + 1, "ptest-a", 7) &&
             recv(y, buf, sizeof buf, 0) == 5 && !memcmp(buf, "defgh", 5);
    }
    CHECK("unix_dgram", ok);
    CHECK("unix_dgram_no_dest", send(x, "q", 1, MSG_DONTWAIT) == -1 && errno == ENOTCONN);
    close(x);
    close(y);
    CHECK("unix_bad_family", socket(77, SOCK_STREAM, 0) == -1 && errno == EAFNOSUPPORT);
}

/* ---- IPv6: address text forms; on boots with a NIC on QEMU's user network, the link-local
 * address (from the MAC), SLAAC from the router's advertisement (prefix fec0::/64), and
 * ICMPv6 echo to the router's host address fec0::2. */
static int pton6_is(const char* s, const char* canon) {
    uint8_t a[16];
    char out[INET6_ADDRSTRLEN];
    if (inet_pton(AF_INET6, s, a) != 1 || !inet_ntop(AF_INET6, a, out, sizeof out)) return 0;
    return !strcmp(out, canon);
}

static void test_ipv6(void) {
    uint8_t a[16];
    CHECK("ipv6_text_forms",
          pton6_is("fe80::1", "fe80::1") && pton6_is("::", "::") && pton6_is("::1", "::1") &&
          pton6_is("2001:DB8:0:0:1:0:0:1", "2001:db8::1:0:0:1") && pton6_is("1:0:0:0:0:0:0:0", "1::") &&
          pton6_is("::ffff:10.0.2.15", "::ffff:a00:20f") && pton6_is("1:2:3:4:5:6:7:8", "1:2:3:4:5:6:7:8") &&
          pton6_is("fec0:0:0:0:0:0:0:2", "fec0::2") && pton6_is("1:0:2:0:0:3:0:0", "1:0:2::3:0:0"));
    CHECK("ipv6_text_rejects",
          inet_pton(AF_INET6, "1::2::3", a) == 0 && inet_pton(AF_INET6, "12345::", a) == 0 &&
          inet_pton(AF_INET6, "1:2:3:4:5:6:7:8:9", a) == 0 && inet_pton(AF_INET6, ":1", a) == 0 &&
          inet_pton(AF_INET6, "1:2:3:4:5:6:7", a) == 0 && inet_pton(AF_INET6, "g::", a) == 0 &&
          inet_pton(AF_INET6, "1:", a) == 0);
    mos_netinfo n4;
    mos_netinfo6 n6;
    if (mos_net_info(&n4) < 0) return;   /* no network interface on this boot */
    int ok = 0;
    for (int i = 0; i < 50 && !ok; i++) {
        ok = mos_net_info6(&n6) == 0 && (n6.flags & MOS_IN6_LL_OK);
        if (!ok) mos_sleep_ms(100);
    }
    uint8_t want[16] = {0xFE, 0x80, 0, 0, 0, 0, 0, 0, (uint8_t)(n4.mac[0] ^ 2), n4.mac[1], n4.mac[2], 0xFF, 0xFE,
                        n4.mac[3], n4.mac[4], n4.mac[5]};
    CHECK("ipv6_link_local", ok && !memcmp(n6.link_local, want, 16) && !(n6.flags & MOS_IN6_DUPLICATE));
    ok = 0;
    for (int i = 0; i < 150 && !ok; i++) {
        ok = mos_net_info6(&n6) == 0 && (n6.flags & MOS_IN6_GLOBAL_OK) && (n6.flags & MOS_IN6_ROUTER);
        if (!ok) mos_sleep_ms(100);
    }
    uint8_t prefix[8] = {0xFE, 0xC0};
    CHECK("ipv6_slaac", ok && !memcmp(n6.global, prefix, 8) && !memcmp(n6.global + 8, want + 8, 8) &&
                        n6.prefix_len == 64 && n6.router[0] == 0xFE && n6.router[1] == 0x80);
    uint8_t host[16];
    unsigned rtt;
    inet_pton(AF_INET6, "fec0::2", host);
    int r = mos_ping6(host, 1, 3000, &rtt);
    CHECK("ipv6_ping6", r == 0);
    inet_pton(AF_INET6, "2001:db8::1", host);   /* off-link, via the router: no answer */
    CHECK("ipv6_ping6_timeout", mos_ping6(host, 1, 300, &rtt) < 0);
}

/* ---- the loopback interface: works on every machine, with or without a NIC */
static void test_loopback(void) {
    unsigned rtt = 0;
    CHECK("loopback_ping", mos_ping(htonl(0x7F000001), 1, 2000, &rtt) == 0);

    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(0x7F000001);
    a.sin_port = htons(5301);
    int u1 = socket(AF_INET, SOCK_DGRAM, 0), u2 = socket(AF_INET, SOCK_DGRAM, 0);
    int ok = u1 >= 0 && u2 >= 0 && bind(u1, (struct sockaddr*)&a, sizeof a) == 0 &&
             sendto(u2, "dgram", 5, 0, (struct sockaddr*)&a, sizeof a) == 5;
    char buf[64] = {0};
    struct sockaddr_in from;
    ok = ok && mos_recvfrom_timeout(u1, buf, sizeof buf, (struct sockaddr*)&from, 2000) == 5 &&
         !memcmp(buf, "dgram", 5) && from.sin_addr.s_addr == htonl(0x7F000001);
    CHECK("loopback_udp", ok);
    close(u1);
    close(u2);

    a.sin_port = htons(5302);
    int l = socket(AF_INET, SOCK_STREAM, 0);
    ok = l >= 0 && bind(l, (struct sockaddr*)&a, sizeof a) == 0 && listen(l, 4) == 0;
    pid_t pid = ok ? fork() : -1;
    if (pid == 0) {
        int c = socket(AF_INET, SOCK_STREAM, 0);
        char r[16] = {0};
        int good = c >= 0 && connect(c, (struct sockaddr*)&a, sizeof a) == 0 && send(c, "hello", 5, 0) == 5 &&
                   recv(c, r, sizeof r, 0) == 5 && !memcmp(r, "world", 5);
        close(c);
        _exit(good ? 0 : 1);
    }
    int s = pid > 0 ? accept(l, 0, 0) : -1;
    memset(buf, 0, sizeof buf);
    int got = s >= 0 ? (int)recv(s, buf, sizeof buf, 0) : -1;
    if (s >= 0) send(s, "world", 5, 0);
    int st = pid > 0 ? wait_status(pid) : -1;
    CHECK("loopback_tcp", got == 5 && !memcmp(buf, "hello", 5) && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    if (s >= 0) close(s);
    if (l >= 0) close(l);
}

/* ---- a TCP transfer far larger than one window, over loopback (window scaling, SACK) */
static void test_loopback_bulk(void) {
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(0x7F000001);
    a.sin_port = htons(5303);
    enum { TOTAL = 4 << 20 };
    int l = socket(AF_INET, SOCK_STREAM, 0);
    int ok = l >= 0 && bind(l, (struct sockaddr*)&a, sizeof a) == 0 && listen(l, 4) == 0;
    pid_t pid = ok ? fork() : -1;
    if (pid == 0) {
        int c = socket(AF_INET, SOCK_STREAM, 0);
        static unsigned char b[16384];
        int good = c >= 0 && connect(c, (struct sockaddr*)&a, sizeof a) == 0;
        for (long off = 0; good && off < TOTAL; off += sizeof b) {
            for (size_t i = 0; i < sizeof b; i++) b[i] = (unsigned char)((off + i) * 7 >> 3);
            good = send(c, b, sizeof b, 0) == (ssize_t)sizeof b;
        }
        close(c);
        _exit(good ? 0 : 1);
    }
    int s = pid > 0 ? accept(l, 0, 0) : -1;
    static unsigned char r[20000];
    long got = 0;
    int same = s >= 0;
    for (;;) {
        ssize_t n = s >= 0 ? recv(s, r, sizeof r, 0) : -1;
        if (n <= 0) break;
        for (ssize_t i = 0; i < n && same; i++) same = r[i] == (unsigned char)((got + i) * 7 >> 3);
        got += n;
    }
    int st = pid > 0 ? wait_status(pid) : -1;
    CHECK("loopback_tcp_bulk", same && got == TOTAL && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    if (s >= 0) close(s);
    if (l >= 0) close(l);
}

/* ---- IPv6 sockets over ::1, dual stack, socket options */
static void sa6(struct sockaddr_in6* a, const char* ip, int port) {
    memset(a, 0, sizeof *a);
    a->sin6_family = AF_INET6;
    a->sin6_port = htons(port);
    inet_pton(AF_INET6, ip, &a->sin6_addr);
}

static void test_ipv6_sockets(void) {
    struct sockaddr_in6 a, from;
    char buf[64] = {0};
    sa6(&a, "::1", 5311);
    int u1 = socket(AF_INET6, SOCK_DGRAM, 0), u2 = socket(AF_INET6, SOCK_DGRAM, 0);
    int ok = u1 >= 0 && u2 >= 0 && bind(u1, (struct sockaddr*)&a, sizeof a) == 0 &&
             sendto(u2, "dgram6", 6, 0, (struct sockaddr*)&a, sizeof a) == 6;
    socklen_t fl = sizeof from;
    memset(&from, 0, sizeof from);
    ok = ok && recvfrom(u1, buf, sizeof buf, 0, (struct sockaddr*)&from, &fl) == 6 && !memcmp(buf, "dgram6", 6) &&
         from.sin6_family == AF_INET6 && IN6_IS_ADDR_LOOPBACK(&from.sin6_addr) && from.sin6_port != 0;
    CHECK("ipv6_udp_loopback", ok);
    /* the reply goes back to the sender's ephemeral port */
    ok = ok && sendto(u1, "back", 4, 0, (struct sockaddr*)&from, fl) == 4 && recv(u2, buf, sizeof buf, 0) == 4 &&
         !memcmp(buf, "back", 4);
    CHECK("ipv6_udp_reply", ok);
    close(u1);
    close(u2);

    int t = 0;
    socklen_t tl = sizeof t;
    int l = socket(AF_INET6, SOCK_STREAM, 0);
    sa6(&a, "::", 5312); /* the wildcard listener takes IPv6 and IPv4 clients */
    ok = l >= 0 && bind(l, (struct sockaddr*)&a, sizeof a) == 0 && listen(l, 4) == 0;
    CHECK("sockopt_type_domain_acceptconn",
          ok && getsockopt(l, SOL_SOCKET, SO_TYPE, &t, &tl) == 0 && t == SOCK_STREAM && tl == sizeof t &&
              getsockopt(l, SOL_SOCKET, SO_DOMAIN, &t, &tl) == 0 && t == AF_INET6 &&
              getsockopt(l, SOL_SOCKET, SO_ACCEPTCONN, &t, &tl) == 0 && t == 1 &&
              getsockopt(l, IPPROTO_IPV6, IPV6_V6ONLY, &t, &tl) == 0 && t == 0);
    pid_t pid = ok ? fork() : -1;
    if (pid == 0) {
        struct sockaddr_in6 d;
        sa6(&d, "::1", 5312);
        int c = socket(AF_INET6, SOCK_STREAM, 0), one = 1;
        char r[16] = {0};
        int good = c >= 0 && setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one) == 0 &&
                   connect(c, (struct sockaddr*)&d, sizeof d) == 0 && send(c, "hello6", 6, 0) == 6 &&
                   recv(c, r, sizeof r, 0) == 5 && !memcmp(r, "world", 5);
        close(c);
        struct sockaddr_in v4;
        memset(&v4, 0, sizeof v4);
        v4.sin_family = AF_INET;
        v4.sin_port = htons(5312);
        v4.sin_addr.s_addr = htonl(0x7F000001);
        c = socket(AF_INET, SOCK_STREAM, 0);
        good = good && c >= 0 && connect(c, (struct sockaddr*)&v4, sizeof v4) == 0 && send(c, "v4", 2, 0) == 2;
        close(c);
        _exit(good ? 0 : 1);
    }
    struct sockaddr_in6 peer;
    socklen_t pl = sizeof peer;
    int s = pid > 0 ? accept(l, (struct sockaddr*)&peer, &pl) : -1;
    memset(buf, 0, sizeof buf);
    int got = s >= 0 ? (int)recv(s, buf, sizeof buf, 0) : -1;
    if (s >= 0) send(s, "world", 5, 0);
    CHECK("ipv6_tcp_loopback", got == 6 && !memcmp(buf, "hello6", 6) && peer.sin6_family == AF_INET6 &&
                                   IN6_IS_ADDR_LOOPBACK(&peer.sin6_addr));
    if (s >= 0) close(s);
    pl = sizeof peer;
    s = pid > 0 ? accept(l, (struct sockaddr*)&peer, &pl) : -1;
    static const uint8_t mapped[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 127, 0, 0, 1};
    got = s >= 0 ? (int)recv(s, buf, sizeof buf, 0) : -1;
    int st = pid > 0 ? wait_status(pid) : -1;
    CHECK("ipv6_dual_stack_v4_mapped", got == 2 && !memcmp(peer.sin6_addr.s6_addr, mapped, 16) &&
                                           IN6_IS_ADDR_V4MAPPED(&peer.sin6_addr) && WIFEXITED(st) &&
                                           WEXITSTATUS(st) == 0);
    if (s >= 0) close(s);
    if (l >= 0) close(l);

    /* IPV6_V6ONLY: an IPv4 client is refused */
    int one = 1;
    l = socket(AF_INET6, SOCK_STREAM, 0);
    sa6(&a, "::", 5313);
    ok = l >= 0 && setsockopt(l, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one) == 0 &&
         bind(l, (struct sockaddr*)&a, sizeof a) == 0 && listen(l, 4) == 0;
    struct sockaddr_in v4;
    memset(&v4, 0, sizeof v4);
    v4.sin_family = AF_INET;
    v4.sin_port = htons(5313);
    v4.sin_addr.s_addr = htonl(0x7F000001);
    int c = socket(AF_INET, SOCK_STREAM, 0);
    ok = ok && c >= 0 && connect(c, (struct sockaddr*)&v4, sizeof v4) == -1 && errno == ECONNREFUSED;
    if (c >= 0) close(c);
    CHECK("ipv6_v6only_refuses_v4",
          ok && setsockopt(l, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one) == -1 && errno == EINVAL);
    if (l >= 0) close(l);

    /* SO_ERROR after a refused non-blocking connect */
    c = socket(AF_INET6, SOCK_STREAM | SOCK_NONBLOCK, 0);
    sa6(&a, "::1", 5314);
    int r = c >= 0 ? connect(c, (struct sockaddr*)&a, sizeof a) : 0;
    struct pollfd pfd = {c, POLLOUT, 0};
    if (r < 0 && errno == EINPROGRESS) poll(&pfd, 1, 2000); /* non-blocking connect: EINPROGRESS */
    int err = 0;
    socklen_t el = sizeof err;
    CHECK("sockopt_so_error", c >= 0 && (r == -1 && (errno == ECONNREFUSED ||
                                                     (getsockopt(c, SOL_SOCKET, SO_ERROR, &err, &el) == 0 &&
                                                      err == ECONNREFUSED))));
    if (c >= 0) close(c);
    CHECK("sockopt_not_a_socket", getsockopt(0, SOL_SOCKET, SO_TYPE, &t, &tl) == -1 && errno == ENOTSOCK);

    struct addrinfo hints, *res = 0;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET6;
    hints.ai_socktype = SOCK_STREAM;
    ok = getaddrinfo("::1", "80", &hints, &res) == 0 && res && res->ai_family == AF_INET6 &&
         IN6_IS_ADDR_LOOPBACK(&((struct sockaddr_in6*)res->ai_addr)->sin6_addr) &&
         ((struct sockaddr_in6*)res->ai_addr)->sin6_port == htons(80);
    if (res) freeaddrinfo(res);
    res = 0;
    hints.ai_flags = AI_PASSIVE;
    ok = ok && getaddrinfo(0, "8080", &hints, &res) == 0 && res &&
         IN6_IS_ADDR_UNSPECIFIED(&((struct sockaddr_in6*)res->ai_addr)->sin6_addr);
    if (res) freeaddrinfo(res);
    res = 0;
    hints.ai_flags = AI_NUMERICHOST;
    hints.ai_family = AF_INET;
    ok = ok && getaddrinfo("::1", 0, &hints, &res) == EAI_NONAME && getaddrinfo("x", 0, &hints, &res) == EAI_NONAME;
    hints.ai_family = AF_UNIX;
    ok = ok && getaddrinfo("::1", 0, &hints, &res) == EAI_FAMILY;
    CHECK("getaddrinfo_ipv6_numeric", ok);
}

/* ---- networking 3: fragmented datagrams, non-blocking connect */
static int big_datagram(int family, size_t len) {
    struct sockaddr_storage ss;
    socklen_t sl;
    memset(&ss, 0, sizeof ss);
    if (family == AF_INET6) {
        sa6((struct sockaddr_in6*)&ss, "::1", 5321);
        sl = sizeof(struct sockaddr_in6);
    } else {
        struct sockaddr_in* a = (struct sockaddr_in*)&ss;
        a->sin_family = AF_INET;
        a->sin_port = htons(5322);
        a->sin_addr.s_addr = htonl(0x7F000001);
        sl = sizeof *a;
    }
    char* out = malloc(len);
    char* in = malloc(len + 16);
    int u1 = socket(family, SOCK_DGRAM, 0), u2 = socket(family, SOCK_DGRAM, 0);
    int ok = out && in && u1 >= 0 && u2 >= 0 && bind(u1, (struct sockaddr*)&ss, sl) == 0;
    for (size_t i = 0; ok && i < len; i++) out[i] = (char)(i * 7 + i / 251);
    ok = ok && sendto(u2, out, len, 0, (struct sockaddr*)&ss, sl) == (ssize_t)len &&
         mos_recvfrom_timeout(u1, in, len + 16, 0, 3000) == (ssize_t)len && !memcmp(in, out, len);
    if (u1 >= 0) close(u1);
    if (u2 >= 0) close(u2);
    free(out);
    free(in);
    return ok;
}

static int too_big(int family, size_t len) {
    struct sockaddr_in6 a6;
    struct sockaddr_in a4;
    sa6(&a6, "::1", 5323);
    memset(&a4, 0, sizeof a4);
    a4.sin_family = AF_INET;
    a4.sin_port = htons(5323);
    a4.sin_addr.s_addr = htonl(0x7F000001);
    char* b = calloc(1, len);
    int u = socket(family, SOCK_DGRAM, 0);
    int ok = b && u >= 0 &&
             sendto(u, b, len, 0, family == AF_INET6 ? (struct sockaddr*)&a6 : (struct sockaddr*)&a4,
                    family == AF_INET6 ? sizeof a6 : sizeof a4) == -1 && errno == EMSGSIZE;
    if (u >= 0) close(u);
    free(b);
    return ok;
}

static void test_net3(void) {
    CHECK("ipv4_udp_fragmented", big_datagram(AF_INET, 4000) && big_datagram(AF_INET, 30001));
    CHECK("ipv4_udp_largest", big_datagram(AF_INET, 65507) && too_big(AF_INET, 65508));
    CHECK("ipv6_udp_fragmented", big_datagram(AF_INET6, 4000) && big_datagram(AF_INET6, 30001));
    CHECK("ipv6_udp_largest", big_datagram(AF_INET6, 65527) && too_big(AF_INET6, 65528));

    /* non-blocking connect: EINPROGRESS, then writable with SO_ERROR 0 */
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(5324);
    a.sin_addr.s_addr = htonl(0x7F000001);
    int l = socket(AF_INET, SOCK_STREAM, 0);
    int ok = l >= 0 && bind(l, (struct sockaddr*)&a, sizeof a) == 0 && listen(l, 4) == 0;
    int c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int r = c >= 0 ? connect(c, (struct sockaddr*)&a, sizeof a) : 0;
    int e1 = errno;
    int again = c >= 0 ? connect(c, (struct sockaddr*)&a, sizeof a) : 0;   /* still connecting, or done */
    int e2 = errno;
    struct pollfd pfd = {c, POLLOUT, 0};
    int pr = poll(&pfd, 1, 3000);
    int err = -1;
    socklen_t el = sizeof err;
    ok = ok && c >= 0 && r == -1 && e1 == EINPROGRESS && (again == 0 || e2 == EALREADY) && pr == 1 &&
         (pfd.revents & POLLOUT) && getsockopt(c, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0 &&
         connect(c, (struct sockaddr*)&a, sizeof a) == 0 && send(c, "nb", 2, 0) == 2;
    int s = ok ? accept(l, 0, 0) : -1;
    char buf[8] = {0};
    ok = ok && s >= 0 && recv(s, buf, sizeof buf, 0) == 2 && !memcmp(buf, "nb", 2);
    CHECK("tcp_nonblocking_connect", ok);
    if (s >= 0) close(s);
    if (c >= 0) close(c);
    if (l >= 0) close(l);

    /* the same through epoll, to a port nobody listens on: EPOLLOUT/EPOLLERR and ECONNREFUSED */
    c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    a.sin_port = htons(5325);
    r = c >= 0 ? connect(c, (struct sockaddr*)&a, sizeof a) : 0;
    e1 = errno;
    int ep = epoll_create1(0);
    struct epoll_event ev = {EPOLLOUT, {0}}, got;
    ev.data.fd = c;
    int n = ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, c, &ev) == 0 ? epoll_wait(ep, &got, 1, 3000) : -1;
    err = 0;
    el = sizeof err;
    CHECK("tcp_nonblocking_connect_refused",
          c >= 0 && r == -1 && e1 == EINPROGRESS && n == 1 && (got.events & (EPOLLERR | EPOLLHUP)) &&
              getsockopt(c, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == ECONNREFUSED &&
              connect(c, (struct sockaddr*)&a, sizeof a) == -1 && errno == ECONNREFUSED);
    if (ep >= 0) close(ep);
    if (c >= 0) close(c);
}

/* ---- SO_PEERCRED and the in-flight socket collector */
static int hup_within(int fd, int ms) {
    struct pollfd p = {fd, POLLIN, 0};
    return poll(&p, 1, ms) == 1 && (p.revents & POLLHUP);
}

/* recvmsg one message; *cr receives SCM_CREDENTIALS (pid -1 when there were none) */
static ssize_t recv_cred(int s, char* buf, size_t n, struct ucred* cr, int* fd, size_t ctl_room, int* mflags) {
    union { struct cmsghdr h; char b[256]; } ctl;
    struct iovec iv = {buf, n};
    struct msghdr m;
    memset(&m, 0, sizeof m);
    m.msg_iov = &iv;
    m.msg_iovlen = 1;
    m.msg_control = ctl.b;
    m.msg_controllen = ctl_room;
    cr->pid = -1;
    if (fd) *fd = -1;
    ssize_t r = recvmsg(s, &m, 0);
    if (mflags) *mflags = m.msg_flags;
    for (struct cmsghdr* c = CMSG_FIRSTHDR(&m); r >= 0 && c; c = CMSG_NXTHDR(&m, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS) memcpy(cr, CMSG_DATA(c), sizeof *cr);
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS && fd) memcpy(fd, CMSG_DATA(c), sizeof(int));
    }
    return r;
}

/* sendmsg with an explicit SCM_CREDENTIALS record */
static ssize_t send_cred(int s, const char* data, size_t n, const struct ucred* cr) {
    union { struct cmsghdr h; char b[CMSG_SPACE(sizeof(struct ucred))]; } ctl;
    struct iovec iv = {(void*)data, n};
    struct msghdr m;
    memset(&m, 0, sizeof m);
    memset(&ctl, 0, sizeof ctl);
    m.msg_iov = &iv;
    m.msg_iovlen = 1;
    m.msg_control = ctl.b;
    m.msg_controllen = sizeof ctl.b;
    struct cmsghdr* c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_CREDENTIALS;
    c->cmsg_len = CMSG_LEN(sizeof *cr);
    memcpy(CMSG_DATA(c), cr, sizeof *cr);
    return sendmsg(s, &m, 0);
}

static void test_scm_credentials(void) {
    int sv[2], one = 1, v = 0;
    socklen_t vl = sizeof v;
    char buf[32];
    struct ucred cr;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) { CHECK("scmcred_setup", 0); return; }
    /* without SO_PASSCRED nothing is reported */
    int ok = write(sv[0], "a", 1) == 1 && recv_cred(sv[1], buf, sizeof buf, &cr, 0, 256, 0) == 1 && cr.pid == -1;
    CHECK("scmcred_off_by_default", ok);
    ok = setsockopt(sv[1], SOL_SOCKET, SO_PASSCRED, &one, sizeof one) == 0 &&
         getsockopt(sv[1], SOL_SOCKET, SO_PASSCRED, &v, &vl) == 0 && v == 1;
    CHECK("scmcred_passcred_opt", ok);
    /* a plain write carries the sender's pid, euid and egid */
    ok = write(sv[0], "bc", 2) == 2 && recv_cred(sv[1], buf, sizeof buf, &cr, 0, 256, 0) == 2 &&
         cr.pid == getpid() && cr.uid == geteuid() && cr.gid == getegid();
    CHECK("scmcred_stream_default", ok);

    /* bytes from a child and from us are not merged into one read */
    pid_t pid = fork();
    if (pid == 0) _exit(write(sv[0], "kid", 3) == 3 ? 0 : 1);
    int st = wait_status(pid);
    ok = WIFEXITED(st) && WEXITSTATUS(st) == 0 && write(sv[0], "me", 2) == 2;
    ok = ok && recv_cred(sv[1], buf, sizeof buf, &cr, 0, 256, 0) == 3 && !memcmp(buf, "kid", 3) && cr.pid == pid;
    ok = ok && recv_cred(sv[1], buf, sizeof buf, &cr, 0, 256, 0) == 2 && !memcmp(buf, "me", 2) && cr.pid == getpid();
    CHECK("scmcred_stream_boundary", ok);

    /* an explicit record naming our own ids is accepted; a foreign pid is refused unless root */
    struct ucred mine = {getpid(), getuid(), getgid()};
    ok = send_cred(sv[0], "x", 1, &mine) == 1 && recv_cred(sv[1], buf, sizeof buf, &cr, 0, 256, 0) == 1 &&
         cr.pid == mine.pid && cr.uid == mine.uid && cr.gid == mine.gid;
    CHECK("scmcred_explicit", ok);
    if (geteuid() != 0) {
        struct ucred other = {1, getuid(), getgid()};
        CHECK("scmcred_forged_eperm", send_cred(sv[0], "y", 1, &other) == -1 && errno == EPERM);
    } else {
        struct ucred other = {1, 0, 0};
        ok = send_cred(sv[0], "y", 1, &other) == 1 && recv_cred(sv[1], buf, sizeof buf, &cr, 0, 256, 0) == 1 &&
             cr.pid == 1;
        CHECK("scmcred_root_any", ok);
        /* once it is no longer root, a child may not name pid 1 or uid 0 */
        pid = fork();
        if (pid == 0) {
            struct ucred me = {getpid(), 1000, 1000}, pid1 = {1, 1000, 1000}, uid0 = {getpid(), 0, 1000};
            if (setgid(1000) || setuid(1000)) _exit(2);
            int r = send_cred(sv[0], "u", 1, &pid1) == -1 && errno == EPERM &&
                    send_cred(sv[0], "v", 1, &uid0) == -1 && errno == EPERM && send_cred(sv[0], "w", 1, &me) == 1;
            _exit(r ? 0 : 1);
        }
        st = wait_status(pid);
        ok = WIFEXITED(st) && WEXITSTATUS(st) == 0 && recv_cred(sv[1], buf, sizeof buf, &cr, 0, 256, 0) == 1 &&
             buf[0] == 'w' && cr.pid == pid && cr.uid == 1000 && cr.gid == 1000;
        CHECK("scmcred_forged_eperm", ok);
    }

    /* together with SCM_RIGHTS, credentials first; too little room sets MSG_CTRUNC */
    int pf[2], fd = -1, mf = 0;
    ok = pipe(pf) == 0 && send_fds(sv[0], "f", 1, &pf[1], 1) == 1 &&
         recv_cred(sv[1], buf, sizeof buf, &cr, &fd, 256, 0) == 1 && cr.pid == getpid() && fd >= 0 &&
         write(fd, "!", 1) == 1 && read(pf[0], buf, 1) == 1 && buf[0] == '!';
    if (fd >= 0) close(fd);
    CHECK("scmcred_with_rights", ok);
    ok = write(sv[0], "t", 1) == 1 && recv_cred(sv[1], buf, sizeof buf, &cr, 0, 8, &mf) == 1 &&
         cr.pid == -1 && (mf & MSG_CTRUNC);
    CHECK("scmcred_ctrunc", ok);
    close(pf[0]);
    close(pf[1]);
    close(sv[0]);
    close(sv[1]);

    /* datagrams carry credentials each */
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0) {
        ok = setsockopt(sv[1], SOL_SOCKET, SO_PASSCRED, &one, sizeof one) == 0 && send(sv[0], "d", 1, 0) == 1 &&
             recv_cred(sv[1], buf, sizeof buf, &cr, 0, 256, 0) == 1 && cr.pid == getpid() && cr.uid == geteuid();
        CHECK("scmcred_dgram", ok);
        close(sv[0]);
        close(sv[1]);
    }

    /* an accepted socket inherits SO_PASSCRED from the listener */
    struct sockaddr_un a;
    socklen_t al = un_addr(&a, "p37-cred", 1);
    int l = socket(AF_UNIX, SOCK_STREAM, 0), c = socket(AF_UNIX, SOCK_STREAM, 0), s = -1;
    ok = l >= 0 && c >= 0 && setsockopt(l, SOL_SOCKET, SO_PASSCRED, &one, sizeof one) == 0 &&
         bind(l, (struct sockaddr*)&a, al) == 0 && listen(l, 1) == 0 && connect(c, (struct sockaddr*)&a, al) == 0 &&
         (s = accept(l, 0, 0)) >= 0;
    v = 0;
    vl = sizeof v;
    ok = ok && getsockopt(s, SOL_SOCKET, SO_PASSCRED, &v, &vl) == 0 && v == 1 && write(c, "z", 1) == 1 &&
         recv_cred(s, buf, sizeof buf, &cr, 0, 256, 0) == 1 && cr.pid == getpid();
    CHECK("scmcred_accept_inherits", ok);
    if (s >= 0) close(s);
    if (c >= 0) close(c);
    if (l >= 0) close(l);
}

static void test_peercred_gc(void) {
    int sv[2];
    struct ucred cr;
    socklen_t cl = sizeof cr;
    int ok = socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0 && getsockopt(sv[0], SOL_SOCKET, SO_PEERCRED, &cr, &cl) == 0 &&
             cl == sizeof cr && cr.pid == getpid() && cr.uid == geteuid() && cr.gid == getegid();
    CHECK("peercred_socketpair", ok);
    close(sv[0]);
    close(sv[1]);

    struct sockaddr_un a;
    socklen_t al = un_addr(&a, "p13-cred", 1);
    int l = socket(AF_UNIX, SOCK_STREAM, 0);
    ok = l >= 0 && bind(l, (struct sockaddr*)&a, al) == 0 && listen(l, 2) == 0;
    pid_t me = getpid();
    pid_t pid = ok ? fork() : -1;
    if (pid == 0) {
        int c = socket(AF_UNIX, SOCK_STREAM, 0);
        struct ucred pc;
        socklen_t pl = sizeof pc;
        int good = c >= 0 && connect(c, (struct sockaddr*)&a, al) == 0 &&
                   getsockopt(c, SOL_SOCKET, SO_PEERCRED, &pc, &pl) == 0 && pc.pid == me;
        char x;
        if (good) good = read(c, &x, 1) == 1;
        _exit(good ? 0 : 1);
    }
    int s = pid > 0 ? accept(l, 0, 0) : -1;
    cl = sizeof cr;
    ok = s >= 0 && getsockopt(s, SOL_SOCKET, SO_PEERCRED, &cr, &cl) == 0 && cr.pid == pid;
    if (s >= 0) write(s, "k", 1);
    int st = pid > 0 ? wait_status(pid) : -1;
    CHECK("peercred_connect_accept", ok && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    int t;
    socklen_t tl = sizeof t;
    CHECK("peercred_not_on_inet",
          (t = socket(AF_INET, SOCK_STREAM, 0)) >= 0 && getsockopt(t, SOL_SOCKET, SO_PEERCRED, &cr, &cl) == -1 &&
              errno == ENOPROTOOPT && getsockopt(l, SOL_SOCKET, SO_ACCEPTCONN, &st, &tl) == 0 && st == 1);
    close(t);
    if (s >= 0) close(s);
    if (l >= 0) close(l);

    /* a socket sent over itself, then closed: collected, so its peer sees the hangup */
    ok = socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0 && send_fds(sv[0], "s", 1, &sv[1], 1) == 1;
    close(sv[1]);
    CHECK("unix_gc_self_cycle", ok && hup_within(sv[0], 3000));
    close(sv[0]);

    /* two sockets queued on each other */
    int x[2], y[2];
    ok = socketpair(AF_UNIX, SOCK_STREAM, 0, x) == 0 && socketpair(AF_UNIX, SOCK_DGRAM, 0, y) == 0 &&
         send_fds(y[0], "a", 1, &x[1], 1) == 1 && send_fds(x[0], "b", 1, &y[1], 1) == 1;
    close(x[1]);
    close(y[1]);
    ok = ok && hup_within(x[0], 3000);
    CHECK("unix_gc_two_cycle", ok);
    close(x[0]);
    close(y[0]);

    /* in flight but reachable: left alone */
    ok = socketpair(AF_UNIX, SOCK_STREAM, 0, x) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, y) == 0 &&
         send_fds(y[0], "c", 1, &x[1], 1) == 1;
    close(x[1]);
    ok = ok && !hup_within(x[0], 300);
    int got = 0, fd = -1;
    char b[4];
    ok = ok && recv_fds(y[1], b, sizeof b, &fd, 1, &got, 0, 0) == 1 && got == 1 && write(fd, "z", 1) == 1 &&
         read(x[0], b, 1) == 1 && b[0] == 'z';
    CHECK("unix_gc_keeps_reachable", ok);
    if (got) close(fd);
    close(x[0]);
    close(y[0]);
    close(y[1]);
}

/* ---- exec from a process with several threads */
static int g_exec_pipe[2];
static void* exec_sleeper(void* p) { (void)p; mos_sleep_ms(60000); return 0; }
static void* exec_reader(void* p) { (void)p; char c; read(g_exec_pipe[0], &c, 1); return 0; }
static void* exec_spinner(void* p) { (void)p; for (;;) __asm__ volatile(""); return 0; }
static void* exec_from_thread(void* p) {
    (void)p;
    execl("/bin/sh", "sh", "-c", "exit 6", (char*)0);
    _exit(97);
}

static void test_exec_threads(void) {
    pid_t pid = fork();
    if (pid == 0) {
        pthread_t t[3];
        if (pipe(g_exec_pipe) < 0) _exit(90);
        if (pthread_create(&t[0], 0, exec_sleeper, 0) || pthread_create(&t[1], 0, exec_reader, 0) ||
            pthread_create(&t[2], 0, exec_spinner, 0))
            _exit(91);
        mos_sleep_ms(50);
        execl("/bin/sh", "sh", "-c", "exit 4", (char*)0);
        _exit(92);
    }
    int st = wait_status(pid);
    CHECK("exec_with_threads", WIFEXITED(st) && WEXITSTATUS(st) == 4);

    pid = fork();
    if (pid == 0) {
        pthread_t t[2];
        if (pthread_create(&t[0], 0, exec_sleeper, 0) || pthread_create(&t[1], 0, exec_from_thread, 0)) _exit(91);
        for (;;) mos_sleep_ms(1000); /* the main thread is ended by the exec in the other one */
    }
    st = wait_status(pid);
    CHECK("exec_from_second_thread", WIFEXITED(st) && WEXITSTATUS(st) == 6);
}

#if defined(__x86_64__)
#define T_PC(r) ((r).rip)
#define T_BP_INSN 0xccull
#define T_BP_MASK 0xffull
#define T_BP_AFTER 1
#elif defined(__arm__)
#define T_PC(x) ((x).r[15])
#define T_BP_INSN 0xe1200070ull /* bkpt #0 */
#define T_BP_MASK 0xffffffffull
#define T_BP_AFTER 0
#else
#define T_PC(r) ((r).pc)
#define T_BP_INSN 0xd4200000ull
#define T_BP_MASK 0xffffffffull
#define T_BP_AFTER 0
#endif
static volatile uint64_t g_trace_word = 0x1234;
static volatile int g_trace_flag;

__attribute__((noinline)) static int trace_target(int x) {
    __asm__ volatile("" ::: "memory");
    return x * 9 + 2;
}

static int stopped_with(pid_t pid, int sig) {
    int st = wait_status(pid);
    return WIFSTOPPED(st) && WSTOPSIG(st) == sig;
}

/* a child that asks to be traced and stops itself */
static pid_t traced_child(void (*body)(void)) {
    pid_t pid = fork();
    if (pid == 0) {
        if (ptrace(PTRACE_TRACEME, 0, 0, 0) < 0) _exit(80);
        raise(SIGSTOP);
        body();
        _exit(81);
    }
    return pid;
}

static void body_word(void) { _exit(g_trace_word == 0xfeedface ? 0 : 1); }
static void body_steps(void) {
    volatile int n = 0;
    for (int i = 0; i < 100; i++) n += i;
    _exit(n == 4950 ? 0 : 1);
}
static void body_breakpoint(void) { _exit(trace_target(5)); }
static void body_signal(void) {
    raise(SIGUSR1); /* would end the process, but the tracer swallows it */
    _exit(12);
}
static void body_spin(void) { for (;;) mos_sleep_ms(5); }

static void test_ptrace(void) {
    errno = 0;
    CHECK("ptrace_not_traced_esrch", ptrace(PTRACE_CONT, getppid(), 0, 0) == -1 && errno == ESRCH);
    CHECK("ptrace_attach_self_eperm", ptrace(PTRACE_ATTACH, getpid(), 0, 0) == -1 && errno == EPERM);
    { /* pid 1 need not exist in the test boot */
        int init_alive = kill(1, 0) == 0 || errno == EPERM;
        errno = 0;
        CHECK("ptrace_attach_init_eperm",
              ptrace(PTRACE_ATTACH, 1, 0, 0) == -1 && errno == (init_alive ? EPERM : ESRCH));
    }

    /* exec of a traced process stops with SIGTRAP before its first instruction */
    pid_t pid = fork();
    if (pid == 0) {
        if (ptrace(PTRACE_TRACEME, 0, 0, 0) < 0) _exit(80);
        int again = ptrace(PTRACE_TRACEME, 0, 0, 0) == -1 && errno == EPERM;
        execl("/bin/sh", "sh", "-c", again ? "exit 3" : "exit 4", (char*)0);
        _exit(82);
    }
    int ok = stopped_with(pid, SIGTRAP);
    mos_regs regs;
    memset(&regs, 0, sizeof regs);
    ok = ok && ptrace(PTRACE_GETREGS, pid, 0, &regs) == 0 && T_PC(regs) != 0;
    CHECK("ptrace_exec_stop", ok);
    ptrace(PTRACE_CONT, pid, 0, 0);
    int st = wait_status(pid);
    CHECK("ptrace_cont_after_exec", WIFEXITED(st) && WEXITSTATUS(st) == 3);

    /* memory: read the tracee's copy of a word and change it */
    pid = traced_child(body_word);
    ok = stopped_with(pid, SIGSTOP);
    errno = 0;
    long w = ptrace(PTRACE_PEEKDATA, pid, (void*)&g_trace_word, 0);
    CHECK("ptrace_peekdata", ok && errno == 0 && w == 0x1234);
    g_trace_word = 1; /* the parent's copy is its own */
    CHECK("ptrace_pokedata", ptrace(PTRACE_POKEDATA, pid, (void*)&g_trace_word, (void*)0xfeedfaceul) == 0);
    errno = 0;
    CHECK("ptrace_peek_bad_address", ptrace(PTRACE_PEEKDATA, pid, (void*)8, 0) == -1 && errno == EIO);
    ptrace(PTRACE_CONT, pid, 0, 0);
    st = wait_status(pid);
    CHECK("ptrace_poke_seen_by_tracee", WIFEXITED(st) && WEXITSTATUS(st) == 0 && g_trace_word == 1);

    /* single-step: each step stops with SIGTRAP at a new pc */
    pid = traced_child(body_steps);
    ok = stopped_with(pid, SIGSTOP);
    int moved = 0;
#if defined(__arm__) /* no hardware single-step on ARMv7: refused, as on Linux */
    errno = 0;
    ok = ok && ptrace(PTRACE_SINGLESTEP, pid, 0, 0) == -1 && errno == EIO;
    moved = 20;
#endif
    for (int i = 0; ok && i < 20 && moved < 20; i++) {
        mos_regs a, b;
        ok = ptrace(PTRACE_GETREGS, pid, 0, &a) == 0 && ptrace(PTRACE_SINGLESTEP, pid, 0, 0) == 0 &&
             stopped_with(pid, SIGTRAP) && ptrace(PTRACE_GETREGS, pid, 0, &b) == 0;
        if (ok && T_PC(a) != T_PC(b)) moved++;
    }
    CHECK("ptrace_singlestep", ok && moved == 20);
    ptrace(PTRACE_CONT, pid, 0, 0);
    st = wait_status(pid);
    CHECK("ptrace_cont_after_steps", WIFEXITED(st) && WEXITSTATUS(st) == 0);

    /* a breakpoint written into the code */
    pid = traced_child(body_breakpoint);
    ok = stopped_with(pid, SIGSTOP);
    uint64_t addr = (uint64_t)(uintptr_t)&trace_target, base = addr & ~(uint64_t)(sizeof(long) - 1);
    int shift = (int)(addr - base) * 8;
    errno = 0;
    uint64_t orig = (uint64_t)(unsigned long)ptrace(PTRACE_PEEKDATA, pid, (void*)base, 0);
    ok = ok && errno == 0 &&
         ptrace(PTRACE_POKEDATA, pid, (void*)base, (void*)(uintptr_t)((orig & ~(T_BP_MASK << shift)) | (T_BP_INSN << shift))) == 0 &&
         ptrace(PTRACE_CONT, pid, 0, 0) == 0 && stopped_with(pid, SIGTRAP);
    memset(&regs, 0, sizeof regs);
    ok = ok && ptrace(PTRACE_GETREGS, pid, 0, &regs) == 0 && T_PC(regs) == addr + T_BP_AFTER;
    CHECK("ptrace_breakpoint_hit", ok);
    mos_siginfo si;
    memset(&si, 0, sizeof si);
    CHECK("ptrace_getsiginfo", ptrace(PTRACE_GETSIGINFO, pid, 0, &si) == 0 && si.si_signo == SIGTRAP);
    T_PC(regs) = addr;
    ok = ok && ptrace(PTRACE_POKEDATA, pid, (void*)base, (void*)(uintptr_t)orig) == 0 &&
         ptrace(PTRACE_SETREGS, pid, 0, &regs) == 0 && ptrace(PTRACE_CONT, pid, 0, 0) == 0;
    st = wait_status(pid);
    CHECK("ptrace_resume_after_breakpoint", ok && WIFEXITED(st) && WEXITSTATUS(st) == 47);
    CHECK("ptrace_code_of_tracer_intact", trace_target(5) == 47);

    /* signals stop the tracee first; the tracer decides whether they are delivered */
    pid = traced_child(body_signal);
    ok = stopped_with(pid, SIGSTOP) && ptrace(PTRACE_CONT, pid, 0, 0) == 0 && stopped_with(pid, SIGUSR1);
    ptrace(PTRACE_CONT, pid, 0, 0);
    st = wait_status(pid);
    CHECK("ptrace_signal_suppressed", ok && WIFEXITED(st) && WEXITSTATUS(st) == 12);
    pid = traced_child(body_signal);
    ok = stopped_with(pid, SIGSTOP) && ptrace(PTRACE_CONT, pid, 0, 0) == 0 && stopped_with(pid, SIGUSR1);
    ptrace(PTRACE_CONT, pid, 0, (void*)(long)SIGUSR1);
    st = wait_status(pid);
    CHECK("ptrace_signal_delivered", ok && WIFSIGNALED(st) && WTERMSIG(st) == SIGUSR1);

    /* attach to a running process, change it and let it go */
    g_trace_flag = 0;
    pid = fork();
    if (pid == 0) {
        while (!g_trace_flag) mos_sleep_ms(5);
        _exit(9);
    }
    mos_sleep_ms(20);
    ok = ptrace(PTRACE_ATTACH, pid, 0, 0) == 0 && stopped_with(pid, SIGSTOP);
    CHECK("ptrace_attach", ok);
    CHECK("ptrace_attach_twice_eperm", ptrace(PTRACE_ATTACH, pid, 0, 0) == -1 && errno == EPERM);
    ok = ptrace(PTRACE_POKEDATA, pid, (void*)&g_trace_flag, (void*)1ul) == 0 &&
         ptrace(PTRACE_DETACH, pid, 0, 0) == 0;
    st = wait_status(pid);
    CHECK("ptrace_detach", ok && WIFEXITED(st) && WEXITSTATUS(st) == 9);

    /* PTRACE_KILL */
    pid = traced_child(body_spin);
    ok = stopped_with(pid, SIGSTOP) && ptrace(PTRACE_KILL, pid, 0, 0) == 0;
    st = wait_status(pid);
    CHECK("ptrace_kill", ok && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
}

static void test_epoll(void) {
    int ep = epoll_create1(EPOLL_CLOEXEC);
    int sv[2], pf[2];
    CHECK("epoll_create", ep >= 0 && (fcntl(ep, F_GETFD) & FD_CLOEXEC));
    if (ep < 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0 || pipe(pf) < 0) return;
    struct epoll_event ev = {0}, out[8];
    ev.events = EPOLLIN;
    ev.data.u64 = 0x1122334455667788ull;
    int ok = epoll_ctl(ep, EPOLL_CTL_ADD, sv[1], &ev) == 0;
    ev.data.fd = pf[0];
    ok = ok && epoll_ctl(ep, EPOLL_CTL_ADD, pf[0], &ev) == 0;
    CHECK("epoll_ctl_add", ok);
    CHECK("epoll_ctl_exists", epoll_ctl(ep, EPOLL_CTL_ADD, pf[0], &ev) == -1 && errno == EEXIST);
    CHECK("epoll_ctl_self", epoll_ctl(ep, EPOLL_CTL_ADD, ep, &ev) == -1 && errno == EINVAL);
    CHECK("epoll_idle", epoll_wait(ep, out, 8, 0) == 0);
    write(sv[0], "a", 1);
    int n = epoll_wait(ep, out, 8, 1000);
    CHECK("epoll_ready", n == 1 && out[0].events == EPOLLIN && out[0].data.u64 == 0x1122334455667788ull);
    CHECK("epoll_level_triggered", epoll_wait(ep, out, 8, 0) == 1);
    char c;
    read(sv[1], &c, 1);
    /* a child makes the pipe readable while we block */
    pid_t pid = fork();
    if (pid == 0) {
        usleep(100000);
        write(pf[1], "b", 1);
        _exit(0);
    }
    n = epoll_wait(ep, out, 8, 5000);
    CHECK("epoll_wakes", n == 1 && out[0].data.fd == pf[0]);
    waitpid(pid, 0, 0);
    read(pf[0], &c, 1);
    /* one-shot: fires once until re-armed */
    ev.events = EPOLLIN | EPOLLONESHOT;
    ev.data.fd = pf[0];
    epoll_ctl(ep, EPOLL_CTL_MOD, pf[0], &ev);
    write(pf[1], "cc", 2);
    ok = epoll_wait(ep, out, 8, 0) == 1 && epoll_wait(ep, out, 8, 0) == 0;
    ok = ok && epoll_ctl(ep, EPOLL_CTL_MOD, pf[0], &ev) == 0 && epoll_wait(ep, out, 8, 0) == 1;
    CHECK("epoll_oneshot", ok);
    /* edge-triggered: reported once while the state stays readable */
    ev.events = EPOLLIN | EPOLLET;
    epoll_ctl(ep, EPOLL_CTL_MOD, pf[0], &ev);
    ok = epoll_wait(ep, out, 8, 0) == 1 && epoll_wait(ep, out, 8, 0) == 0;
    char two[2];
    read(pf[0], two, 2);
    epoll_wait(ep, out, 8, 0);
    write(pf[1], "d", 1);
    ok = ok && epoll_wait(ep, out, 8, 0) == 1;
    CHECK("epoll_edge_triggered", ok);
    /* exact edges: each new arrival is reported once, though the pipe never stopped being readable */
    write(pf[1], "e", 1);
    ok = epoll_wait(ep, out, 8, 0) == 1 && out[0].events == EPOLLIN && epoll_wait(ep, out, 8, 0) == 0;
    write(pf[1], "f", 1);
    ok = ok && epoll_wait(ep, out, 8, 0) == 1 && epoll_wait(ep, out, 8, 0) == 0;
    CHECK("epoll_edge_new_data", ok && read(pf[0], two, 2) == 2 && read(pf[0], &c, 1) == 1);
    /* the same on a Unix stream socket, and room to write as an edge on the writing end */
    ev.events = EPOLLIN | EPOLLET;
    ev.data.fd = sv[1];
    epoll_ctl(ep, EPOLL_CTL_MOD, sv[1], &ev);
    write(sv[0], "x", 1);
    ok = epoll_wait(ep, out, 8, 0) == 1 && epoll_wait(ep, out, 8, 0) == 0;
    write(sv[0], "y", 1);
    ok = ok && epoll_wait(ep, out, 8, 0) == 1 && out[0].data.fd == sv[1] && epoll_wait(ep, out, 8, 0) == 0;
    ev.events = EPOLLOUT | EPOLLET;
    ev.data.fd = sv[0];
    ok = ok && epoll_ctl(ep, EPOLL_CTL_ADD, sv[0], &ev) == 0 && epoll_wait(ep, out, 8, 0) == 1 &&
         epoll_wait(ep, out, 8, 0) == 0;
    ok = ok && read(sv[1], two, 2) == 2; /* the reader made room: the writer hears of it */
    ok = ok && epoll_wait(ep, out, 8, 0) == 1 && out[0].data.fd == sv[0] && out[0].events == EPOLLOUT;
    CHECK("epoll_edge_socket", ok && epoll_wait(ep, out, 8, 0) == 0);
    epoll_ctl(ep, EPOLL_CTL_DEL, sv[0], 0);
    ev.events = EPOLLIN;
    epoll_ctl(ep, EPOLL_CTL_MOD, sv[1], &ev);
    /* hang-up and removal */
    close(sv[0]);
    n = epoll_wait(ep, out, 8, 0);
    CHECK("epoll_hup", n == 1 && (out[0].events & EPOLLHUP));
    CHECK("epoll_ctl_del", epoll_ctl(ep, EPOLL_CTL_DEL, sv[1], 0) == 0 && epoll_wait(ep, out, 8, 0) == 0 &&
                               epoll_ctl(ep, EPOLL_CTL_DEL, sv[1], 0) == -1 && errno == ENOENT);
    /* closing a watched descriptor removes it */
    epoll_ctl(ep, EPOLL_CTL_DEL, pf[0], 0);
    ev.events = EPOLLOUT;
    epoll_ctl(ep, EPOLL_CTL_ADD, pf[1], &ev);
    ok = epoll_wait(ep, out, 8, 0) == 1;
    close(pf[1]);
    CHECK("epoll_close_removes", ok && epoll_wait(ep, out, 8, 0) == 0);
    /* an epoll descriptor works with poll() */
    struct pollfd p1 = {ep, POLLIN, 0};
    CHECK("epoll_pollable", poll(&p1, 1, 0) == 0);
    close(pf[0]);
    close(sv[1]);
    close(ep);
    CHECK("epoll_bad_fd", epoll_wait(0, out, 8, 0) == -1 && errno == EINVAL);
}

/* ---- fsync, fdatasync, sync */
static void test_fsync(void) {
    const char* path = "/tmp/ptest-fsync.dat";
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    int ok = fd >= 0 && write(fd, "durable", 7) == 7 && fsync(fd) == 0 && write(fd, "!", 1) == 1 &&
             fdatasync(fd) == 0;
    CHECK("fsync_file", ok);
    if (fd >= 0) close(fd);
    unlink(path);
    int pf[2];
    ok = pipe(pf) == 0 && fsync(pf[0]) == -1 && errno == EINVAL;
    CHECK("fsync_pipe_einval", ok);
    close(pf[0]);
    close(pf[1]);
    CHECK("fsync_bad_fd", fsync(1000) == -1 && errno == EBADF);
    sync();
    CHECK("fsync_console", fsync(1) == 0);
}

static void test_ftruncate(void) {
    const char* path = "/tmp/ptest-ftrunc.dat";
    char buf[300];
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    memset(buf, 'x', sizeof buf);
    int ok = fd >= 0 && write(fd, buf, sizeof buf) == (ssize_t)sizeof buf && ftruncate(fd, 100) == 0;
    struct stat st;
    CHECK("ftruncate_shrink", ok && fstat(fd, &st) == 0 && st.st_size == 100);
    /* growing reads back zeros; the offset stays where it was */
    ok = ftruncate(fd, 200) == 0 && fstat(fd, &st) == 0 && st.st_size == 200 && lseek(fd, 0, SEEK_CUR) == 300 &&
         lseek(fd, 0, SEEK_SET) == 0 && read(fd, buf, sizeof buf) == 200 && buf[99] == 'x' && buf[100] == 0 &&
         buf[199] == 0;
    CHECK("ftruncate_grow_zeros", ok);
    /* a mapping sees the new end (MAP_SHARED pages past it are zeroed) */
    char* p = ok ? mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    ok = p != MAP_FAILED && p[50] == 'x' && ftruncate(fd, 10) == 0 && p[50] == 0 && p[5] == 'x';
    CHECK("ftruncate_mapping", ok);
    if (p != MAP_FAILED) munmap(p, 4096);
    if (fd >= 0) close(fd);
    errno = 0;
    fd = open(path, O_RDONLY);
    CHECK("ftruncate_read_only_einval", fd >= 0 && ftruncate(fd, 0) == -1 && errno == EINVAL &&
                                            stat(path, &st) == 0 && st.st_size == 10);
    if (fd >= 0) close(fd);
    unlink(path);
    errno = 0;
    fd = open("/tmp", O_RDONLY);
    CHECK("ftruncate_directory", fd >= 0 && ftruncate(fd, 0) == -1 && (errno == EINVAL || errno == EISDIR));
    if (fd >= 0) close(fd);
    int pf[2];
    errno = 0;
    ok = pipe(pf) == 0 && ftruncate(pf[1], 0) == -1 && errno == EINVAL;
    CHECK("ftruncate_pipe_einval", ok);
    close(pf[0]);
    close(pf[1]);
    errno = 0;
    CHECK("ftruncate_bad_fd", ftruncate(1000, 0) == -1 && errno == EBADF);
}

/* ---- fchmod, utime, utimes, futimes, pread and pwrite */
static int utime_child(const char* path, int writable) {
    gid_t none[1] = {0};
    if (setgroups(0, none) || setgid(100) || setuid(1000)) return 1;
    struct utimbuf ub = {5, 6};
    errno = 0;
    if (utime(path, &ub) != -1 || errno != EPERM) return 2;           /* explicit times: owner only */
    errno = 0;
    if (writable) {
        if (utime(path, NULL) != 0) return 3;                         /* now: write access is enough */
        int fd = open(path, O_RDWR);
        errno = 0;
        int r = fd >= 0 && fchmod(fd, 0777) == -1 && errno == EPERM;
        if (fd >= 0) close(fd);
        if (!r) return 4;
    } else if (utime(path, NULL) != -1 || errno != EACCES) return 5;
    return 0;
}

static void test_utime_pread(void) {
    const char* path = "/tmp/ptest-utime.dat";
    unlink(path);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    struct stat st;
    CHECK("fchmod", fd >= 0 && fchmod(fd, 0600) == 0 && stat(path, &st) == 0 && (st.st_mode & 0777) == 0600);
    errno = 0;
    CHECK("fchmod_bad_fd", fchmod(1000, 0600) == -1 && errno == EBADF);
    struct utimbuf ub = {1000000000, 1234567890};
    CHECK("utime_set", utime(path, &ub) == 0 && stat(path, &st) == 0 && st.st_mtime == 1234567890);
    time_t now = time(0);
    CHECK("utime_now", utime(path, NULL) == 0 && stat(path, &st) == 0 && st.st_mtime >= now - 2 &&
                           st.st_mtime <= now + 2);
    struct timeval tv[2] = {{1000, 0}, {2000, 0}};
    CHECK("utimes", utimes(path, tv) == 0 && stat(path, &st) == 0 && st.st_mtime == 2000);
    tv[1].tv_sec = 3000;
    CHECK("futimes", futimes(fd, tv) == 0 && fstat(fd, &st) == 0 && st.st_mtime == 3000);
    errno = 0;
    CHECK("utime_missing_enoent", utime("/tmp/ptest-no-such-file", NULL) == -1 && errno == ENOENT);
    /* the same as user 1000 on root's file: writable, then not */
    int ok = fd >= 0 && fchmod(fd, 0666) == 0;
    pid_t pid = ok ? fork() : -1;
    if (pid == 0) _exit(utime_child(path, 1));
    int stc = pid > 0 ? wait_status(pid) : -1;
    ok = ok && WIFEXITED(stc) && WEXITSTATUS(stc) == 0 && fchmod(fd, 0644) == 0;
    pid = ok ? fork() : -1;
    if (pid == 0) _exit(utime_child(path, 0));
    stc = pid > 0 ? wait_status(pid) : -1;
    CHECK("utime_fchmod_permissions", ok && WIFEXITED(stc) && WEXITSTATUS(stc) == 0);

    char b[8] = {0};
    ok = write(fd, "0123456789", 10) == 10 && pread(fd, b, 4, 3) == 4 && !memcmp(b, "3456", 4) &&
         lseek(fd, 0, SEEK_CUR) == 10;
    CHECK("pread_offset_kept", ok);
    ok = pwrite(fd, "ab", 2, 1) == 2 && lseek(fd, 0, SEEK_CUR) == 10 && pread(fd, b, 3, 0) == 3 &&
         !memcmp(b, "0ab", 3);
    CHECK("pwrite_offset_kept", ok);
    CHECK("pread_past_end", pread(fd, b, 4, 100) == 0);
    errno = 0;
    CHECK("pread_negative_einval", pread(fd, b, 1, -1) == -1 && errno == EINVAL);
    int af = open(path, O_WRONLY | O_APPEND);
    ok = af >= 0 && pwrite(af, "Z", 1, 0) == 1 && pread(fd, b, 1, 0) == 1 && b[0] == 'Z' &&
         fstat(fd, &st) == 0 && st.st_size == 10;
    CHECK("pwrite_append_at_offset", ok);
    errno = 0;
    CHECK("pread_write_only_ebadf", af >= 0 && pread(af, b, 1, 0) == -1 && errno == EBADF);
    if (af >= 0) close(af);
    int pf[2];
    errno = 0;
    ok = pipe(pf) == 0 && pread(pf[0], b, 1, 0) == -1 && errno == ESPIPE;
    CHECK("pread_pipe_espipe", ok);
    close(pf[0]);
    close(pf[1]);
    int dfd = open("/tmp", O_RDONLY);
    errno = 0;
    CHECK("pread_directory_eisdir", dfd >= 0 && pread(dfd, b, 1, 0) == -1 && errno == EISDIR);
    if (dfd >= 0) close(dfd);
    if (fd >= 0) close(fd);
    unlink(path);
}

/* ---- time zones: POSIX TZ strings, TZif files, /etc/timezone, strftime */
static int tz_hour(const char* tz, time_t t, int* isdst, char* out, size_t n) {
    struct tm tm;
    if (tz) setenv("TZ", tz, 1);
    else unsetenv("TZ");
    tzset();
    localtime_r(&t, &tm);
    if (isdst) *isdst = tm.tm_isdst;
    if (out) strftime(out, n, "%H:%M %Z %z", &tm);
    return tm.tm_hour;
}

static void test_timezones(void) {
    const time_t summer = 1719835200, winter = 1704110400; /* 2024-07-01, 2024-01-01 12:00 UTC */
    char b[64];
    int dst = -1;
    const char* cet = "CET-1CEST,M3.5.0,M10.5.0/3";
    tz_hour(cet, summer, &dst, b, sizeof b);
    CHECK("tz_posix_summer", dst == 1 && !strcmp(b, "14:00 CEST +0200"));
    tz_hour(cet, winter, &dst, b, sizeof b);
    CHECK("tz_posix_winter", dst == 0 && !strcmp(b, "13:00 CET +0100") && !strcmp(tzname[0], "CET") &&
                                 !strcmp(tzname[1], "CEST") && timezone == -3600 && daylight == 1);
    tz_hour("<-03>3", summer, &dst, b, sizeof b);
    CHECK("tz_posix_quoted_negative", dst == 0 && !strcmp(b, "09:00 -03 -0300") && daylight == 0);
    tz_hour("AEST-10AEDT,M10.1.0,M4.1.0/3", winter, &dst, b, sizeof b);
    CHECK("tz_posix_southern", dst == 1 && !strcmp(b, "23:00 AEDT +1100"));
    /* mktime: an ordinary time, one in the gap when the clocks go forward (2024-03-31 02:30
       is 03:30 CEST), and one that comes twice when they go back (2024-10-27 02:30) */
    setenv("TZ", cet, 1);
    tzset();
    struct tm m = {0, 0, 14, 1, 6, 124, 0, 0, -1};
    CHECK("tz_mktime", mktime(&m) == summer && m.tm_isdst == 1 && m.tm_wday == 1);
    m = (struct tm){0, 30, 2, 31, 2, 124, 0, 0, -1};
    CHECK("tz_mktime_gap", mktime(&m) == 1711848600 && m.tm_hour == 3 && m.tm_isdst == 1);
    m = (struct tm){0, 30, 2, 27, 9, 124, 0, 0, -1};
    time_t first = mktime(&m);
    m = (struct tm){0, 30, 2, 27, 9, 124, 0, 0, 0};
    time_t second = mktime(&m);
    CHECK("tz_mktime_repeated_hour", first == 1729989000 && second == 1729992600 && m.tm_hour == 2);
    struct tm tm;
    localtime_r(&summer, &tm);
    strftime(b, sizeof b, "%a %A %b %B %j %e %I %p %u %V %G %F %T", &tm);
    CHECK("tz_strftime_fields", !strcmp(b, "Mon Monday Jul July 183  1 02 PM 1 27 2024 2024-07-01 14:00:00"));
    CHECK("tz_strftime_too_small", strftime(b, 5, "%Y-%m", &tm) == 0);
    /* TZif files (the image has the host's /usr/share/zoneinfo): history from the table,
       the future from the footer */
    struct stat st;
    if (stat("/usr/share/zoneinfo/Europe/Berlin", &st) == 0) {
        tz_hour("Europe/Berlin", 646833600, &dst, b, sizeof b);        /* 1990-07-01 12:00 UTC */
        int ok = dst == 1 && !strcmp(b, "14:00 CEST +0200");
        /* 2100-01-01 12:00 UTC; 2037-01-01 where time_t is 32 bits */
        tz_hour(":Europe/Berlin", sizeof(time_t) > 4 ? (time_t)4102488000LL : (time_t)2114337600, &dst, b, sizeof b);
        CHECK("tz_tzif_berlin", ok && dst == 0 && !strcmp(b, "13:00 CET +0100"));
        tz_hour("Asia/Tehran", 1593604800, &dst, b, sizeof b);          /* 2020: +04:30 in summer */
        ok = !strcmp(b, "16:30 +0430 +0430");
        tz_hour("Asia/Tehran", summer, &dst, b, sizeof b);              /* none since 2022 */
        CHECK("tz_tzif_tehran", ok && !strcmp(b, "15:30 +0330 +0330") && dst == 0);
        /* /etc/timezone when TZ is not set */
        int fd = open("/etc/timezone", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        ok = fd >= 0 && write(fd, "Asia/Tehran\n", 12) == 12;
        if (fd >= 0) close(fd);
        ok = ok && tz_hour(0, summer, 0, b, sizeof b) == 15 && !strcmp(b, "15:30 +0330 +0330");
        unlink("/etc/timezone");
        CHECK("tz_etc_timezone", ok);
    }
    tz_hour(0, summer, &dst, b, sizeof b);
    CHECK("tz_default_utc", dst == 0 && !strcmp(b, "12:00 UTC +0000") && !strcmp(tzname[0], "UTC"));
    time_t neg = -1;
    gmtime_r(&neg, &tm);
    CHECK("gmtime_before_1970", tm.tm_year == 69 && tm.tm_mon == 11 && tm.tm_mday == 31 && tm.tm_hour == 23 &&
                                    tm.tm_sec == 59 && tm.tm_wday == 3 && tm.tm_yday == 364);
}

static void test_mmap_file(void) {
    const char* path = "/tmp/ptest-mmap.dat";
    unlink(path);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    char block[6000];
    for (int i = 0; i < (int)sizeof block; i++) block[i] = (char)('a' + i % 26);
    int ok = fd >= 0 && write(fd, block, sizeof block) == (ssize_t)sizeof block;
    CHECK("mmap_file_setup", ok);
    if (!ok) return;
    char* p = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    ok = p != MAP_FAILED && !memcmp(p, block, sizeof block) && p[6000] == 0 && p[8191] == 0;
    CHECK("mmap_private_contents", ok);
    if (p != MAP_FAILED) {
        p[0] = 'X';
        munmap(p, 8192);
    }
    char back[8];
    lseek(fd, 0, SEEK_SET);
    CHECK("mmap_private_not_written", read(fd, back, 1) == 1 && back[0] == 'a');
    p = mmap(0, 4096, PROT_READ, MAP_PRIVATE, fd, 4096);
    CHECK("mmap_offset", p != MAP_FAILED && !memcmp(p, block + 4096, 6000 - 4096));
    if (p != MAP_FAILED) munmap(p, 4096);
    CHECK("mmap_bad_offset", mmap(0, 4096, PROT_READ, MAP_PRIVATE, fd, 100) == MAP_FAILED && errno == EINVAL);
    /* shared: msync and munmap write back; the file does not grow */
    off_t pos = lseek(fd, 17, SEEK_SET);
    p = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ok = p != MAP_FAILED;
    if (ok) {
        memcpy(p + 10, "SHARED", 6);
        p[7000] = 'Z';   /* past the end of the file */
        ok = msync(p, 8192, MS_SYNC) == 0;
    }
    char rd[16] = {0};
    ok = ok && lseek(fd, 0, SEEK_CUR) == pos;   /* the descriptor's offset did not move */
    lseek(fd, 10, SEEK_SET);
    ok = ok && read(fd, rd, 6) == 6 && !memcmp(rd, "SHARED", 6);
    CHECK("mmap_shared_msync", ok);
    if (p != MAP_FAILED) {
        memcpy(p + 5000, "UNMAP", 5);
        munmap(p, 8192);
    }
    lseek(fd, 5000, SEEK_SET);
    memset(rd, 0, sizeof rd);
    struct stat st;
    ok = read(fd, rd, 5) == 5 && !memcmp(rd, "UNMAP", 5) && fstat(fd, &st) == 0 && st.st_size == 6000;
    CHECK("mmap_shared_munmap_writeback", ok);
    /* written back when the process exits */
    pid_t pid = fork();
    if (pid == 0) {
        char* q = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (q == MAP_FAILED) _exit(1);
        memcpy(q + 100, "EXIT", 4);
        _exit(0);
    }
    int stc = wait_status(pid);
    lseek(fd, 100, SEEK_SET);
    memset(rd, 0, sizeof rd);
    CHECK("mmap_shared_exit_writeback", WIFEXITED(stc) && WEXITSTATUS(stc) == 0 && read(fd, rd, 4) == 4 && !memcmp(rd, "EXIT", 4));
    close(fd);
    int ro = open(path, O_RDONLY);
    CHECK("mmap_shared_needs_rdwr", mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, ro, 0) == MAP_FAILED && errno == EACCES);
    void* q = mmap(0, 4096, PROT_READ, MAP_SHARED, ro, 0);
    CHECK("mmap_shared_read_only", q != MAP_FAILED && !memcmp((char*)q + 100, "EXIT", 4));
    if (q != MAP_FAILED) munmap(q, 4096);
    close(ro);
    q = mmap(0, 4096, PROT_READ, MAP_PRIVATE, 0x7fff, 0);
    CHECK("mmap_bad_fd", q == MAP_FAILED && errno == EBADF);
    q = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ok = q != MAP_FAILED && ((char*)q)[4096] == 0;
    void* r = ok ? mmap((char*)q + 4096, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) : MAP_FAILED;
    CHECK("mmap_anonymous_fixed", ok && r == (char*)q + 4096);
    if (q != MAP_FAILED) munmap(q, 8192);
    unlink(path);
}

/* ---- memory 3: MAP_SHARED is coherent (one page cache frame per file page) */
static int at_equals(int fd, off_t off, const char* want) {
    char got[16] = {0};
    size_t n = strlen(want);
    return lseek(fd, off, SEEK_SET) == off && read(fd, got, n) == (ssize_t)n && !memcmp(got, want, n);
}

static unsigned long meminfo_kb(const char* key);

static void test_mmap_coherent(void) {
    const char* path = "/tmp/ptest-coherent.dat";
    unlink(path);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    char block[8192];
    memset(block, 'a', sizeof block);
    int ok = fd >= 0 && write(fd, block, sizeof block) == (ssize_t)sizeof block;
    char* p = ok ? mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    CHECK("coherent_setup", p != MAP_FAILED);
    if (p == MAP_FAILED) {
        if (fd >= 0) close(fd);
        return;
    }
    /* stores show in read() before any msync, and write() shows in the mapping */
    memcpy(p + 100, "STORE", 5);
    CHECK("coherent_read_sees_store", at_equals(fd, 100, "STORE"));
    lseek(fd, 200, SEEK_SET);
    ok = write(fd, "WRITE", 5) == 5 && !memcmp(p + 200, "WRITE", 5);
    CHECK("coherent_write_shows", ok);
    /* two mappings of the file in one process are the same memory */
    char* q = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ok = q != MAP_FAILED && q != p && !memcmp(q + 100, "STORE", 5);
    if (ok) {
        q[300] = 'Q';
        ok = p[300] == 'Q';
    }
    CHECK("coherent_two_mappings", ok);
    if (q != MAP_FAILED) munmap(q, 8192);
    /* a private mapping made later starts from the shared contents */
    q = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    ok = q != MAP_FAILED && q[300] == 'Q';
    if (ok) {
        q[300] = 'P';
        ok = p[300] == 'Q';
    }
    CHECK("coherent_private_copy", ok);
    if (q != MAP_FAILED) munmap(q, 4096);
    /* parent and child see each other's stores while both run, through pages mapped before
       the fork (page 0) and after it (page 1) */
    p[0] = 'p';
    int to_child[2], to_parent[2];
    ok = pipe(to_child) == 0 && pipe(to_parent) == 0;
    pid_t pid = ok ? fork() : -1;
    if (pid == 0) {
        char c;
        memcpy(p + 10, "CHILD", 5);
        memcpy(p + 4096 + 10, "KID", 3);
        if (write(to_parent[1], "x", 1) != 1 || read(to_child[0], &c, 1) != 1) _exit(2);
        _exit(memcmp(p + 20, "PARENT", 6) == 0 && memcmp(p + 4096 + 20, "MOM", 3) == 0 ? 0 : 1);
    }
    char c = 0;
    ok = pid > 0 && read(to_parent[0], &c, 1) == 1;
    ok = ok && !memcmp(p + 10, "CHILD", 5) && !memcmp(p + 4096 + 10, "KID", 3);
    CHECK("coherent_fork_child_stores", ok);
    memcpy(p + 20, "PARENT", 6);
    memcpy(p + 4096 + 20, "MOM", 3);
    if (pid > 0) {
        if (write(to_child[1], "y", 1) != 1) kill(pid, SIGKILL);
        int st = wait_status(pid);
        CHECK("coherent_fork_parent_stores", WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }
    if (ok) {
        close(to_child[0]), close(to_child[1]), close(to_parent[0]), close(to_parent[1]);
    }
    CHECK("coherent_child_written_back", at_equals(fd, 4096 + 10, "KID"));
    /* truncating zeroes what lies past the new end in the mapping too */
    ok = truncate(path, 4096) == 0 && truncate(path, 8192) == 0;
    CHECK("coherent_truncate", ok && p[4096 + 10] == 0 && !memcmp(p + 10, "CHILD", 5));
    munmap(p, 8192);
    /* the pages stay cached after munmap (clean: written back first) */
    unsigned long shared = meminfo_kb("FileShared:");
    CHECK("coherent_cache_kept", meminfo_kb("FileCached:") >= 8 && shared >= 8);
    CHECK("coherent_after_unmap", at_equals(fd, 100, "STORE") && at_equals(fd, 10, "CHILD"));
    /* a write() while unmapped updates the kept page; mapping again finds it */
    ok = lseek(fd, 400, SEEK_SET) == 400 && write(fd, "LATER", 5) == 5;
    p = ok ? mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    ok = p != MAP_FAILED && !memcmp(p + 10, "CHILD", 5) && !memcmp(p + 400, "LATER", 5) &&
         meminfo_kb("FileShared:") == shared;
    CHECK("coherent_cache_remap", ok);
    if (p != MAP_FAILED) munmap(p, 8192);
    close(fd);
    unlink(path); /* the inode may be reused: its pages go */
    CHECK("coherent_cache_forgotten", meminfo_kb("FileShared:") + 8 <= shared);
    /* MAP_SHARED | MAP_ANONYMOUS memory is shared with children */
    volatile int* a = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    ok = a != MAP_FAILED;
    if (ok) {
        a[0] = 1;
        pid = fork();
        if (pid == 0) {
            a[1] = a[0] + 41;
            _exit(0);
        }
        int st = wait_status(pid);
        ok = WIFEXITED(st) && a[1] == 42;
        munmap((void*)a, 4096);
    }
    CHECK("shared_anonymous_fork", ok);
    char maps[4096];
    char* m = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (m != MAP_FAILED) m[0] = 1;
    read_text("/proc/self/maps", maps, sizeof maps);
    char want[32];
    snprintf(want, sizeof want, "%012lx-", (unsigned long)m);
    char* line = m != MAP_FAILED ? strstr(maps, want) : 0;
    CHECK("shared_anonymous_maps", line && line[29] == 's');
    if (m != MAP_FAILED) munmap(m, 4096);
}

/* ---- memory 2: demand paging, mprotect, madvise */
static long vm_rss_kib(void) {
    char buf[1024];
    read_text("/proc/self/status", buf, sizeof buf);
    char* v = strstr(buf, "VmRSS:");
    return v ? strtol(v + 6, 0, 10) : -1;
}

/* The "N present" count of the mmap region starting at p (-1: not listed). */
static long present_pages(void* p) {
    static char buf[16384];
    char key[32];
    read_text("/proc/self/maps", buf, sizeof buf);
    snprintf(key, sizeof key, "%012lx-", (unsigned long)p);
    char* l = strstr(buf, key);
    if (!l) return -1;
    char* nl = strchr(l, '\n');
    char* m = strstr(l, " present");
    if (!m || (nl && m > nl)) return -1;
    while (m > l && m[-1] != ' ') m--;
    return strtol(m, 0, 10);
}

/* 1 when touching p raises SIGSEGV at p. */
static int touch_faults(volatile char* p, int write) {
    struct sigaction sa, old;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, &old);
    int hit = 0;
    g_fault_addr = 0;
    if (sigsetjmp(g_jb, 1) == 0) {
        if (write) *p = 7;
        else (void)*p;
    } else {
        hit = (volatile char*)g_fault_addr == p;
    }
    sigaction(SIGSEGV, &old, 0);
    return hit;
}

static char* g_lazy;
static volatile long g_lazy_sum;
static void* lazy_reader(void* arg) {
    long sum = 0;
    for (long o = (long)arg * 4096; o < (16l << 20); o += 4096 * 3) sum += g_lazy[o]; /* overlapping pages */
    __atomic_add_fetch(&g_lazy_sum, sum + 1, __ATOMIC_SEQ_CST);
    return 0;
}

static void test_memory2(void) {
    enum { MB = 1 << 20 };
    /* anonymous memory costs nothing until touched */
    long rss0 = vm_rss_kib();
    char* a = mmap(0, 64 * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    long rss1 = vm_rss_kib();
    CHECK("demand_mmap_lazy", a != MAP_FAILED && rss1 - rss0 < 512 && present_pages(a) == 0);
    int zero = 1;
    for (long o = 0; a != MAP_FAILED && o < 64 * MB; o += MB) {
        zero &= a[o] == 0;
        a[o + 100] = 5;
    }
    long rss2 = vm_rss_kib();
    CHECK("demand_first_touch", a != MAP_FAILED && zero && present_pages(a) == 64 && rss2 - rss1 >= 256 &&
                                    rss2 - rss1 < 1024);
    if (a != MAP_FAILED) munmap(a, 64 * MB);
    mos_sysinfo si;
    mos_get_sysinfo(&si);
    void* huge = mmap(0, si.total_mem + 256 * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK("mmap_larger_than_memory", huge == MAP_FAILED && errno == ENOMEM);
    char* pop = mmap(0, MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
    CHECK("mmap_populate", pop != MAP_FAILED && present_pages(pop) == 256);
    if (pop != MAP_FAILED) munmap(pop, MB);

    /* threads touching the same untouched pages get one frame each */
    g_lazy = mmap(0, 16 * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    pthread_t th[4];
    g_lazy_sum = 0;
    for (long i = 0; i < 4; i++) pthread_create(&th[i], 0, lazy_reader, (void*)i);
    for (int i = 0; i < 4; i++) pthread_join(th[i], 0);
    CHECK("demand_threads_race", g_lazy != MAP_FAILED && g_lazy_sum == 4 && present_pages(g_lazy) == 4096);
    if (g_lazy != MAP_FAILED) munmap(g_lazy, 16 * MB);

    /* fork: touched pages are copied, untouched ones are filled separately */
    char* f = mmap(0, 4 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    f[0] = 'A';
    pid_t pid = fork();
    if (pid == 0) _exit(f[0] == 'A' && f[4096] == 0 && (f[4096] = 'C', f[0] = 'B', 1) ? 0 : 1);
    int st = wait_status(pid);
    CHECK("demand_fork", WIFEXITED(st) && WEXITSTATUS(st) == 0 && f[0] == 'A' && f[4096] == 0);

    /* mprotect */
    strcpy(f, "data");
    CHECK("mprotect_read_only", mprotect(f, 4096, PROT_READ) == 0 && touch_faults(f, 1) && !strcmp(f, "data") &&
                                    !touch_faults(f + 8192, 1));
    int pfd[2];
    pipe(pfd);
    write(pfd[1], "x", 1);
    CHECK("mprotect_kernel_write_refused", read(pfd[0], f, 1) == -1 && errno == EFAULT && f[0] == 'd');
    close(pfd[0]);
    close(pfd[1]);
    CHECK("mprotect_write_again", mprotect(f, 4096, PROT_READ | PROT_WRITE) == 0 && !touch_faults(f, 1) && f[0] == 7);
    pipe(pfd);
    CHECK("mprotect_none", mprotect(f, 4096, PROT_NONE) == 0 && touch_faults(f, 0) &&
                               write(pfd[1], f, 1) == -1 && errno == EFAULT);
    close(pfd[0]);
    close(pfd[1]);
    CHECK("mprotect_none_restored", mprotect(f, 4096, PROT_READ) == 0 && f[0] == 7 && f[1] == 'a');
    CHECK("mprotect_untouched_page", mprotect(f + 12288, 4096, PROT_READ) == 0 && touch_faults(f + 12288, 1) &&
                                         f[12288] == 0);
    char* g = mmap(0, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    mprotect(g + 4096, 4096, PROT_READ);
    CHECK("mprotect_split", !touch_faults(g, 1) && touch_faults(g + 4096, 1) && !touch_faults(g + 8192, 1) &&
                                present_pages(g) == 1 && present_pages(g + 4096) == 0 && present_pages(g + 8192) == 1);
    munmap(g, 3 * 4096);
    CHECK("mprotect_unmapped", mprotect(g, 4096, PROT_READ) == -1 && errno == ENOMEM);
    CHECK("mprotect_bad_args", mprotect(f + 1, 4096, PROT_READ) == -1 && errno == EINVAL &&
                                   mprotect(f, 4096, 64) == -1 && errno == EINVAL);
    char* none = mmap(0, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK("mmap_prot_none", none != MAP_FAILED && touch_faults(none, 0) && touch_faults(none, 1));
    if (none != MAP_FAILED) munmap(none, 4096);

    /* a page shared after fork stays private through mprotect */
    mprotect(f, 4096, PROT_READ | PROT_WRITE);
    f[0] = 'A';
    pid = fork();
    if (pid == 0) {
        if (mprotect(f, 4096, PROT_READ) || mprotect(f, 4096, PROT_READ | PROT_WRITE)) _exit(1);
        f[0] = 'B';
        _exit(f[0] == 'B' ? 0 : 2);
    }
    st = wait_status(pid);
    CHECK("mprotect_after_fork_cow", WIFEXITED(st) && WEXITSTATUS(st) == 0 && f[0] == 'A');

    /* generated code: written, then made executable */
#if defined(__x86_64__)
    static const unsigned char code[] = {0xb8, 0x2a, 0, 0, 0, 0xc3};            /* mov eax, 42; ret */
#elif defined(__aarch64__)
    static const unsigned int code[] = {0x52800540, 0xd65f03c0};                /* mov w0, #42; ret */
#elif defined(__arm__)
    static const unsigned int code[] = {0xe3a0002a, 0xe12fff1e};                /* mov r0, #42; bx lr */
#endif
    char* jit = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memcpy(jit, code, sizeof code);
    int ran = mprotect(jit, 4096, PROT_READ | PROT_EXEC) == 0 && ((int (*)(void))jit)() == 42;
    CHECK("mprotect_exec", ran && touch_faults(jit, 1));
    munmap(jit, 4096);

    /* madvise */
    f[0] = 'X';
    long before = present_pages(f);
    CHECK("madvise_dontneed", madvise(f, 4 * 4096, MADV_DONTNEED) == 0 && present_pages(f) == 0 && before > 0 &&
                                  f[0] == 0 && f[4096] == 0);
    /* the last page is a region of its own (read-only) */
    CHECK("madvise_willneed", madvise(f, 4 * 4096, MADV_WILLNEED) == 0 && present_pages(f) == 3 &&
                                  present_pages(f + 12288) == 1);
    CHECK("madvise_bad", madvise(f, 4096, 99) == -1 && errno == EINVAL && madvise(f + 4 * 4096 + 4096, 4096,
                             MADV_DONTNEED) == -1 && errno == ENOMEM && posix_madvise(f, 4096, POSIX_MADV_NORMAL) == 0);
    /* read-ahead advice on a file mapping: one fault fills 32 pages with SEQUENTIAL */
    {
        const char* path = "/tmp/ptest-advice.dat";
        int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
        static char blk[4096];
        int okw = fd >= 0;
        for (int i = 0; okw && i < 64; i++) {
            memset(blk, 'a' + i % 26, sizeof blk);
            okw = write(fd, blk, sizeof blk) == (ssize_t)sizeof blk;
        }
        char* m = okw ? mmap(0, 64 * 4096, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
        long normal = -1, seq = -1, seq2 = -1, rnd = -1;
        int data = 0;
        if (m != MAP_FAILED) {
            volatile char c = m[0];
            normal = present_pages(m);
            madvise(m, 64 * 4096, MADV_DONTNEED);
            int a = madvise(m, 64 * 4096, MADV_SEQUENTIAL);
            c = m[0];
            seq = a == 0 ? present_pages(m) : -2;
            c = m[32 * 4096]; /* the next window */
            seq2 = present_pages(m);
            data = m[31 * 4096] == 'a' + 31 % 26 && m[63 * 4096] == 'a' + 63 % 26;
            madvise(m, 64 * 4096, MADV_DONTNEED);
            a = madvise(m, 64 * 4096, MADV_RANDOM);
            c = m[4096];
            rnd = a == 0 ? present_pages(m) : -2;
            (void)c;
        }
        printf("  madvise: present after one fault: normal %ld, sequential %ld then %ld, random %ld\n", normal,
               seq, seq2, rnd);
        CHECK("madvise_sequential", seq == 32 && seq2 == 64 && data);
        CHECK("madvise_normal_random", normal == 1 && rnd == 1);
        /* advice on part of a region splits it */
        int part = m != MAP_FAILED && madvise(m + 4096, 4096, MADV_SEQUENTIAL) == 0 && present_pages(m + 4096) >= 0;
        CHECK("madvise_advice_split", part);
        if (m != MAP_FAILED) munmap(m, 64 * 4096);
        if (fd >= 0) close(fd);
        unlink(path);
    }
    /* munmap in the middle of an untouched region */
    munmap(f + 4096, 2 * 4096);
    CHECK("munmap_lazy_hole", touch_faults(f + 4096, 0) && touch_faults(f + 8192, 0) && !touch_faults(f + 12288, 0) &&
                                  !touch_faults(f, 1));
    munmap(f, 4 * 4096);

    /* file mappings are read on first touch; DONTNEED drops a private copy's changes */
    const char* path = "/tmp/ptest-lazy.dat";
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    char page[4096];
    for (int i = 0; i < 3; i++) {
        memset(page, 'a' + i, sizeof page);
        write(fd, page, sizeof page);
    }
    char* m = mmap(0, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    int okf = m != MAP_FAILED && present_pages(m) == 0 && m[8192] == 'c' && present_pages(m) == 1 && m[4095] == 'a';
    CHECK("demand_file_private", okf);
    if (m != MAP_FAILED) {
        m[0] = 'Z';
        madvise(m, 4096, MADV_DONTNEED);
        CHECK("madvise_dontneed_file", m[0] == 'a');
        munmap(m, 3 * 4096);
    }
    m = mmap(0, 3 * 4096, PROT_READ, MAP_SHARED, fd, 0);
    okf = m != MAP_FAILED && mprotect(m, 4096, PROT_READ | PROT_WRITE) == 0;
    if (okf) {
        m[1] = 'S';
        okf = msync(m, 4096, MS_SYNC) == 0 && lseek(fd, 0, SEEK_SET) == 0 && read(fd, page, 2) == 2 && page[1] == 'S' && m[4096] == 'b';
    }
    CHECK("mprotect_shared_file_writeback", okf);
    if (m != MAP_FAILED) munmap(m, 3 * 4096);
    close(fd);
    fd = open(path, O_RDONLY);
    m = mmap(0, 4096, PROT_READ, MAP_SHARED, fd, 0);
    CHECK("mprotect_shared_read_only_file", m != MAP_FAILED && mprotect(m, 4096, PROT_READ | PROT_WRITE) == -1 &&
                                                errno == EACCES && m[1] == 'S');
    if (m != MAP_FAILED) munmap(m, 4096);
    close(fd);
    unlink(path);
}

/* Out of memory: a process that copies a parent holding nearly all memory is killed (it is
 * the largest); the parent survives. Only on small machines. Pages are filled on first touch,
 * so the parent touches every page until little memory is left. */
/* Swap space (swapon -a at boot): pages written out on demand come back intact, through
 * faults, system calls, fork (shared slots), mprotect and munmap (slots released). */
static int swap_used(void) {
    mos_swapinfo sw;
    return mos_swapctl(MOS_SWAP_INFO, 0, &sw) ? -1 : (int)sw.used_pages;
}

static long swap_pageout(void) { return mos_swapctl(MOS_SWAP_PAGEOUT, 0, (void*)100000L); }

static int swap_check(const unsigned char* m, int pages, int salt) {
    for (int i = 0; i < pages; i++)
        for (int o = 0; o < 4096; o += 512)
            if (m[i * 4096 + o] != (unsigned char)(i * 13 + o / 512 + salt)) return 0;
    return 1;
}

static void test_swap(void) {
    mos_swapinfo sw;
    if (mos_swapctl(MOS_SWAP_INFO, 0, &sw) || geteuid() != 0) {
        printf("  swap: skipped (no swap space or not root)\n");
        return;
    }
    enum { PAGES = 256 };
    unsigned char* m = mmap(0, PAGES * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) {
        CHECK("swap_mmap", 0);
        return;
    }
    for (int i = 0; i < PAGES; i++)
        for (int o = 0; o < 4096; o += 512) m[i * 4096 + o] = (unsigned char)(i * 13 + o / 512);
    int before = swap_used();
    long out = swap_pageout();
    int used = swap_used();
    printf("  swap: %ld pages out, %d -> %d slots in use of %lu\n", out, before, used,
           (unsigned long)sw.total_pages);
    CHECK("swap_pageout", out >= PAGES && used >= before + PAGES);
    CHECK("swap_data_back", swap_check(m, PAGES, 0));
    mos_swapctl(MOS_SWAP_INFO, 0, &sw);
    CHECK("swap_pageins_counted", sw.pageins >= PAGES);

    /* a system call reads a swapped-out buffer and writes into another one */
    swap_pageout();
    int fd = open("/tmp/swaptest", O_RDWR | O_CREAT | O_TRUNC, 0600);
    long w = fd >= 0 ? (long)write(fd, m, 8 * 4096) : -2;
    swap_pageout();
    long r = w == 8 * 4096 && lseek(fd, 0, SEEK_SET) == 0 ? 0 : -2;
    while (r >= 0 && r < 8 * 4096) { /* read returns up to one transfer chunk */
        long g = (long)read(fd, m + 64 * 4096 + r, 8 * 4096 - r);
        if (g <= 0) break;
        r += g;
    }
    if (fd >= 0) close(fd);
    unlink("/tmp/swaptest");
    int ok = r == 8 * 4096, bad = -1;
    for (int i = 0; ok && i < 8; i++)
        if (memcmp(m + i * 4096, m + (64 + i) * 4096, 4096)) ok = 0, bad = i;
    if (!ok) printf("  swap: write %ld read %ld errno %d, page %d differs\n", w, r, errno, bad);
    CHECK("swap_syscall_buffers", ok);
    for (int i = 0; i < 8; i++) /* restore the pattern */
        for (int o = 0; o < 4096; o += 512) m[(64 + i) * 4096 + o] = (unsigned char)((64 + i) * 13 + o / 512);

    /* fork shares the slots; each side then has its own copy */
    swap_pageout();
    pid_t c = fork();
    if (c == 0) {
        if (!swap_check(m, PAGES, 0)) _exit(1);
        for (int i = 0; i < PAGES; i++) m[i * 4096] = 0x55;
        swap_pageout();
        for (int i = 0; i < PAGES; i++)
            if (m[i * 4096] != 0x55) _exit(2);
        _exit(0);
    }
    int st = c > 0 ? wait_status(c) : -1;
    CHECK("swap_fork_child", c > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK("swap_fork_parent_intact", swap_check(m, PAGES, 0));

    /* write protection survives a trip to swap space and back */
    mprotect(m, PAGES * 4096, PROT_READ);
    swap_pageout();
    int good = swap_check(m, PAGES, 0);
    mprotect(m, PAGES * 4096, PROT_READ | PROT_WRITE);
    CHECK("swap_mprotect", good);

    /* unmapping swapped-out pages releases their slots */
    swap_pageout();
    used = swap_used();
    munmap(m, PAGES * 4096);
    int after = swap_used();
    printf("  swap: %d slots in use, %d after munmap\n", used, after);
    CHECK("swap_munmap_releases", after >= 0 && after <= used - PAGES);
}

/* Make a swap file of n pages without holes; header: write the swap signature. */
static int make_swapfile(const char* path, int pages, int header) {
    static char page[4096];
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    int ok = 1;
    for (int i = 0; i < pages && ok; i++) {
        memset(page, 0, sizeof page);
        if (!i && header) memcpy(page, MOS_SWAP_MAGIC, 8);
        ok = write(fd, page, sizeof page) == (ssize_t)sizeof page;
    }
    return close(fd) == 0 && ok ? 0 : -1;
}

/* The area named path (MOS_SWAP_LIST), or -1. */
static int swap_find(const char* path, mos_swaparea* out) {
    for (long i = 0; mos_swapctl(MOS_SWAP_LIST, (void*)i, out) == 0; i++)
        if (!strcmp(out->name, path)) return (int)i;
    return -1;
}

static unsigned long swap_area_used(const char* path) {
    mos_swaparea a;
    return swap_find(path, &a) >= 0 ? (unsigned long)a.used_pages : 0;
}

/* Swap files on MOSFS: locked while on; pages go to the area of highest priority first, in
 * turns to areas of equal priority, and come back intact. */
static void test_swapfile(void) {
    if (geteuid() != 0) {
        printf("  swapfile: skipped (not root)\n");
        return;
    }
    const char* a = "/tmp/ptest-swap.a";
    const char* b = "/tmp/ptest-swap.b";
    const char* c = "/tmp/ptest-swap.c";
    enum { FPAGES = 129, PAGES = 64 };
    int made = make_swapfile(a, FPAGES, 1) == 0 && make_swapfile(b, FPAGES, 1) == 0 && make_swapfile(c, FPAGES, 1) == 0;
    CHECK("swapfile_make", made);
    if (!made) goto out;

    /* no header, holes */
    make_swapfile("/tmp/ptest-swap.nohdr", 8, 0);
    errno = 0;
    CHECK("swapfile_no_header", mos_swapctl(MOS_SWAP_ON, "/tmp/ptest-swap.nohdr", 0) < 0 && errno == EINVAL);
    unlink("/tmp/ptest-swap.nohdr");
    int hfd = open("/tmp/ptest-swap.holes", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (hfd >= 0) {
        char hdr[4096] = {0};
        memcpy(hdr, MOS_SWAP_MAGIC, 8);
        write(hfd, hdr, sizeof hdr);
        close(hfd);
    }
    truncate("/tmp/ptest-swap.holes", 64 * 4096);
    errno = 0;
    CHECK("swapfile_holes", mos_swapctl(MOS_SWAP_ON, "/tmp/ptest-swap.holes", 0) < 0 && errno == EINVAL);
    unlink("/tmp/ptest-swap.holes");

    /* two files at priority 20000, one at 100 */
    long ra = mos_swapctl(MOS_SWAP_ON, a, (void*)(long)(MOS_SWAP_PREFER | 20000));
    long rb = mos_swapctl(MOS_SWAP_ON, b, (void*)(long)(MOS_SWAP_PREFER | 20000));
    long rc = mos_swapctl(MOS_SWAP_ON, c, (void*)(long)(MOS_SWAP_PREFER | 100));
    mos_swaparea ar;
    int found = swap_find(a, &ar) >= 0 && ar.type == MOS_SWAP_FILE && ar.prio == 20000 &&
                ar.total_pages == FPAGES - 1;
    printf("  swapfile: on %ld %ld %ld, %s type %u prio %d, %lu pages, %u extents\n", ra, rb, rc, a,
           (unsigned)ar.type, (int)ar.prio, (unsigned long)ar.total_pages, (unsigned)ar.extents);
    CHECK("swapfile_on", ra == 0 && rb == 0 && rc == 0 && found);
    errno = 0;
    CHECK("swapfile_twice", mos_swapctl(MOS_SWAP_ON, a, 0) < 0 && errno == EBUSY);

    /* locked while on */
    errno = 0;
    int ofd = open(a, O_RDONLY);
    int busy_open = ofd < 0 && errno == ETXTBSY;
    if (ofd >= 0) close(ofd);
    errno = 0;
    int busy_unlink = unlink(a) < 0 && errno == ETXTBSY;
    errno = 0;
    int busy_trunc = truncate(a, 4096) < 0 && errno == ETXTBSY;
    errno = 0;
    int busy_rename = rename(a, "/tmp/ptest-swap.x") < 0 && errno == ETXTBSY;
    make_swapfile("/tmp/ptest-swap.y", 1, 0);
    errno = 0;
    int busy_replace = rename("/tmp/ptest-swap.y", a) < 0 && errno == ETXTBSY;
    unlink("/tmp/ptest-swap.y");
    CHECK("swapfile_locked", busy_open && busy_unlink && busy_trunc && busy_rename && busy_replace);

    /* pages go to a and b in turns, not to c */
    unsigned char* m = mmap(0, PAGES * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) {
        CHECK("swapfile_mmap", 0);
        goto off;
    }
    for (int i = 0; i < PAGES; i++)
        for (int o = 0; o < 4096; o += 512) m[i * 4096 + o] = (unsigned char)(i * 13 + o / 512 + 7);
    unsigned long ua = swap_area_used(a), ub = swap_area_used(b), uc = swap_area_used(c);
    long n = mos_swapctl(MOS_SWAP_PAGEOUT, 0, (void*)(long)PAGES);
    unsigned long da = swap_area_used(a) - ua, db = swap_area_used(b) - ub, dc = swap_area_used(c) - uc;
    printf("  swapfile: %ld pages out: %lu to a, %lu to b, %lu to c\n", n, da, db, dc);
    CHECK("swapfile_equal_priority", n >= PAGES / 2 && da >= 8 && db >= 8 && dc == 0);
    CHECK("swapfile_data_back", swap_check(m, PAGES, 7));

    /* a and b go off (their pages come back); c then takes the pages */
    for (int i = 0; i < PAGES; i++) m[i * 4096] ^= 0; /* touch */
    mos_swapctl(MOS_SWAP_PAGEOUT, 0, (void*)(long)PAGES);
    long oa = mos_swapctl(MOS_SWAP_OFF, a, 0);
    CHECK("swapfile_off_reads_back", oa == 0 && swap_find(a, &ar) < 0 && swap_check(m, PAGES, 7));
    mos_swapctl(MOS_SWAP_OFF, b, 0);
    uc = swap_area_used(c);
    n = mos_swapctl(MOS_SWAP_PAGEOUT, 0, (void*)(long)PAGES);
    dc = swap_area_used(c) - uc;
    printf("  swapfile: after swapoff of a and b, %ld pages out, %lu to c\n", n, dc);
    CHECK("swapfile_lower_priority", dc >= 8 && swap_check(m, PAGES, 7));
    munmap(m, PAGES * 4096);
off:
    mos_swapctl(MOS_SWAP_OFF, a, 0);
    mos_swapctl(MOS_SWAP_OFF, b, 0);
    errno = 0;
    CHECK("swapfile_off", mos_swapctl(MOS_SWAP_OFF, c, 0) == 0 && unlink(a) == 0 && unlink(b) == 0);
out:
    unlink(a);
    unlink(b);
    unlink(c);
}

static unsigned long meminfo_kb(const char* key) {
    char buf[1024];
    int fd = open("/proc/meminfo", O_RDONLY);
    if (fd < 0) return 0;
    int n = (int)read(fd, buf, sizeof buf - 1);
    close(fd);
    buf[n > 0 ? n : 0] = 0;
    char* at = strstr(buf, key);
    return at ? strtoul(at + strlen(key) + 1, 0, 10) : 0;
}

/* Memory runs out: pages go to swap space instead of a process being killed. */
static void test_swap_pressure(void) {
    mos_swapinfo sw;
    mos_sysinfo si;
    mos_get_sysinfo(&si);
    if (mos_swapctl(MOS_SWAP_INFO, 0, &sw) || si.total_mem > (1ull << 30) || sw.total_pages < 2048) {
        printf("  swap_pressure: skipped\n");
        return;
    }
    unsigned long out0 = (unsigned long)sw.pageouts, used0 = (unsigned long)sw.used_pages;
    pid_t c = fork();
    if (c == 0) {
        enum { CHUNK = 1 << 20, MAXC = 1024 };
        static unsigned char* chunks[MAXC];
        unsigned long reserve = meminfo_kb("UserReserve:");
        int n = 0, extra = -1;
        /* fill memory to just above the reserve (or until kpaged, which keeps free memory up,
           has started writing pages out), then 12 MiB more */
        while (n < MAXC) {
            mos_sysinfo now;
            mos_swapinfo sn;
            mos_get_sysinfo(&now);
            int paging = mos_swapctl(MOS_SWAP_INFO, 0, &sn) == 0 && sn.pageouts >= out0 + 256;
            if (extra < 0 && ((now.free_mem >> 10) < reserve + 6 * 1024 || paging)) extra = n + 12;
            if (extra >= 0 && n >= extra) break;
            unsigned char* m = mmap(0, CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (m == MAP_FAILED) _exit(10);
            for (int o = 0; o < CHUNK; o += 4096) m[o] = (unsigned char)(n * 7 + o / 4096);
            chunks[n++] = m;
        }
        if (extra < 0) _exit(11);
        for (int i = 0; i < n; i++)
            for (int o = 0; o < CHUNK; o += 4096)
                if (chunks[i][o] != (unsigned char)(i * 7 + o / 4096)) _exit(12);
        _exit(0);
    }
    int st = wait_status(c);
    mos_swapctl(MOS_SWAP_INFO, 0, &sw);
    printf("  swap_pressure: child status %x, %lu pages written out (swap %lu of %lu used before, %lu after)\n",
           st, (unsigned long)sw.pageouts - out0, used0, (unsigned long)sw.total_pages,
           (unsigned long)sw.used_pages);
    CHECK("swap_pressure_no_kill", WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK("swap_pressure_paged", sw.pageouts - out0 >= 1024);
}

/* kpaged writes dirty MAP_SHARED pages back by itself, without msync or munmap. */
static void test_writeback(void) {
    const char* path = "/tmp/ptest-wb.dat";
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    static char zero[3 * 4096];
    int ok = fd >= 0 && write(fd, zero, sizeof zero) == (ssize_t)sizeof zero;
    char* m = ok ? mmap(0, 3 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    ok = m != MAP_FAILED;
    unsigned long before = meminfo_kb("WrittenBack:"), now = before, young = 0;
    if (ok) {
        for (int i = 0; i < 3; i++) memcpy(m + i * 4096, "BACKGROUND", 10);
        usleep(2500000); /* pages are written once they have been dirty for 5 s */
        young = meminfo_kb("WrittenBack:") - before;
        unsigned long dirty = meminfo_kb("Dirty:");
        printf("  writeback: after 2.5 s %lu kB written, %lu kB dirty\n", young, dirty);
        CHECK("writeback_waits", young == 0 && dirty >= 12);
        for (int t = 0; t < 50 && now < before + 12; t++) { /* up to 12.5 s in all */
            usleep(200000);
            now = meminfo_kb("WrittenBack:");
        }
    }
    printf("  writeback: %lu kB written back in the background\n", now - before);
    CHECK("writeback_background", ok && now >= before + 12);
    char rd[10] = {0};
    ok = ok && lseek(fd, 8192, SEEK_SET) == 8192 && read(fd, rd, 10) == 10;
    CHECK("writeback_contents", ok && !memcmp(rd, "BACKGROUND", 10));
    if (m != MAP_FAILED) munmap(m, 3 * 4096);
    if (fd >= 0) close(fd);
    unlink(path);
    /* more dirty pages than the limit: written at once, before they are old enough */
    unsigned long limit = meminfo_kb("DirtyLimit:"), len = (limit + 1024) * 1024;
    if (limit > 16384) { /* the file would not fit on the test disk */
        printf("  writeback_limit: skipped (%lu kB limit)\n", limit);
        return;
    }
    fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    ok = fd >= 0 && limit > 0;
    for (unsigned long o = 0; ok && o < len; o += sizeof zero) ok = write(fd, zero, sizeof zero) == (ssize_t)sizeof zero;
    if (!ok) printf("  writeback_limit: making the %lu kB file failed (errno %d)\n", len / 1024, errno);
    m = ok ? mmap(0, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    if (ok && m == MAP_FAILED) printf("  writeback_limit: mmap failed (errno %d)\n", errno);
    ok = m != MAP_FAILED;
    CHECK("writeback_limit_setup", ok);
    before = now = meminfo_kb("WrittenBack:");
    unsigned long hits0 = meminfo_kb("DirtyLimitHits:"), hits = hits0;
    if (ok) {
        volatile unsigned char sum = 0;
        for (unsigned long o = 0; o < len; o += 4096) sum += m[o]; /* map them first (clean) */
        (void)sum;
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (unsigned long o = 0; o < len; o += 4096) m[o] = 1; /* then dirty them quickly */
        clock_gettime(CLOCK_MONOTONIC, &t1);
        printf("  writeback: %lu pages dirtied in %ld ms\n", len / 4096,
               (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000));
        for (int t = 0; t < 20 && hits == hits0; t++) { /* up to 4 s: before they age */
            usleep(200000);
            hits = meminfo_kb("DirtyLimitHits:");
        }
        for (int t = 0; t < 300 && now < before + limit; t++) { /* the pass may take a while */
            usleep(200000);
            now = meminfo_kb("WrittenBack:");
        }
    }
    printf("  writeback: %lu kB dirty over a %lu kB limit, %lu limit passes, %lu kB written\n", len / 1024,
           limit, hits - hits0, now - before);
    CHECK("writeback_limit", ok && hits > hits0 && now >= before + limit);
    if (m != MAP_FAILED) munmap(m, len);
    if (fd >= 0) close(fd);
    unlink(path);
}

/* Free memory under kpaged's low watermark: it pages out until the high one, before any
 * allocation has to wait for it. */
static void test_swap_background(void) {
    mos_swapinfo sw;
    mos_sysinfo si;
    mos_get_sysinfo(&si);
    /* room in swap for a few refills from the low to the high watermark */
    if (mos_swapctl(MOS_SWAP_INFO, 0, &sw) || si.total_mem > (1ull << 30) || sw.total_pages < 2048 ||
        sw.total_pages - sw.used_pages < 4 * (sw.high_pages - sw.low_pages)) {
        printf("  swap_background: skipped\n");
        return;
    }
    unsigned long bg0 = (unsigned long)sw.bg_pageouts;
    unsigned long low = (unsigned long)sw.low_pages * 4096;
    pid_t c = fork();
    if (c == 0) {
        enum { CHUNK = 1 << 20, MAXC = 1024 };
        int n = 0;
        mos_sysinfo now;
        for (;;) { /* fill memory until it is under the low watermark or kpaged has started */
            mos_swapinfo s1;
            mos_swapctl(MOS_SWAP_INFO, 0, &s1);
            mos_get_sysinfo(&now);
            /* once kpaged pages out it keeps free memory above the low mark: filling on would
               only fill swap space and end in the OOM killer */
            if (now.free_mem < low || s1.bg_pageouts > bg0) break;
            if (n == MAXC) _exit(10);
            unsigned char* m = mmap(0, CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (m == MAP_FAILED) _exit(11);
            for (int o = 0; o < CHUNK; o += 4096) m[o] = (unsigned char)(n + o / 4096);
            n++;
        }
        for (int t = 0; t < 50; t++) { /* up to 5 s for kpaged */
            mos_swapinfo s2;
            mos_swapctl(MOS_SWAP_INFO, 0, &s2);
            mos_get_sysinfo(&now);
            if (s2.bg_pageouts > bg0 && now.free_mem >= low) _exit(0);
            usleep(100000);
        }
        _exit(12);
    }
    int st = wait_status(c);
    mos_swapctl(MOS_SWAP_INFO, 0, &sw);
    printf("  swap_background: child status %x, %lu pages written out by kpaged (low %lu, high %lu)\n",
           st, (unsigned long)sw.bg_pageouts - bg0, (unsigned long)sw.low_pages, (unsigned long)sw.high_pages);
    CHECK("swap_background", WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

/* Memory runs out inside a system call: spawn reclaims (cached pages, then the OOM killer)
   and runs again instead of failing with ENOMEM. Swap is off meanwhile, so the shortage is
   real. */
static void test_syscall_oom(void) {
    mos_sysinfo si;
    mos_get_sysinfo(&si);
    if (si.total_mem > (1ull << 30)) {
        printf("  syscall_oom: skipped (%lu MiB)\n", (unsigned long)(si.total_mem >> 20));
        return;
    }
    static mos_swaparea saved[MOS_SWAP_AREAS];
    int ns = 0;
    while (ns < MOS_SWAP_AREAS && mos_swapctl(MOS_SWAP_LIST, (void*)(long)ns, &saved[ns]) == 0) ns++;
    if (ns) mos_swapctl(MOS_SWAP_OFF, "", 0);
    unsigned long kills0 = meminfo_kb("OomKills:"), retries0 = meminfo_kb("SyscallRetries:");
    int pfd[2];
    if (pipe(pfd)) pfd[0] = pfd[1] = -1;
    pid_t hog = pfd[0] >= 0 ? fork() : -1;
    if (hog == 0) {
        close(pfd[0]);
        unsigned long reserve = meminfo_kb("UserReserve:") / 4; /* pages */
        /* fill memory to 32 pages above the reserve: big steps first, then small ones */
        for (;;) {
            mos_sysinfo now;
            mos_get_sysinfo(&now);
            unsigned long fr = (unsigned long)(now.free_mem >> 12);
            if (fr <= reserve + 32) break;
            size_t step = fr > reserve + 4096 ? (1 << 20) : fr > reserve + 256 ? (64 << 10) : (16 << 10);
            char* m = mmap(0, step, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (m == MAP_FAILED) _exit(10);
            for (size_t o = 0; o < step; o += 4096) m[o] = 1;
        }
        char x = 'x';
        write(pfd[1], &x, 1);
        for (;;) mos_sleep_ms(1000);
    }
    if (pfd[1] >= 0) close(pfd[1]);
    char x = 0;
    int ready = hog > 0 && read(pfd[0], &x, 1) == 1;
    if (pfd[0] >= 0) close(pfd[0]);
    char* av[] = {"ptest", "--exit", 0};
    pid_t c = ready ? mos_spawn("/bin/ptest", av, 0, 0, 0) : -1;
    int err = errno;
    int st = c > 0 ? wait_status(c) : -1;
    if (hog > 0) kill(hog, SIGKILL);
    int hs = hog > 0 ? wait_status(hog) : -1;
    for (int i = 0; i < ns; i++) /* chosen priorities kept; default (negative) ones are given anew */
        mos_swapctl(MOS_SWAP_ON, saved[i].name, (void*)(long)(saved[i].prio >= 0 ? MOS_SWAP_PREFER | saved[i].prio : 0));
    unsigned long kills = meminfo_kb("OomKills:") - kills0, retries = meminfo_kb("SyscallRetries:") - retries0;
    printf("  syscall_oom: spawn %d (errno %d), status %x, hog status %x, %lu retries, %lu kills\n", (int)c,
           c > 0 ? 0 : err, st, hs, retries, kills);
    CHECK("syscall_oom_spawn", c > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 7);
    CHECK("syscall_oom_retried", retries >= 1);
    CHECK("syscall_oom_hog_gone", WIFSIGNALED(hs) && WTERMSIG(hs) == SIGKILL);
    mos_swapinfo sw;
    CHECK("syscall_oom_swap_back", !ns || (mos_swapctl(MOS_SWAP_INFO, 0, &sw) == 0 && sw.total_pages > 0));
}

static void test_oom(void) {
    mos_sysinfo si;
    mos_get_sysinfo(&si);
    if (si.total_mem > (1ull << 30)) {
        printf("  oom: skipped (%lu MiB)\n", (unsigned long)(si.total_mem >> 20));
        return;
    }
    pid_t c = fork();
    if (c == 0) {
        enum { CHUNK = 4 << 20, MAXC = 512 };
        static char* chunks[MAXC];
        int n = 0;
        while (n < MAXC) {
            mos_sysinfo now;
            mos_get_sysinfo(&now);
            if (now.free_mem < (40ull << 20)) break;
            char* m = mmap(0, CHUNK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (m == MAP_FAILED) break;
            for (int o = 0; o < CHUNK; o += 4096) m[o] = 1;
            chunks[n++] = m;
        }
        if (n < 4) _exit(10);
        munmap(chunks[--n], CHUNK); /* room for the fork and our own needs */
        pid_t g = fork();
        if (g == 0) {
            for (int i = 0; i < n; i++)
                for (int o = 0; o < CHUNK; o += 4096) chunks[i][o] = 2; /* copy every page */
            _exit(0);  /* not reached: there is not enough memory */
        }
        if (g < 0) _exit(11);
        int st = wait_status(g);
        if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL) _exit(12);
        for (int i = 0; i < n; i++)
            if (chunks[i][0] != 1) _exit(13); /* our memory is intact */
        _exit(0);
    }
    int st = wait_status(c);
    printf("  oom: child status %x\n", st);
    CHECK("oom_kills_largest", WIFEXITED(st) && WEXITSTATUS(st) == 0);
    mos_sleep_ms(50);
    mos_sysinfo after;
    mos_get_sysinfo(&after);
    CHECK("oom_memory_returned", after.free_mem + (16 << 20) >= si.free_mem);
}

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "--addr")) return print_addresses();
    if (argc > 1 && !strcmp(argv[1], "--exit")) return 7;
    if (argc > 1 && !strcmp(argv[1], "--fds")) return check_fds(argc, argv);
    setvbuf(stdout, 0, _IONBF, 0); // forked children must not re-flush buffered output
    test_fork_basic();
    test_cow();
    test_fork_memory_returned();
    test_exec();
    test_handlers();
    test_rtsignals();
    test_fault_signal();
    test_sigaltstack();
    test_default_actions();
    test_stop_continue();
    test_groups();
    test_terminal_jobs();
    test_winsize();
    test_timers();
    test_restart();
    test_descriptors();
    test_poll();
    test_eintr_and_sigchld();
    test_layout();
    test_affinity();
    test_ipc();
    test_permissions();
    test_capabilities();
    test_quotas();
    test_procfs();
    test_mmap_file();
    test_mmap_coherent();
    test_fsync();
    test_ftruncate();
    test_utime_pread();
    test_timezones();
    test_unix_sockets();
    test_scm_rights();
    test_epoll();
    test_ipv6();
    test_loopback();
    test_loopback_bulk();
    test_ipv6_sockets();
    test_net3();
    test_peercred_gc();
    test_scm_credentials();
    test_exec_threads();
    test_ptrace();
    test_memory2();
    test_swap();
    test_swapfile();
    test_swap_pressure();
    test_swap_background();
    test_writeback();
    test_syscall_oom();
    test_oom();
    printf("PTEST-DONE fail=%d\n", g_fail);
    return g_fail;
}
