/* Multi-call system utilities (argv[0] selects): ps kill free meminfo cpuinfo uname poweroff reboot env dmesg
   stty swapon swapoff mkswap */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <mos/mos.h>
#include <pwd.h>
#include <grp.h>
#include <time.h>

static int ps(int jobs) {
    mos_procinfo p[128];
    int n = mos_proc_list(p, 128);
    if (n < 0) { perror("ps"); return 1; }
    static const char* const states[] = {"running", "zombie", "stopped"};
    printf("  PID  PPID %sTHR STATE    CPU(ms) NAME\n", jobs ? " PGID   SID " : "");
    for (int i = 0; i < n; i++) {
        printf("%5d %5d ", p[i].pid, p[i].ppid);
        if (jobs) printf("%5d %5d ", getpgid(p[i].pid), getsid(p[i].pid));
        printf("%3u %-7s %8lu %s\n", p[i].threads, p[i].state < 3 ? states[p[i].state] : "?",
               (unsigned long)p[i].cpu_ticks, p[i].name);
    }
    return 0;
}

static int parse_signal(const char* s) {
    if (*s >= '0' && *s <= '9') return atoi(s);
    if (!strncmp(s, "SIG", 3)) s += 3;
    for (int i = 1; i < NSIG; i++)
        if (!strcmp(strsignal_name(i) + 3, s)) return i;
    return -1;
}

static int kill_cmd(int argc, char** argv) {
    int r = 0, sig = SIGTERM;
    if (argc > 1 && !strcmp(argv[1], "-l")) {
        for (int i = 1; i < NSIG; i++) printf("%2d %s\n", i, strsignal_name(i));
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        if (i == 1 && !strcmp(argv[i], "--")) continue;
        if (i == 1 && argv[i][0] == '-') { /* later: -PGID names a process group */
            sig = parse_signal(argv[i] + 1);
            if (sig < 0) { fprintf(stderr, "kill: unknown signal %s\n", argv[i]); return 1; }
            continue;
        }
        if (kill(atoi(argv[i]), sig)) { perror(argv[i]); r = 1; }
    }
    return r;
}

static int free_cmd(int verbose) {
    mos_sysinfo s;
    if (mos_get_sysinfo(&s)) { perror("sysinfo"); return 1; }
    unsigned long total = s.total_mem >> 10, freek = s.free_mem >> 10;
    mos_swapinfo sw;
    int has_swap = mos_swapctl(MOS_SWAP_INFO, 0, &sw) == 0;
    unsigned long st = has_swap ? (unsigned long)sw.total_pages * 4 : 0;
    unsigned long su = has_swap ? (unsigned long)sw.used_pages * 4 : 0;
    if (!verbose) {
        printf("            total       used       free\n");
        printf("Mem: %12lu %10lu %10lu  KiB\n", total, total - freek, freek);
        printf("Swap:%12lu %10lu %10lu  KiB\n", st, su, st - su);
        return 0;
    }
    printf("MemTotal:     %10lu KiB\n", total);
    printf("MemFree:      %10lu KiB\n", freek);
    printf("MemUsed:      %10lu KiB\n", total - freek);
    printf("KernelHeap:   %10lu KiB\n", (unsigned long)(s.kernel_heap >> 10));
    printf("SwapTotal:    %10lu KiB\n", st);
    printf("SwapFree:     %10lu KiB\n", st - su);
    printf("Processes:    %10u\n", s.procs);
    printf("Uptime:       %10lu s\n", (unsigned long)(s.uptime_ms / 1000));
    return 0;
}

/* A swap file's name for the kernel: an absolute path. Device names (hd0p3, /dev/hd0p3)
 * stay as they are. */
static const char* swap_name(const char* arg, char* buf, size_t n) {
    struct stat st;
    if (arg[0] == '/' || strncmp(arg, "dev/", 4) == 0 || stat(arg, &st) || !S_ISREG(st.st_mode)) return arg;
    if (!getcwd(buf, n)) return arg;
    size_t l = strlen(buf);
    snprintf(buf + l, n - l, "%s%s", l && buf[l - 1] == '/' ? "" : "/", arg);
    return buf;
}

/* mkswap on a regular file: write the header page (the file keeps its size; it must have
 * no holes, so make it with dd, not truncate). */
