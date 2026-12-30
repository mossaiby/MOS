/* User-mode integration tests: run as a ring-3 process, report over stdout. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <setjmp.h>
#include <math.h>
#include <time.h>
#include <mos/mos.h>
#include <fnmatch.h>
#include <glob.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <wchar.h>
#include <wctype.h>
#include <locale.h>
#include <langinfo.h>
#include <link.h>
#include <getopt.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <fenv.h>
#include <iconv.h>
#include <regex.h>

static int g_fail;

/* dl_iterate_phdr: one object whose PT_LOAD segments hold this function, with PT_GNU_EH_FRAME */
struct phdr_seen { int calls, has_eh, has_self; };
static int phdr_cb(struct dl_phdr_info* info, size_t size, void* data) {
    struct phdr_seen* s = data;
    uintptr_t self = (uintptr_t)&phdr_cb;
    s->calls++;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr)* p = &info->dlpi_phdr[i];
        if (p->p_type == PT_GNU_EH_FRAME) s->has_eh = 1;
        if (p->p_type == PT_LOAD && self >= info->dlpi_addr + p->p_vaddr &&
            self < info->dlpi_addr + p->p_vaddr + p->p_memsz)
            s->has_self = 1;
    }
    return size >= sizeof *info ? 0 : 1;
}
#define CHECK(name, cond)                                         \
    do {                                                          \
        int ok_ = (cond);                                         \
        printf("UTEST %s %s\n", name, ok_ ? "PASS" : "FAIL");     \
        if (!ok_) g_fail++;                                       \
    } while (0)

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static long g_counter;
static __thread int t_value = 7;

/* readers-writer lock: writers increment two counters that readers check are equal */
static pthread_rwlock_t g_rw = PTHREAD_RWLOCK_INITIALIZER;
static volatile long g_rw_a, g_rw_b;
static volatile int g_rw_torn;
static void* rw_worker(void* arg) {
    for (int i = 0; i < 2000; i++) {
        if ((long)arg) {
            pthread_rwlock_wrlock(&g_rw);
            g_rw_a++;
            if ((i & 63) == 0) sched_yield();
            g_rw_b++;
        } else {
            pthread_rwlock_rdlock(&g_rw);
            if (g_rw_a != g_rw_b) g_rw_torn = 1;
        }
        pthread_rwlock_unlock(&g_rw);
    }
    return 0;
}

static void* worker(void* arg) {
    long id = (long)arg;
    t_value = (int)id * 100;
    for (int i = 0; i < 20000; i++) {
        pthread_mutex_lock(&g_mu);
        g_counter++;
        pthread_mutex_unlock(&g_mu);
        if ((i & 1023) == 0) sched_yield();
    }
    return (void*)(long)(t_value + 1);
}

static pthread_mutex_t g_pm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pc = PTHREAD_COND_INITIALIZER;
static int g_turn, g_rounds;

static void* ponger(void* arg) {
    (void)arg;
    for (int i = 0; i < 100; i++) {
        pthread_mutex_lock(&g_pm);
        while (g_turn != 1) pthread_cond_wait(&g_pc, &g_pm);
        g_turn = 0;
        g_rounds++;
        pthread_cond_broadcast(&g_pc);
        pthread_mutex_unlock(&g_pm);
    }
    return 0;
}

static int cmp_int(const void* a, const void* b) { return *(const int*)a - *(const int*)b; }

/* getopt, uname, termios, fenv, iconv, regex and fcntl record locks */
static int re_match(const char* pat, int cf, const char* s, int ef, int so, int eo) {
    regex_t re;
    regmatch_t m[1];
    if (regcomp(&re, pat, cf)) return 0;
    int r = regexec(&re, s, 1, m, ef);
    regfree(&re);
    if (so < 0) return r == REG_NOMATCH;
    return r == 0 && m[0].rm_so == so && m[0].rm_eo == eo;
}
static int re_err(const char* pat, int cf) {
    regex_t re;
    int r = regcomp(&re, pat, cf);
    if (!r) regfree(&re);
    return r;
}
static int conv(const char* to, const char* from, const char* in, size_t n, char* out, size_t cap, size_t* outn, size_t* ret) {
    iconv_t cd = iconv_open(to, from);
    if (cd == (iconv_t)-1) return -1;
    char* ip = (char*)in;
    char* op = out;
    size_t il = n, ol = cap;
    *ret = iconv(cd, &ip, &il, &op, &ol);
    int e = *ret == (size_t)-1 ? errno : 0;
    *outn = cap - ol;
    iconv_close(cd);
    return e;
}
static int lk(int fd, int cmd, int type, long start, long len) {
    struct flock fl = {(short)type, SEEK_SET, start, len, 0};
    return fcntl(fd, cmd, &fl);
}
static int lk_test(int fd, int type, long start, long len, struct flock* out) {
    struct flock fl = {(short)type, SEEK_SET, start, len, 0};
    int r = fcntl(fd, F_GETLK, &fl);
    *out = fl;
    return r;
}

