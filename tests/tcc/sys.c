/* tcc on MOS: stdio files, the heap, sockets, processes, threads and MOS system calls. Prints one
   "ok"/"FAIL" line per check and "sys: N failed" at the end. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <mos/mos.h>
#include <mos/usys.h>

static int failed;

static void check(const char* what, int ok) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failed++;
}

static int cmp_int(const void* a, const void* b) { return *(const int*)a - *(const int*)b; }

static __thread int tls_counter = 5;
static void* worker(void* arg) {
    tls_counter += (int)(long)arg;
    return (void*)(long)tls_counter;
}

int main(void) {
    /* stdio on a file */
    FILE* f = fopen("/tmp/tcc-sys.txt", "w");
    check("fopen for writing", f != NULL);
    if (f) {
        for (int i = 0; i < 100; i++) fprintf(f, "line %d %.1f\n", i, i * 0.5);
        fclose(f);
    }
    f = fopen("/tmp/tcc-sys.txt", "r");
    char line[64];
    int lines = 0, last = -1;
    double half = 0;
    while (f && fgets(line, sizeof line, f)) {
        lines++;
        sscanf(line, "line %d %lf", &last, &half);
    }
    if (f) fclose(f);
    check("fgets/sscanf read back 100 lines", lines == 100 && last == 99 && half == 49.5);
    check("remove", remove("/tmp/tcc-sys.txt") == 0 && fopen("/tmp/tcc-sys.txt", "r") == NULL);

    /* the heap */
    int n = 10000;
    int* a = malloc(n * sizeof *a);
    for (int i = 0; i < n; i++) a[i] = (i * 7919) % n;
    qsort(a, n, sizeof *a, cmp_int);
    int sorted = 1;
    for (int i = 0; i < n; i++) sorted &= a[i] == i;
    a = realloc(a, 2 * n * sizeof *a);
    check("malloc/qsort/realloc", a && sorted);
    free(a);
    char* s = strdup("dup");
    check("strdup", s && !strcmp(s, "dup"));
    free(s);

    /* sockets: a Unix stream pair across fork, and an IPv4 socket */
    int sv[2];
    check("socketpair", socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        close(sv[0]);
        char buf[32] = {0};
        ssize_t r = read(sv[1], buf, sizeof buf - 1);
        for (ssize_t i = 0; i < r; i++) buf[i] = buf[i] >= 'a' && buf[i] <= 'z' ? buf[i] - 32 : buf[i];
        write(sv[1], buf, r > 0 ? (size_t)r : 0);
        _exit(7);
    }
    close(sv[1]);
    write(sv[0], "ping", 4);
    char reply[16] = {0};
    ssize_t got = read(sv[0], reply, sizeof reply - 1);
    int status = 0;
    waitpid(pid, &status, 0);
    check("fork + socketpair round trip", got == 4 && !strcmp(reply, "PING"));
    check("waitpid exit status", WIFEXITED(status) && WEXITSTATUS(status) == 7);
    close(sv[0]);
    int u = socket(AF_INET, SOCK_DGRAM, 0);
    struct in_addr ia;
    check("socket(AF_INET) and inet_pton", u >= 0 && inet_pton(AF_INET, "10.0.2.2", &ia) == 1 &&
          ntohl(ia.s_addr) == 0x0A000202 && ntohs(htons(8080)) == 8080 &&
          ((unsigned char*)&ia.s_addr)[0] == 10);
    if (u >= 0) close(u);

    /* threads and thread-local storage */
    pthread_t t;
    void* ret = 0;
    check("pthread_create/join with __thread",
          pthread_create(&t, NULL, worker, (void*)10L) == 0 && pthread_join(t, &ret) == 0 &&
          (long)ret == 15 && tls_counter == 5);

    errno = 0;
    check("errno", close(-1) == -1 && errno == EBADF);

    /* strtod is correctly rounded (bit patterns, not literals: tcc itself parses those with it) */
    static const struct { const char* s; unsigned long long bits; } fp[] = {
        {"0.1", 0x3fb999999999999aull}, {"1e23", 0x44b52d02c7e14af6ull},
        {"2.2250738585072014e-308", 0x0010000000000000ull}, {"4.9e-324", 1},
        {"1.7976931348623157e308", 0x7fefffffffffffffull}, {"0x1.8p1", 0x4008000000000000ull},
        {"123456789012345678901234567890", 0x45f8ee90ff6c373eull},
        {"3.141592653589793238462643383279", 0x400921fb54442d18ull},
    };
    int fp_ok = 1;
    for (unsigned i = 0; i < sizeof fp / sizeof fp[0]; i++) {
        union { double d; unsigned long long u; } v;
        v.d = strtod(fp[i].s, NULL);
        if (v.u != fp[i].bits) { printf("     strtod(%s) = %016llx\n", fp[i].s, v.u); fp_ok = 0; }
    }
    check("strtod", fp_ok);

    /* MOS's own API: an inline system call (register variables, svc/syscall) */
    mos_utsname un;
    check("raw system call and mos_uname", mos_syscall0(SYS_GETPID) == getpid() &&
          mos_uname(&un) == 0 && !strcmp(un.sysname, "MOS"));
    printf("sys: %d failed\n", failed);
    return failed != 0;
}