static long mkswap_file(const char* path) {
    char page[4096];
    memset(page, 0, sizeof page);
    memcpy(page, MOS_SWAP_MAGIC, 8);
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    struct stat st;
    long r = fstat(fd, &st) == 0 && st.st_size >= 2 * 4096 ? 0 : (errno = EINVAL, -1);
    if (!r && write(fd, page, sizeof page) != (ssize_t)sizeof page) r = -1;
    if (close(fd) && !r) r = -1;
    return r;
}

/* swapon [-p PRIO] [-a | DEVICE | FILE]: no argument lists the swap areas; -a turns on every
 * partition of swap type. swapoff [-a | DEVICE | FILE]. mkswap DEVICE | FILE. */
static int swap_cmd(const char* n, int argc, char** argv) {
    long prio = -1;
    int i = 1;
    if (!strcmp(n, "swapon") && i + 1 < argc && !strcmp(argv[i], "-p")) {
        char* end;
        prio = strtol(argv[i + 1], &end, 10);
        if (*end || prio < 0 || prio > 32767) {
            fprintf(stderr, "swapon: bad priority %s\n", argv[i + 1]);
            return 2;
        }
        i += 2;
    }
    char buf[256];
    const char* dev = i < argc ? argv[i] : "";
    int all = !strcmp(dev, "-a");
    if (all) dev = "";
    else if (*dev) dev = swap_name(dev, buf, sizeof buf);
    long r;
    if (!strcmp(n, "mkswap")) {
        struct stat st;
        if (argc != 2) {
            fprintf(stderr, "usage: mkswap DEVICE | FILE\n");
            return 2;
        }
        r = stat(dev, &st) == 0 && S_ISREG(st.st_mode) ? mkswap_file(dev) : mos_swapctl(MOS_SWAP_MKSWAP, dev, 0);
    } else if (!strcmp(n, "swapoff")) {
        r = mos_swapctl(MOS_SWAP_OFF, dev, 0);
    } else if (i >= argc) {
        mos_swaparea a;
        if (mos_swapctl(MOS_SWAP_LIST, 0, &a)) {
            printf("no swap space\n");
            return 0;
        }
        mos_swapinfo sw;
        printf("Name                 Type  Prio  Size(KiB)  Used(KiB)    Out     In\n");
        for (long k = 0; mos_swapctl(MOS_SWAP_LIST, (void*)k, &a) == 0; k++)
            printf("%-20s %-5s %4d %10lu %10lu %6lu %6lu%s\n", a.name, a.type == MOS_SWAP_FILE ? "file" : "part",
                   (int)a.prio, (unsigned long)a.total_pages * 4, (unsigned long)a.used_pages * 4,
                   (unsigned long)a.pageouts, (unsigned long)a.pageins, a.draining ? " (going off)" : "");
        if (mos_swapctl(MOS_SWAP_INFO, 0, &sw) == 0)
            printf("written ahead of need by kpaged: %lu\n", (unsigned long)sw.bg_pageouts);
        return 0;
    } else {
        void* flags = prio >= 0 ? (void*)(long)(MOS_SWAP_PREFER | prio) : 0;
        if (all) {
            while (mos_swapctl(MOS_SWAP_ON, "", flags) == 0) {
            }
            if (errno == ENODEV) return 0; /* every partition of swap type is on (or none) */
            r = -1;
        } else {
            r = mos_swapctl(MOS_SWAP_ON, dev, flags);
        }
    }
    if (r < 0) {
        if (all && errno == EINVAL && !strcmp(n, "swapoff")) return 0; /* nothing was on */
        fprintf(stderr, "%s: %s: %s\n", n, *dev ? dev : "swap", strerror(errno));
        return 1;
    }
    return 0;
}

static int cpuinfo(void) {
    mos_sysinfo s;
    if (mos_get_sysinfo(&s)) { perror("sysinfo"); return 1; }
    printf("CPUs:    %u\nVendor:  %s\nModel:   %s\n", s.cpus, s.cpu_vendor, s.cpu_brand[0] ? s.cpu_brand : "(unknown)");
    return 0;
}

static int uname_cmd(int argc, char** argv) {
    mos_utsname u;
    mos_uname(&u);
    // -a (all), -s (system), -r (release), -v (version), -m (machine), as on Unix
    const char* fields[] = {u.sysname, u.release, u.version, u.machine};
    const char* flags = "srvm";
    unsigned want = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] != '-') { fprintf(stderr, "usage: uname [-asrvm]\n"); return 1; }
        for (const char* c = argv[i] + 1; *c; c++) {
            const char* f = strchr(flags, *c);
            if (*c == 'a') want = 15;
            else if (f) want |= 1u << (f - flags);
            else { fprintf(stderr, "uname: unknown option -%c\n", *c); return 1; }
        }
    }
    if (!want) want = 1;
    int first = 1;
    for (int i = 0; i < 4; i++)
        if (want & (1u << i)) { printf(first ? "%s" : " %s", fields[i]); first = 0; }
    putchar('\n');
    return 0;
}