static void libc_extras(void) {
    {
        char* av[] = {"prog", "-ab", "-c", "val", "-dfoo", "--", "-x", 0};
        int ok = getopt(7, av, "abc:d:") == 'a' && getopt(7, av, "abc:d:") == 'b' &&
                 getopt(7, av, "abc:d:") == 'c' && !strcmp(optarg, "val") &&
                 getopt(7, av, "abc:d:") == 'd' && !strcmp(optarg, "foo") &&
                 getopt(7, av, "abc:d:") == -1 && optind == 6;
        char* av2[] = {"prog", "-z", "-c", 0};
        optind = 1; opterr = 0;
        ok = ok && getopt(3, av2, ":c:") == '?' && optopt == 'z' && getopt(3, av2, ":c:") == ':' && optopt == 'c';
        int flag = 0, idx = -1;
        struct option lo[] = {{"verbose", no_argument, 0, 'v'}, {"name", required_argument, 0, 'n'},
                              {"size", required_argument, &flag, 7}, {0, 0, 0, 0}};
        char* av3[] = {"prog", "--verbose", "--name=x", "--size", "5", "--verb", "-v", "file", 0};
        optind = 0;
        ok = ok && getopt_long(8, av3, "v", lo, &idx) == 'v' && idx == 0 &&
             getopt_long(8, av3, "v", lo, &idx) == 'n' && !strcmp(optarg, "x") &&
             getopt_long(8, av3, "v", lo, &idx) == 0 && flag == 7 && !strcmp(optarg, "5") && idx == 2 &&
             getopt_long(8, av3, "v", lo, &idx) == 'v' && getopt_long(8, av3, "v", lo, &idx) == 'v' &&
             getopt_long(8, av3, "v", lo, &idx) == -1 && optind == 7;
        optind = 1; opterr = 1;
        CHECK("getopt", ok);
    }
    {
        struct utsname u;
        CHECK("uname_posix", uname(&u) == 0 && !strcmp(u.sysname, "MOS") && !strcmp(u.nodename, "mos") &&
                             u.machine[0] && u.release[0]);
    }
    {
        int fds[2], ok = mos_pty_open(fds) == 0;
        struct termios t, saved;
        char b[16];
        ok = ok && tcgetattr(fds[1], &t) == 0 && (t.c_lflag & (ICANON | ECHO | ISIG)) == (ICANON | ECHO | ISIG);
        saved = t;
        fcntl(fds[0], F_SETFL, O_NONBLOCK);
        t.c_lflag &= ~ECHO;                       /* a password prompt: lines, no echo */
        ok = ok && tcsetattr(fds[1], TCSANOW, &t) == 0 && write(fds[0], "pw\n", 3) == 3 &&
             read(fds[1], b, sizeof b) == 3 && !memcmp(b, "pw\n", 3) && read(fds[0], b, sizeof b) < 0 && errno == EAGAIN;
        ok = ok && tcsetattr(fds[1], TCSANOW, &saved) == 0 && write(fds[0], "x\n", 2) == 2 &&
             read(fds[1], b, sizeof b) == 2 && read(fds[0], b, sizeof b) > 0;    /* echoed again */
        t = saved;
        cfmakeraw(&t);
        ok = ok && tcsetattr(fds[1], TCSAFLUSH, &t) == 0 && tcgetattr(fds[1], &t) == 0 &&
             !(t.c_lflag & (ICANON | ECHO | ISIG)) && write(fds[0], "\003", 1) == 1 &&
             read(fds[1], b, sizeof b) == 1 && b[0] == 3;
        ok = ok && tcsetattr(fds[1], TCSANOW, &saved) == 0 && cfgetospeed(&saved) == B38400 &&
             cfsetspeed(&t, B9600) == 0 && cfgetispeed(&t) == B9600;
        close(fds[0]); close(fds[1]);
        int fd = open("/tmp/ut_tty", O_CREAT | O_RDWR, 0644);
        ok = ok && fd >= 0 && tcgetattr(fd, &t) < 0 && errno == ENOTTY;
        close(fd);
        unlink("/tmp/ut_tty");
        CHECK("termios", ok);
    }
    {
        volatile double one = 1, zero = 0, three = 3, big = 1e308;
        volatile double x;
        feclearexcept(FE_ALL_EXCEPT);
        x = one / zero;
        int ok = 1, step = 0;
        ok = fetestexcept(FE_DIVBYZERO) && !fetestexcept(FE_INVALID | FE_OVERFLOW);
        if (!ok && !step) step = 1;
        feclearexcept(FE_ALL_EXCEPT);
        x = one / three;
        ok = ok && fetestexcept(FE_ALL_EXCEPT) == FE_INEXACT;
        if (!ok && !step) step = 2;
        x = big * big;
        ok = ok && fetestexcept(FE_OVERFLOW);
        if (!ok && !step) step = 3;
        ok = ok && fegetround() == FE_TONEAREST && fesetround(FE_UPWARD) == 0;
        if (!ok && !step) step = 4;
        volatile double up = one / three;   /* volatile: not moved past fesetround */
        fesetround(FE_DOWNWARD);
        volatile double down = one / three;
        ok = ok && up > down && fegetround() == FE_DOWNWARD;
        if (!ok && !step) step = 5;
        fesetround(FE_TOWARDZERO);
        ok = ok && fegetround() == FE_TOWARDZERO;
        if (!ok && !step) step = 6;
        fesetround(FE_TONEAREST);
        fenv_t env;
        feclearexcept(FE_ALL_EXCEPT);
        ok = ok && feholdexcept(&env) == 0;
        if (!ok && !step) step = 7;
        x = one / zero;
        ok = ok && fetestexcept(FE_DIVBYZERO) && feupdateenv(&env) == 0 && fetestexcept(FE_DIVBYZERO);
        if (!ok && !step) step = 8;
        fexcept_t fx;
        fegetexceptflag(&fx, FE_ALL_EXCEPT);
        feclearexcept(FE_ALL_EXCEPT);
        ok = ok && !fetestexcept(FE_ALL_EXCEPT) && fesetexceptflag(&fx, FE_DIVBYZERO) == 0 &&
             fetestexcept(FE_ALL_EXCEPT) == FE_DIVBYZERO && feraiseexcept(FE_UNDERFLOW) == 0 &&
             fetestexcept(FE_UNDERFLOW);
        fegetenv(&env);
        fesetround(FE_UPWARD);
        ok = ok && fesetenv(FE_DFL_ENV) == 0 && fegetround() == FE_TONEAREST && !fetestexcept(FE_ALL_EXCEPT) &&
             fesetenv(&env) == 0 && fetestexcept(FE_UNDERFLOW);
        feclearexcept(FE_ALL_EXCEPT);
        (void)x;
        if (!ok) printf("utest: fenv step %d\n", step);
        CHECK("fenv", ok);
    }
    {
        const char* u = "a\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80";
        char out[64], back[64];
        size_t n, n2, ret;
        int ok = conv("UTF-16LE", "UTF-8", u, strlen(u), out, sizeof out, &n, &ret) == 0 && n == 10 &&
                 !memcmp(out, "a\0\xe9\0\xac\x20\x3d\xd8\x00\xde", 10) &&
                 conv("UTF-8", "UTF-16LE", out, n, back, sizeof back, &n2, &ret) == 0 && n2 == strlen(u) &&
                 !memcmp(back, u, n2);
        ok = ok && conv("UTF-16", "UTF-8", "A", 1, out, sizeof out, &n, &ret) == 0 && n == 4 &&
             !memcmp(out, "\xfe\xff\0A", 4) &&
             conv("UTF-8", "UTF-16", "\xff\xfe\x41\x00", 4, out, sizeof out, &n, &ret) == 0 && n == 1 && out[0] == 'A';
        ok = ok && conv("ISO-8859-1", "UTF-8", "a\xc3\xa9", 3, out, sizeof out, &n, &ret) == 0 && n == 2 &&
             !memcmp(out, "a\xe9", 2) &&
             conv("latin1", "UTF-8", "\xe2\x82\xac", 3, out, sizeof out, &n, &ret) == EILSEQ &&
             conv("ASCII//TRANSLIT", "UTF-8", "x\xe2\x82\xacy", 5, out, sizeof out, &n, &ret) == 0 && ret == 1 &&
             n == 3 && !memcmp(out, "x?y", 3) &&
             conv("ASCII//IGNORE", "UTF-8", "x\xe2\x82\xacy", 5, out, sizeof out, &n, &ret) == 0 && n == 2;
        ok = ok && conv("UTF-32BE", "ISO-8859-1", "\xe9", 1, out, sizeof out, &n, &ret) == 0 && n == 4 &&
             !memcmp(out, "\0\0\0\xe9", 4) &&
             conv("UTF-16LE", "UTF-8", "abc", 3, out, 4, &n, &ret) == E2BIG && n == 4 &&
             conv("UTF-16LE", "UTF-8", "a\xe2\x82", 3, out, sizeof out, &n, &ret) == EINVAL && n == 2 &&
             iconv_open("NOPE", "UTF-8") == (iconv_t)-1 && errno == EINVAL;
        CHECK("iconv", ok);
    }
    {
        regex_t re;
        regmatch_t m[3];
        int ok = regcomp(&re, "^([a-z]+)@([a-z]+)\\.com$", REG_EXTENDED) == 0 && re.re_nsub == 2 &&
                 regexec(&re, "user@host.com", 3, m, 0) == 0 && m[1].rm_so == 0 && m[1].rm_eo == 4 &&
                 m[2].rm_so == 5 && m[2].rm_eo == 9 && regexec(&re, "user@host.org", 0, 0, 0) == REG_NOMATCH;
        regfree(&re);
        ok = ok && regcomp(&re, "\\(ab\\)*c", 0) == 0 && regexec(&re, "xababcd", 2, m, 0) == 0 &&
             m[0].rm_so == 1 && m[0].rm_eo == 6 && m[1].rm_so == 3 && m[1].rm_eo == 5;
        regfree(&re);
        CHECK("regex_groups", ok);
        ok = re_match("a|ab|abc", REG_EXTENDED, "xabcd", 0, 1, 4) &&           /* leftmost-longest */
             re_match("HeLLo", REG_ICASE, "say hello", 0, 4, 9) &&
             re_match("\\(a*\\)b\\1", 0, "aabaa", 0, 0, 5) &&
             re_match("[[:digit:]]+", REG_EXTENDED, "ab123c", 0, 2, 5) &&
             re_match("[^a-c]", REG_EXTENDED, "abcd", 0, 3, 4) &&
             re_match("[]x]+", REG_EXTENDED, "a]x]b", 0, 1, 4) &&
             re_match("a{2,3}", REG_EXTENDED, "aaaa", 0, 0, 3) &&
             re_match("a\\{2\\}", 0, "aaaa", 0, 0, 2) &&
             re_match("^b", REG_NEWLINE, "a\nb", 0, 2, 3) && re_match("^b", 0, "a\nb", 0, -1, -1) &&
             re_match("a$", REG_NEWLINE, "xa\nb", 0, 1, 2) &&
             re_match("^a", 0, "a", REG_NOTBOL, -1, -1) &&
             re_match("\\bcat\\b", REG_EXTENDED, "concat cat", 0, 7, 10) &&
             re_match("\\<c", 0, "a cb", 0, 2, 3) &&
             re_match("(a*)*b", REG_EXTENDED, "aaab", 0, 0, 4) &&
             re_match("(a|b)*c", REG_EXTENDED, "abbac", 0, 0, 5) &&
             re_match("*a", 0, "x*a", 0, 1, 3) && re_match("a+", 0, "aa+", 0, 1, 3) &&
             re_match("a\\+", 0, "baa", 0, 1, 3) && re_match("x(y)?z", REG_EXTENDED, "xz", 0, 0, 2) &&
             re_match("", 0, "abc", 0, 0, 0) && re_match(".", REG_NEWLINE, "\n", 0, -1, -1);
        CHECK("regex_match", ok);
        char eb[64];
        ok = re_err("a[", 0) == REG_EBRACK && re_err("(a", REG_EXTENDED) == REG_EPAREN &&
             re_err("a\\)", 0) == REG_EPAREN && re_err("a{2,1}", REG_EXTENDED) == REG_BADBR &&
             re_err("\\1", 0) == REG_ESUBREG && re_err("[[:nope:]]", 0) == REG_ECTYPE &&
             re_err("a\\", 0) == REG_EESCAPE && re_err("[z-a]", 0) == REG_ERANGE &&
             regerror(REG_EBRACK, 0, eb, sizeof eb) > 1 && eb[0];
        CHECK("regex_errors", ok);
    }
    {
        const char* path = "/tmp/ut_lock";
        int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
        char buf[100];
        memset(buf, 'x', sizeof buf);
        int ok = fd >= 0 && write(fd, buf, sizeof buf) == 100 && lk(fd, F_SETLK, F_WRLCK, 0, 100) == 0 &&
                 lk(fd, F_SETLK, F_UNLCK, 40, 20) == 0;          /* split into [0,40) and [60,100) */
        int sync[2], back[2];
        pipe(sync);
        pipe(back);
        pid_t me = getpid(), c = fork();
        if (c == 0) {
            int f2 = open(path, O_RDWR);
            struct flock g;
            int r = 0;
            if (lk(f2, F_SETLK, F_WRLCK, 10, 10) == 0 || errno != EAGAIN) r |= 1;
            if (lk_test(f2, F_WRLCK, 45, 5, &g) || g.l_type != F_UNLCK) r |= 2;
            if (lk_test(f2, F_RDLCK, 30, 5, &g) || g.l_type != F_WRLCK || g.l_pid != me || g.l_start != 0 || g.l_len != 40) r |= 4;
            if (lk_test(f2, F_WRLCK, 70, 0, &g) || g.l_start != 60 || g.l_len != 40) r |= 8;
            if (lk(f2, F_SETLK, F_WRLCK, 41, 10) != 0) r |= 16;   /* the gap is free */
            write(back[1], "1", 1);
            char ch;
            read(sync[0], &ch, 1);                                 /* the parent now waits for [45,46) */
            mos_sleep_ms(100);
            lk(f2, F_SETLK, F_UNLCK, 0, 0);
            if (lk(f2, F_SETLKW, F_WRLCK, 0, 1) != 0) {            /* waits until the parent closes */
                printf("utest: lock child SETLKW errno %d\n", errno);
                r |= 32;
            }
            _exit(r);
        }
        char ch = 0;
        ok = ok && c > 0 && read(back[0], &ch, 1) == 1;
        write(sync[1], "1", 1);
        ok = ok && lk(fd, F_SETLKW, F_WRLCK, 45, 1) == 0;          /* after the child unlocks */
        int d = dup(fd);
        close(d);                                                   /* closing any descriptor drops them */
        int st = 0;
        ok = ok && waitpid(c, &st, 0) == c && WIFEXITED(st) && WEXITSTATUS(st) == 0;
        if (!ok || WEXITSTATUS(st)) printf("utest: lock child status %d\n", WEXITSTATUS(st));
        /* a deadlock: the child holds [1,2) and waits for [0,1); the parent asks for [1,2) */
        ok = ok && lk(fd, F_SETLK, F_WRLCK, 0, 1) == 0;
        c = fork();
        if (c == 0) {
            int f2 = open(path, O_RDWR);
            lk(f2, F_SETLK, F_WRLCK, 1, 1);
            write(back[1], "2", 1);
            _exit(lk(f2, F_SETLKW, F_WRLCK, 0, 1) == 0 ? 0 : 1);
        }
        ok = ok && read(back[0], &ch, 1) == 1;
        mos_sleep_ms(100);
        ok = ok && lk(fd, F_SETLKW, F_WRLCK, 1, 1) < 0 && errno == EDEADLK;
        lk(fd, F_SETLK, F_UNLCK, 0, 1);
        ok = ok && waitpid(c, &st, 0) == c && WIFEXITED(st) && WEXITSTATUS(st) == 0;
        ok = ok && lockf(fd, F_TLOCK, 0) == 0 && lockf(fd, F_TEST, 0) == 0 && lockf(fd, F_ULOCK, 0) == 0;
        close(fd);
        close(sync[0]); close(sync[1]); close(back[0]); close(back[1]);
        unlink(path);
        CHECK("fcntl_locks", ok);
    }
}

