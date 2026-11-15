/* Process model tests: fork (copy-on-write), exec, wait status, POSIX signals.
 * Output: "PTEST name PASS|FAIL" lines, then "PTEST-DONE fail=N"; exit status = N. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <setjmp.h>
#include <sys/wait.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <grp.h>
#include <sched.h>
#include <mos/mos.h>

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

    // stop signals are ignored (no job control)
    pid = fork();
    if (pid == 0) {
        mos_sleep_ms(50);
        _exit(3);
    }
    kill(pid, SIGSTOP);
    st = wait_status(pid);
    CHECK("sigstop_ignored", WIFEXITED(st) && WEXITSTATUS(st) == 3);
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
    CHECK("aslr_code_static", ok && ca == cb); // ET_EXEC images are not relocated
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
    long mask = mos_get_affinity(0);
    int cpus = 0, pinned_ok = 1;
    for (int c = 0; c < 32; c++) {
        if (!(mask & (1L << c))) continue;
        cpus++;
        if (mos_set_affinity(0, 1UL << c)) { pinned_ok = 0; break; }
        for (int i = 0; i < 200 && pinned_ok; i++) {
            if (sched_getcpu() != c) pinned_ok = 0;
            sched_yield();
        }
    }
    mos_set_affinity(0, (unsigned long)mask);
    printf("  %d CPU(s) in the affinity mask\n", cpus);
    CHECK("affinity_pins_thread", mask > 0 && cpus >= 1 && pinned_ok);
    errno = 0;
    CHECK("affinity_rejects_empty_mask", mos_set_affinity(0, 0) == -1 && errno == EINVAL);
    unsigned char r1[32], r2[32];
    CHECK("getrandom", getrandom(r1, sizeof r1, 0) == 32 && getrandom(r2, sizeof r2, 0) == 32 && memcmp(r1, r2, 32));
}

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "--addr")) return print_addresses();
    setvbuf(stdout, 0, _IONBF, 0); // forked children must not re-flush buffered output
    test_fork_basic();
    test_cow();
    test_fork_memory_returned();
    test_exec();
    test_handlers();
    test_fault_signal();
    test_default_actions();
    test_eintr_and_sigchld();
    test_layout();
    test_affinity();
    test_ipc();
    test_permissions();
    printf("PTEST-DONE fail=%d\n", g_fail);
    return g_fail;
}