static int dmesg(void) { /* the kernel log ring: boot messages and later events */
    static char buf[4096];
    unsigned long pos = 0;
    long n;
    while ((n = mos_klog(pos, buf, sizeof buf, &pos)) > 0) fwrite(buf, 1, (size_t)n, stdout);
    if (n < 0) { perror("dmesg"); return 1; }
    return 0;
}

/* stty: the terminal on standard input; size, rows N, cols N, raw, -raw (cooked, sane) */
static int stty(int argc, char** argv) {
    struct winsize w;
    if (!isatty(0) || ioctl(0, TIOCGWINSZ, &w) < 0) {
        fputs("stty: standard input is not a terminal\n", stderr);
        return 1;
    }
    if (argc == 1) {
        printf("rows %u; columns %u; %s\n", w.ws_row, w.ws_col, mos_ioctl(0, MOS_TTY_GET_RAW, 0) > 0 ? "raw" : "cooked");
        return 0;
    }
    int set = 0;
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        if (!strcmp(a, "size")) {
            printf("%u %u\n", w.ws_row, w.ws_col);
        } else if ((!strcmp(a, "rows") || !strcmp(a, "cols") || !strcmp(a, "columns")) && i + 1 < argc) {
            char* end;
            long v = strtol(argv[++i], &end, 10);
            if (*end || v < 0 || v > 0x7fff) {
                fprintf(stderr, "stty: invalid number '%s'\n", argv[i]);
                return 1;
            }
            if (a[0] == 'r') w.ws_row = (unsigned short)v;
            else w.ws_col = (unsigned short)v;
            set = 1;
        } else if (!strcmp(a, "raw") || !strcmp(a, "-raw") || !strcmp(a, "cooked") || !strcmp(a, "sane")) {
            mos_ioctl(0, MOS_TTY_SET_RAW, !strcmp(a, "raw"));
        } else {
            fprintf(stderr, "stty: invalid argument '%s'\n", a);
            return 1;
        }
    }
    if (set && ioctl(0, TIOCSWINSZ, &w) < 0) {
        perror("stty");
        return 1;
    }
    return 0;
}