int main(int argc, char** argv) {
    printf("utest: pid %d, argc %d, argv[0] %s\n", getpid(), argc, argc ? argv[0] : "?");
    CHECK("argv", argc == 2 && !strcmp(argv[1], "hello"));
    CHECK("environ", getenv("MOS_TEST") && !strcmp(getenv("MOS_TEST"), "1"));

    /* malloc */
    {
        int ok = 1;
        void* ptrs[300];
        for (int i = 0; i < 300; i++) {
            size_t sz = (size_t)(i * 37 % 5000) + 1;
            if (i % 50 == 0) sz = 300000;
            ptrs[i] = malloc(sz);
            if (!ptrs[i]) ok = 0;
            else memset(ptrs[i], i, sz);
        }
        for (int i = 0; i < 300; i += 2) free(ptrs[i]);
        for (int i = 1; i < 300; i += 2) {
            if (((unsigned char*)ptrs[i])[0] != (unsigned char)i) ok = 0;
            free(ptrs[i]);
        }
        char* s = strdup("hello world");
        s = realloc(s, 10000);
        ok = ok && s && !strcmp(s, "hello world");
        free(s);
        CHECK("malloc", ok);
    }

    /* formatted output and parsing */
    {
        char b[128];
        snprintf(b, sizeof b, "%.3f|%5.1f|%e|%g|%g|%.3G|%#g", 3.14159, -2.25, 0.0, 9.0, 1e-5, 123456.0, 1.5);
        int x = 0;
        char word[16];
        double d = 0;
        int n = sscanf("42 abc 2.5", "%d %15s %lf", &x, word, &d);
        CHECK("printf_float", !strcmp(b, "3.142| -2.2|0.000000e+00|9|1e-05|1.23E+05|1.50000"));   /* exact: -2.25 rounds to even */
        CHECK("sscanf", n == 3 && x == 42 && !strcmp(word, "abc") && d == 2.5);
        CHECK("strtol", strtol("-0x1f", 0, 0) == -31 && strtoul("777", 0, 8) == 511);
    }

    {
        struct phdr_seen seen = {0};
        int r = dl_iterate_phdr(phdr_cb, &seen);
        CHECK("dl_iterate_phdr", r == 0 && seen.calls == 1 && seen.has_self);
    }

    {
        char t1[] = "/tmp/utXXXXXX", t2[] = "/tmp/utXXXXXX";
        int fd = mkstemp(t1);
        mktemp(t2);
        int ok = fd >= 0 && strcmp(t1, "/tmp/utXXXXXX") && t2[0] && strcmp(t1, t2);
        if (fd >= 0) close(fd);
        FILE* f = fopen(t1, "w");
        ok = ok && f && fputs("one", f) >= 0;
        f = f ? freopen(t1, "r", f) : 0;
        char buf[8] = {0};
        ok = ok && f && fgets(buf, sizeof buf, f) && !strcmp(buf, "one");
        if (f) fclose(f);
        struct stat a, b;
        ok = ok && lstat(t1, &a) == 0 && stat(t1, &b) == 0 && a.st_size == b.st_size && a.st_size == 3;
        ok = ok && pathconf("/", _PC_PATH_MAX) >= 256 && fpathconf(0, _PC_NAME_MAX) >= 14;
        unlink(t1);
        CHECK("mkstemp_freopen_pathconf", ok);
    }

    /* scanf on streams, tmpfile, fgetpos, mktime, strxfrm, sinh/cosh/tanh, errno names */
    {
        int bad = 0;
        FILE* f = tmpfile();
        if (!f) bad |= 1 << 1;
        else {
            fputs("  42 0x1f word 2.5e1 [rest]\n7", f);
            rewind(f);
            int a = 0, b = 0, n = 0;
            char w[16], r[16];
            double d = 0;
            if (fscanf(f, "%d %i %15s %lf [%15[^]]]%n", &a, &b, w, &d, r, &n) != 5) bad |= 1 << 2;
            if (a != 42 || b != 31 || strcmp(w, "word") || d != 25.0 || strcmp(r, "rest") || n != 27) bad |= 1 << 3;
            fpos_t p;
            if (fgetpos(f, &p) || p != 27) bad |= 1 << 4;
            if (fscanf(f, "%d", &a) != 1 || a != 7 || fscanf(f, "%d", &a) != EOF) bad |= 1 << 5;
            if (fsetpos(f, &p) || fgetc(f) != '\n') bad |= 1 << 6;
            fclose(f);
        }
        struct tm tm = {0};
        tm.tm_year = 124; tm.tm_mon = 13; tm.tm_mday = 1; tm.tm_hour = 25; /* 2025-02-02 01:00 */
        time_t t = mktime(&tm);
        if (t != 1738458000 || tm.tm_year != 125 || tm.tm_mon != 1 || tm.tm_mday != 2 || tm.tm_hour != 1 ||
            tm.tm_wday != 0 || tm.tm_yday != 32 || difftime(t, t - 5) != 5.0) bad |= 1 << 7;
        char x[4];
        if (strxfrm(x, "abcdef", sizeof x) != 6 || strcmp(x, "abc")) bad |= 1 << 8;
        if (fabs(sinh(1.0) - 1.1752011936) > 1e-9 || fabs(cosh(1.0) - 1.5430806348) > 1e-9 ||
            fabs(tanh(0.5) - 0.4621171573) > 1e-9) bad |= 1 << 9;
        if (strcmp(strerror(ELOOP), "Too many levels of symbolic links") || ENOBUFS == EINVAL) bad |= 1 << 10;
        if (bad) printf("utest: scanf_stream_mktime_misc bad %#x\n", bad);
        CHECK("scanf_stream_mktime_misc", bad == 0);
    }

    /* math */
    CHECK("math", fabs(sqrt(2.0) - 1.41421356) < 1e-6 && fabs(sin(M_PI / 2) - 1) < 1e-9 &&
                      fabs(pow(2, 10) - 1024) < 1e-9 && fabs(exp(1.0) - M_E) < 1e-9 && fabs(log(M_E) - 1) < 1e-9 &&
                      floor(-1.5) == -2 && ceil(1.2) == 2);

    /* qsort */
    {
        int a[200];
        for (int i = 0; i < 200; i++) a[i] = (i * 7919) % 211;
        qsort(a, 200, sizeof(int), cmp_int);
        int ok = 1;
        for (int i = 1; i < 200; i++) if (a[i - 1] > a[i]) ok = 0;
        CHECK("qsort", ok);
    }

    /* setjmp */
    {
        jmp_buf jb;
        volatile int count = 0;
        if (setjmp(jb) < 3) {
            count++;
            longjmp(jb, count);
        }
        CHECK("setjmp", count == 3);
    }

    /* kernel validates user pointers */
    {
        long r = write(1, (void*)0xFFFF800000001000ul, 16);
        CHECK("efault_kernel_ptr", r == -1 && errno == EFAULT);
        r = write(1, (void*)0x10, 16);
        CHECK("efault_null_ptr", r == -1 && errno == EFAULT);
        CHECK("ebadf", write(55, "x", 1) == -1 && errno == EBADF);
    }

    /* threads + mutex + TLS */
    {
        pthread_t th[4];
        for (long i = 0; i < 4; i++) {
            int e = pthread_create(&th[i], 0, worker, (void*)(i + 1));
            if (e) {
                printf("utest: pthread_create failed: %d (errno %d)\n", e, errno);
                return 1;
            }
        }
        int tls_ok = 1;
        for (long i = 0; i < 4; i++) {
            void* ret;
            pthread_join(th[i], &ret);
            if ((long)ret != (i + 1) * 100 + 1) tls_ok = 0;
        }
        CHECK("pthread_mutex", g_counter == 80000);
        CHECK("tls", tls_ok && t_value == 7);
    }

    /* readers-writer lock: 2 writers, 2 readers */
    {
        pthread_t t[4];
        for (long i = 0; i < 4; i++) pthread_create(&t[i], 0, rw_worker, (void*)(i & 1));
        for (int i = 0; i < 4; i++) pthread_join(t[i], 0);
        int busy = 0;
        pthread_rwlock_rdlock(&g_rw);
        busy = pthread_rwlock_trywrlock(&g_rw) == EBUSY && pthread_rwlock_tryrdlock(&g_rw) == 0;
        pthread_rwlock_unlock(&g_rw);
        pthread_rwlock_unlock(&g_rw);
        CHECK("pthread_rwlock", !g_rw_torn && g_rw_a == 4000 && g_rw_b == 4000 && busy &&
                                    pthread_rwlock_trywrlock(&g_rw) == 0 && pthread_rwlock_unlock(&g_rw) == 0);
    }

    /* condition variable ping-pong */
    {
        pthread_t t;
        pthread_create(&t, 0, ponger, 0);
        for (int i = 0; i < 100; i++) {
            pthread_mutex_lock(&g_pm);
            g_turn = 1;
            pthread_cond_broadcast(&g_pc);
            while (g_turn != 0) pthread_cond_wait(&g_pc, &g_pm);
            pthread_mutex_unlock(&g_pm);
        }
        pthread_join(t, 0);
        CHECK("pthread_cond", g_rounds == 100);
    }

    /* sleep */
    {
        long t0 = mos_uptime_ms();
        mos_sleep_ms(50);
        long dt = mos_uptime_ms() - t0;
        CHECK("sleep", dt >= 50 && dt < 500);
    }

    /* system information */
    {
        mos_sysinfo si;
        mos_utsname u;
        CHECK("sysinfo", mos_get_sysinfo(&si) == 0 && si.cpus >= 1 && si.free_mem > 0 && si.total_mem >= si.free_mem);
        CHECK("uname", mos_uname(&u) == 0 && !strcmp(u.sysname, "MOS"));
        printf("utest: %u CPU(s), %lu MiB free, vendor %s\n", si.cpus, (unsigned long)(si.free_mem >> 20), si.cpu_vendor);
    }

    /* fnmatch and glob */
    {
        CHECK("fnmatch", !fnmatch("*.c", "a.c", 0) && fnmatch("*.c", "a.h", 0) &&
                         !fnmatch("a?c", "abc", 0) && !fnmatch("[a-c]x", "bx", 0) &&
                         fnmatch("[!a-c]x", "bx", 0) && !fnmatch("\\*", "*", 0) &&
                         fnmatch("\\*", "x", 0) && fnmatch("*", ".hidden", FNM_PERIOD) &&
                         !fnmatch(".*", ".hidden", FNM_PERIOD) && fnmatch("a*b", "a/b", FNM_PATHNAME) &&
                         !fnmatch("a*b", "a/b", 0) && !fnmatch("[]]", "]", 0) &&
                         !fnmatch("A*", "abc", FNM_CASEFOLD) && !fnmatch("[", "[", 0));
        mkdir("/tmp/gt", 0755);
        mkdir("/tmp/gt/d1", 0755);
        mkdir("/tmp/gt/d2", 0755);
        const char* files[] = {"/tmp/gt/b.c", "/tmp/gt/a.c", "/tmp/gt/c.h", "/tmp/gt/.h.c",
                               "/tmp/gt/d1/x.c", "/tmp/gt/d2/y.c", "/tmp/gt/d2/z.h"};
        for (int i = 0; i < 7; i++) close(open(files[i], O_WRONLY | O_CREAT, 0644));
        glob_t g;
        int r = glob("/tmp/gt/*.c", 0, 0, &g);
        CHECK("glob", r == 0 && g.gl_pathc == 2 && !strcmp(g.gl_pathv[0], "/tmp/gt/a.c") &&
                      !strcmp(g.gl_pathv[1], "/tmp/gt/b.c") && !g.gl_pathv[2]);
        globfree(&g);
        r = glob("/tmp/gt/d*/*.c", GLOB_MARK, 0, &g);
        int ok = r == 0 && g.gl_pathc == 2 && !strcmp(g.gl_pathv[0], "/tmp/gt/d1/x.c") &&
                 !strcmp(g.gl_pathv[1], "/tmp/gt/d2/y.c");
        globfree(&g);
        r = glob("/tmp/gt/d?", GLOB_MARK, 0, &g);
        ok = ok && r == 0 && g.gl_pathc == 2 && !strcmp(g.gl_pathv[1], "/tmp/gt/d2/");
        globfree(&g);
        r = glob("/tmp/gt/*.x", 0, 0, &g);
        ok = ok && r == GLOB_NOMATCH;
        r = glob("/tmp/gt/*.x", GLOB_NOCHECK, 0, &g);
        ok = ok && r == 0 && g.gl_pathc == 1 && !strcmp(g.gl_pathv[0], "/tmp/gt/*.x");
        globfree(&g);
        g.gl_offs = 1;
        r = glob("/tmp/gt/*.h", GLOB_DOOFFS, 0, &g);
        r |= glob("/tmp/gt/.*", GLOB_DOOFFS | GLOB_APPEND, 0, &g);
        ok = ok && r == 0 && g.gl_pathc == 2 && !g.gl_pathv[0] && !strcmp(g.gl_pathv[1], "/tmp/gt/c.h") &&
             !strcmp(g.gl_pathv[2], "/tmp/gt/.h.c") && !g.gl_pathv[3];
        globfree(&g);
        CHECK("glob_dirs", ok);
    }

    /* wide characters: UTF-8 both ways, classification, wide formatting, the locale */
    {
        const char* u = "a\xc3\xa9\xe2\x82\xac\xf0\x9f\x98\x80";   /* a e-acute euro-sign emoji */
        wchar_t w[8];
        size_t n = mbstowcs(w, u, 8);
        int ok = n == 4 && w[0] == L'a' && w[1] == 0xE9 && w[2] == 0x20AC && w[3] == 0x1F600 && !w[4];
        char back[16];
        ok = ok && wcstombs(back, w, sizeof back) == 10 && !strcmp(back, u);
        mbstate_t st;
        memset(&st, 0, sizeof st);
        wchar_t wc = 0;   /* a character fed one byte at a time */
        ok = ok && mbrtowc(&wc, "\xe2", 1, &st) == (size_t)-2 && mbrtowc(&wc, "\x82", 1, &st) == (size_t)-2 &&
             mbrtowc(&wc, "\xac", 1, &st) == 1 && wc == 0x20AC && mbsinit(&st);
        ok = ok && mbtowc(&wc, "\xc0\x80", 2) == -1 && mbtowc(&wc, "\xed\xa0\x80", 3) == -1;   /* overlong, surrogate */
        ok = ok && mblen("\xf0\x9f\x98\x80", 4) == 4 && wctomb(back, 0x10FFFF) == 4 && MB_CUR_MAX == 4;
        CHECK("utf8", ok);
        ok = towupper(0xE9) == 0xC9 && towlower(0x416) == 0x436 && towupper(0x3C9) == 0x3A9 && towupper(L'q') == L'Q' &&
             iswalpha(0xE9) && iswupper(0xC9) && !iswalpha(0x20AC) && iswpunct(0x20AC) && iswspace(0x3000) &&
             iswdigit(L'7') && !iswdigit(0x0661) && wcwidth(0x4E2D) == 2 && wcwidth(0x301) == 0 && wcwidth(L'x') == 1 &&
             iswctype(0x436, wctype("lower")) && towctrans(L'a', wctrans("toupper")) == L'A';
        CHECK("wctype", ok);
        wchar_t buf[64];
        int r = swprintf(buf, 64, L"%d|%5ls|%-3lc|%s|%.2f|%x", -42, L"\u00e9t\u00e9", (wint_t)0x20AC, "na\xc3\xafve", 3.14159, 255);
        ok = r > 0 && !wcscmp(buf, L"-42|  \u00e9t\u00e9|\u20ac  |na\u00efve|3.14|ff");
        ok = ok && swprintf(buf, 4, L"%s", "toolong") == -1;
        wchar_t* end;
        ok = ok && wcstol(L"  123xyz", &end, 10) == 123 && !wcscmp(end, L"xyz") && wcstod(L"2.5e1", 0) == 25.0;
        ok = ok && wcslen(L"\u00e9t\u00e9") == 3 && wcschr(L"abc", L'c') && !wcscmp(wcsstr(L"hello", L"ll"), L"llo") &&
             wcscasecmp(L"\u00c9T\u00c9", L"\u00e9t\u00e9") == 0 && wcsncmp(L"abc", L"abd", 2) == 0;
        CHECK("wchar_strings", ok);
        ok = setlocale(LC_ALL, "C") && !strcmp(setlocale(LC_ALL, 0), "C") && setlocale(LC_CTYPE, "C.UTF-8") &&
             !strcmp(setlocale(LC_CTYPE, 0), "C.UTF-8") && setlocale(LC_ALL, "en_US.UTF-8") && !setlocale(LC_ALL, "de_DE") &&
             !strcmp(localeconv()->decimal_point, ".") && !strcmp(nl_langinfo(CODESET), "UTF-8") && setlocale(LC_ALL, "");
        CHECK("locale", ok);
    }

    libc_extras();

    printf("UTEST-DONE fail=%d\n", g_fail);
    return g_fail ? 1 : 0;
}
