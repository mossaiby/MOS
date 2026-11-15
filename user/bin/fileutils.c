/* Multi-call file utilities. Installed under each name below (argv[0] selects the tool):
 *   cat cp mv rm mkdir rmdir touch echo wc head grep hexdump sleep */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <sys/stat.h>

static const char* g_prog;

static int err(const char* what) {
    fprintf(stderr, "%s: %s: %s\n", g_prog, what, strerror(errno));
    return 1;
}

static int copy_fd(int in, int out) {
    char buf[8192];
    ssize_t n;
    while ((n = read(in, buf, sizeof buf)) > 0)
        if (write(out, buf, (size_t)n) != n) return -1;
    return n < 0 ? -1 : 0;
}

static int cat(int argc, char** argv) {
    if (argc < 2) return copy_fd(0, 1) ? 1 : 0;
    int r = 0;
    for (int i = 1; i < argc; i++) {
        int fd = open(argv[i], O_RDONLY);
        if (fd < 0) { r |= err(argv[i]); continue; }
        if (copy_fd(fd, 1)) r |= err(argv[i]);
        close(fd);
    }
    return r;
}

static int is_dir(const char* p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static const char* base(const char* p) {
    const char* s = strrchr(p, '/');
    return s ? s + 1 : p;
}

static int copy_file(const char* src, const char* dst) {
    int in = open(src, O_RDONLY);
    if (in < 0) return err(src);
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) { close(in); return err(dst); }
    int r = copy_fd(in, out) ? err(dst) : 0;
    close(in);
    close(out);
    return r;
}

static int cp_mv(int argc, char** argv, int move) {
    if (argc < 3) { fprintf(stderr, "usage: %s SRC... DEST\n", g_prog); return 2; }
    const char* dest = argv[argc - 1];
    int dest_dir = is_dir(dest);
    if (argc > 3 && !dest_dir) { fprintf(stderr, "%s: %s is not a directory\n", g_prog, dest); return 1; }
    int r = 0;
    for (int i = 1; i < argc - 1; i++) {
        char target[512];
        if (dest_dir) snprintf(target, sizeof target, "%s/%s", dest, base(argv[i]));
        else snprintf(target, sizeof target, "%s", dest);
        if (move) {
            if (rename(argv[i], target)) r |= err(argv[i]);
        } else {
            if (is_dir(argv[i])) { fprintf(stderr, "cp: %s is a directory\n", argv[i]); r = 1; continue; }
            r |= copy_file(argv[i], target);
        }
    }
    return r;
}

static int rm_tree(const char* p) {
    if (!is_dir(p)) return unlink(p) ? err(p) : 0;
    DIR* d = opendir(p);
    if (!d) return err(p);
    struct dirent* e;
    char child[512];
    int r = 0;
    while ((e = readdir(d))) {
        snprintf(child, sizeof child, "%s/%s", p, e->d_name);
        r |= rm_tree(child);
    }
    closedir(d);
    return r | (rmdir(p) ? err(p) : 0);
}

static int rm(int argc, char** argv) {
    int recursive = 0, force = 0, i = 1, r = 0;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (strchr(argv[i], 'r') || strchr(argv[i], 'R')) recursive = 1;
        if (strchr(argv[i], 'f')) force = 1;
    }
    for (; i < argc; i++) {
        if (recursive) r |= rm_tree(argv[i]);
        else if (unlink(argv[i]) && !(force && errno == ENOENT)) r |= err(argv[i]);
    }
    return r;
}

static int mkdir_cmd(int argc, char** argv) {
    int parents = 0, i = 1, r = 0;
    if (i < argc && !strcmp(argv[i], "-p")) { parents = 1; i++; }
    for (; i < argc; i++) {
        if (parents) {
            char buf[512];
            snprintf(buf, sizeof buf, "%s", argv[i]);
            for (char* p = buf + 1;; p++) {
                if (*p == '/' || !*p) {
                    char c = *p;
                    *p = 0;
                    if (!is_dir(buf) && mkdir(buf, 0755)) { r |= err(buf); break; }
                    *p = c;
                    if (!c) break;
                }
            }
        } else if (mkdir(argv[i], 0755)) {
            r |= err(argv[i]);
        }
    }
    return r;
}

static int rmdir_cmd(int argc, char** argv) {
    int r = 0;
    for (int i = 1; i < argc; i++)
        if (rmdir(argv[i])) r |= err(argv[i]);
    return r;
}

static int touch(int argc, char** argv) {
    int r = 0;
    for (int i = 1; i < argc; i++) {
        int fd = open(argv[i], O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd < 0) r |= err(argv[i]);
        else {
            write(fd, "", 0);
            close(fd);
        }
    }
    return r;
}