// A list of capability names ("chown,kill", "all" or "none") as a mask; ~0 on error.
static uint64_t cap_list(const char* s) {
    if (!strcmp(s, "all")) return MOS_CAP_ALL;
    if (!strcmp(s, "none")) return 0;
    uint64_t m = 0;
    char buf[256];
    strncpy(buf, s, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (char* t = strtok(buf, ","); t; t = strtok(0, ",")) {
        int c = mos_cap_from_name(t);
        if (c < 0) {
            fprintf(stderr, "caps: unknown capability '%s'\n", t);
            return ~0ull;
        }
        m |= MOS_CAP_BIT(c);
    }
    return m;
}

static void cap_print(const char* label, uint64_t m) {
    printf("%-12s", label);
    if (m == MOS_CAP_ALL) {
        printf("all\n");
        return;
    }
    if (!m) printf("none");
    for (int c = 0, first = 1; c <= MOS_CAP_LAST; c++)
        if ((m >> c) & 1) printf("%s%s", first ? "" : ",", mos_cap_name(c)), first = 0;
    printf("\n");
}

// caps [-p PID] | caps [-d CAPS] [-u USER [-k CAPS]] COMMAND [ARG...]
static int caps_cmd(int argc, char** argv) {
    int pid = 0, i = 1;
    uint64_t drop = 0, keep = 0;
    const char* user = 0;
    for (; i < argc && argv[i][0] == '-'; i++) {
        const char* o = argv[i];
        if (i + 1 >= argc) goto usage;
        if (!strcmp(o, "-p")) pid = atoi(argv[++i]);
        else if (!strcmp(o, "-d")) { if ((drop = cap_list(argv[++i])) == ~0ull) return 2; }
        else if (!strcmp(o, "-k")) { if ((keep = cap_list(argv[++i])) == ~0ull) return 2; }
        else if (!strcmp(o, "-u")) user = argv[++i];
        else goto usage;
    }
    mos_caps c;
    if (i == argc) {
        if (drop || user || keep) goto usage;
        if (mos_cap_get(pid, &c) < 0) { perror("caps"); return 1; }
        cap_print("effective", c.effective);
        cap_print("permitted", c.permitted);
        cap_print("inheritable", c.inheritable);
        cap_print("bounding", c.bounding);
        return 0;
    }
    if (pid) goto usage;
    if (mos_cap_get(0, &c) < 0) { perror("caps"); return 1; }
    if (drop) {
        if (mos_cap_bound_drop(drop) < 0) { perror("caps: bounding set"); return 1; }
        c.effective &= ~drop, c.permitted &= ~drop, c.inheritable &= ~drop;
        if (mos_cap_set(&c) < 0) { perror("caps"); return 1; }
    }
    if (user) {
        struct passwd* pw = getpwnam(user);
        if (!pw) { fprintf(stderr, "caps: no user '%s'\n", user); return 1; }
        keep &= c.permitted & ~drop;
        c.inheritable = keep;
        if (mos_cap_set(&c) < 0 || mos_cap_keep(1) < 0) { perror("caps"); return 1; }
        if (initgroups(pw->pw_name, pw->pw_gid) < 0 || setgid(pw->pw_gid) < 0 || setuid(pw->pw_uid) < 0) {
            perror("caps: switching user");
            return 1;
        }
    }
    execvp(argv[i], argv + i);
    fprintf(stderr, "caps: %s: %s\n", argv[i], strerror(errno));
    return 127;
usage:
    fprintf(stderr, "usage: caps [-p PID] | caps [-d CAPS] [-u USER [-k CAPS]] COMMAND [ARG...]\n");
    return 2;
}

static const char* user_name(uint32_t uid, char* buf) {
    struct passwd* pw = getpwuid(uid);
    if (pw) return pw->pw_name;
    sprintf(buf, "%u", uid);
    return buf;
}

static int user_id(const char* s, uint32_t* uid) {
    struct passwd* pw = getpwnam(s);
    if (pw) {
        *uid = pw->pw_uid;
        return 0;
    }
    char* end;
    unsigned long v = strtoul(s, &end, 10);
    if (!*s || *end) {
        fprintf(stderr, "no user '%s'\n", s);
        return -1;
    }
    *uid = (uint32_t)v;
    return 0;
}

static void quota_row(const mos_quota* q) {
    char name[16], sl[24], il[24];
    sprintf(sl, "%llu", (unsigned long long)q->space_limit);
    sprintf(il, "%llu", (unsigned long long)q->inode_limit);
    printf("%-10s %10llu %10s %8llu %8s\n", user_name(q->uid, name), (unsigned long long)q->space,
           q->space_limit ? sl : "none", (unsigned long long)q->inodes, q->inode_limit ? il : "none");
}

// quota [-a] [-u USER] [PATH]
static int quota_cmd(int argc, char** argv) {
    int all = 0, i = 1;
    uint32_t uid = geteuid();
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-a")) all = 1;
        else if (!strcmp(argv[i], "-u") && i + 1 < argc) { if (user_id(argv[++i], &uid)) return 1; }
        else goto usage;
    }
    if (i + 1 < argc) goto usage;
    const char* path = i < argc ? argv[i] : "/";
    printf("%-10s %10s %10s %8s %8s\n", "user", "KiB", "limit", "files", "limit");
    if (all) {
        static mos_quota list[MOS_QUOTA_MAX];
        int n = mos_quotactl(MOS_QUOTA_LIST, path, list, MOS_QUOTA_MAX);
        if (n < 0) { perror("quota"); return 1; }
        for (int k = 0; k < n; k++) quota_row(&list[k]);
        return 0;
    }
    mos_quota q = {0};
    q.uid = uid;
    if (mos_quotactl(MOS_QUOTA_GET, path, &q, 0) < 0) { perror("quota"); return 1; }
    quota_row(&q);
    return 0;
usage:
    fprintf(stderr, "usage: quota [-a] [-u USER] [PATH]\n");
    return 2;
}

