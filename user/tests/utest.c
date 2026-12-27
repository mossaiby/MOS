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

static int g_fail;

/* dl_iterate_phdr: one object whose PT_LOAD segments hold this function, with PT_GNU_EH_FRAME */
struct phdr_seen { int calls, has_eh, has_self; };
static int phdr_cb(struct dl_phdr_info* info, size_t size, void* data) {
    struct phdr_seen* s = data;
    uintptr_t self = (uintptr_t)&phdr_cb;
    s->calls++;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const Elf64_Phdr* p = &info->dlpi_phdr[i];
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
        CHECK("printf_float", !strcmp(b, "3.142| -2.3|0.000000e+00|9|1e-05|1.23E+05|1.50000") ||
                                  !strcmp(b, "3.142| -2.2|0.000000e+00|9|1e-05|1.23E+05|1.50000"));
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

    printf("UTEST-DONE fail=%d\n", g_fail);
    return g_fail ? 1 : 0;
}