static int echo(int argc, char** argv) {
    int i = 1, nl = 1;
    if (i < argc && !strcmp(argv[i], "-n")) { nl = 0; i++; }
    for (; i < argc; i++) {
        fputs(argv[i], stdout);
        if (i < argc - 1) putchar(' ');
    }
    if (nl) putchar('\n');
    return 0;
}

static FILE* open_or_stdin(const char* p) { return p ? fopen(p, "r") : stdin; }

static int wc(int argc, char** argv) {
    FILE* f = open_or_stdin(argc > 1 ? argv[1] : 0);
    if (!f) return err(argv[1]);
    long lines = 0, words = 0, bytes = 0;
    int c, inword = 0;
    while ((c = fgetc(f)) != EOF) {
        bytes++;
        if (c == '\n') lines++;
        if (c == ' ' || c == '\n' || c == '\t') inword = 0;
        else if (!inword) { inword = 1; words++; }
    }
    printf("%ld %ld %ld%s%s\n", lines, words, bytes, argc > 1 ? " " : "", argc > 1 ? argv[1] : "");
    return 0;
}

static int head(int argc, char** argv) {
    int n = 10, i = 1;
    if (i + 1 < argc && !strcmp(argv[i], "-n")) { n = atoi(argv[i + 1]); i += 2; }
    FILE* f = open_or_stdin(i < argc ? argv[i] : 0);
    if (!f) return err(argv[i]);
    char line[1024];
    while (n-- > 0 && fgets(line, sizeof line, f)) fputs(line, stdout);
    return 0;
}

static int grep(int argc, char** argv) {
    int invert = 0, count_only = 0, i = 1, matches = 0;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (strchr(argv[i], 'v')) invert = 1;
        if (strchr(argv[i], 'c')) count_only = 1;
    }
    if (i >= argc) { fputs("usage: grep [-v] [-c] PATTERN [FILE]\n", stderr); return 2; }
    const char* pat = argv[i++];
    FILE* f = open_or_stdin(i < argc ? argv[i] : 0);
    if (!f) return err(argv[i]);
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        int m = strstr(line, pat) != 0;
        if (m != invert) {
            matches++;
            if (!count_only) fputs(line, stdout);
        }
    }
    if (count_only) printf("%d\n", matches);
    return matches ? 0 : 1;
}

static int hexdump(int argc, char** argv) {
    FILE* f = open_or_stdin(argc > 1 ? argv[1] : 0);
    if (!f) return err(argv[1]);
    unsigned char b[16];
    size_t n, off = 0;
    while ((n = fread(b, 1, 16, f)) > 0) {
        printf("%08zx  ", off);
        for (size_t i = 0; i < 16; i++) {
            if (i < n) printf("%02x ", b[i]);
            else printf("   ");
            if (i == 7) putchar(' ');
        }
        printf(" |");
        for (size_t i = 0; i < n; i++) putchar(b[i] >= 32 && b[i] < 127 ? b[i] : '.');
        printf("|\n");
        off += n;
    }
    return 0;
}

static int cmp_cmd(int argc, char** argv) {
    if (argc < 3) { fputs("usage: cmp FILE1 FILE2\n", stderr); return 2; }
    FILE* a = fopen(argv[1], "rb");
    FILE* b = fopen(argv[2], "rb");
    if (!a || !b) return err(!a ? argv[1] : argv[2]);
    long off = 0;
    for (;; off++) {
        int x = fgetc(a), y = fgetc(b);
        if (x != y) {
            printf("%s %s differ: byte %ld\n", argv[1], argv[2], off + 1);
            return 1;
        }
        if (x == EOF) break;
    }
    printf("identical (%ld bytes)\n", off);
    return 0;
}

static int sleep_cmd(int argc, char** argv) {
    if (argc < 2) return 2;
    double s = atof(argv[1]);
    usleep((unsigned long)(s * 1000000));
    return 0;
}

int main(int argc, char** argv) {
    g_prog = base(argv[0]);
    if (!strcmp(g_prog, "fileutils") && argc > 1) { /* fileutils TOOL ARGS */
        argv++;
        argc--;
        g_prog = argv[0];
    }
    struct { const char* name; int (*fn)(int, char**); } tools[] = {
        {"cat", cat}, {"rm", rm}, {"mkdir", mkdir_cmd}, {"rmdir", rmdir_cmd}, {"touch", touch},
        {"echo", echo}, {"wc", wc}, {"head", head}, {"grep", grep}, {"hexdump", hexdump}, {"sleep", sleep_cmd},
        {"cmp", cmp_cmd}};
    if (!strcmp(g_prog, "cp")) return cp_mv(argc, argv, 0);
    if (!strcmp(g_prog, "mv")) return cp_mv(argc, argv, 1);
    for (size_t i = 0; i < sizeof tools / sizeof tools[0]; i++)
        if (!strcmp(g_prog, tools[i].name)) return tools[i].fn(argc, argv);
    fprintf(stderr, "fileutils: unknown tool '%s'\n", g_prog);
    return 2;
}