// setquota USER KIB FILES [PATH]
static int setquota_cmd(int argc, char** argv) {
    if (argc < 4 || argc > 5) {
        fprintf(stderr, "usage: setquota USER KIB FILES [PATH]\n");
        return 2;
    }
    mos_quota q = {0};
    if (user_id(argv[1], &q.uid)) return 1;
    q.space_limit = strtoull(argv[2], 0, 10);
    q.inode_limit = strtoull(argv[3], 0, 10);
    if (mos_quotactl(MOS_QUOTA_SET, argc == 5 ? argv[4] : "/", &q, 0) < 0) { perror("setquota"); return 1; }
    return 0;
}

static int brightness_cmd(int argc, char** argv) {
    int r = mos_display_brightness(argc > 1 ? atoi(argv[1]) : -1);
    if (r < 0) { perror("brightness"); return 1; }
    printf("%d%%\n", r);
    return 0;
}

// date [-u] [+FORMAT] | date -s @SECONDS | date -s "YYYY-MM-DD HH:MM[:SS]" (local time)
static int date_cmd(int argc, char** argv) {
    int utc = 0;
    const char* fmt = "%a %b %d %H:%M:%S %Z %Y";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-u")) utc = 1;
        else if (argv[i][0] == '+') fmt = argv[i] + 1;
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) {
            const char* v = argv[++i];
            struct timespec ts = { 0, 0 };
            if (v[0] == '@') ts.tv_sec = (time_t)strtoll(v + 1, 0, 10);
            else {
                struct tm tm;
                memset(&tm, 0, sizeof tm);
                int n = sscanf(v, "%d-%d-%d %d:%d:%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday,
                               &tm.tm_hour, &tm.tm_min, &tm.tm_sec);
                if (n < 5) { fprintf(stderr, "date: use @SECONDS or \"YYYY-MM-DD HH:MM[:SS]\"\n"); return 1; }
                tm.tm_year -= 1900;
                tm.tm_mon -= 1;
                tm.tm_isdst = -1;
                ts.tv_sec = utc ? timegm(&tm) : mktime(&tm);
            }
            if (clock_settime(CLOCK_REALTIME, &ts) < 0) { perror("date"); return 1; }
        } else { fprintf(stderr, "usage: date [-u] [+FORMAT] [-s @SECONDS | -s \"YYYY-MM-DD HH:MM[:SS]\"]\n"); return 1; }
    }
    time_t t = time(0);
    struct tm tm;
    char buf[128];
    if (utc) gmtime_r(&t, &tm); else localtime_r(&t, &tm);
    strftime(buf, sizeof buf, utc && !strcmp(fmt, "%a %b %d %H:%M:%S %Z %Y") ? "%a %b %d %H:%M:%S UTC %Y" : fmt, &tm);
    puts(buf);
    return 0;
}

int main(int argc, char** argv) {
    const char* n = strrchr(argv[0], '/');
    n = n ? n + 1 : argv[0];
    if (!strcmp(n, "sysutils") && argc > 1) { argv++; argc--; n = argv[0]; }
    if (!strcmp(n, "ps")) return ps(argc > 1 && !strcmp(argv[1], "-j"));
    if (!strcmp(n, "kill")) return kill_cmd(argc, argv);
    if (!strcmp(n, "free")) return free_cmd(0);
    if (!strcmp(n, "meminfo")) return free_cmd(1);
    if (!strcmp(n, "cpuinfo")) return cpuinfo();
    if (!strcmp(n, "swapon") || !strcmp(n, "swapoff") || !strcmp(n, "mkswap")) return swap_cmd(n, argc, argv);
    if (!strcmp(n, "uname")) return uname_cmd(argc, argv);
    if (!strcmp(n, "caps")) return caps_cmd(argc, argv);
    if (!strcmp(n, "quota")) return quota_cmd(argc, argv);
    if (!strcmp(n, "setquota")) return setquota_cmd(argc, argv);
    if (!strcmp(n, "brightness")) return brightness_cmd(argc, argv);
    if (!strcmp(n, "date")) return date_cmd(argc, argv);
    if (!strcmp(n, "dmesg")) return dmesg();
    if (!strcmp(n, "stty")) return stty(argc, argv);
    if (!strcmp(n, "env")) { for (char** e = environ; *e; e++) puts(*e); return 0; }
    if (!strcmp(n, "poweroff")) { fflush(stdout); return mos_poweroff(argc > 1 ? atoi(argv[1]) : 0); }
    if (!strcmp(n, "reboot")) {
        fflush(stdout);
        mos_reboot();
        perror("reboot");
        return 1;
    }
    fprintf(stderr, "sysutils: unknown tool '%s'\n", n);
    return 2;
}
