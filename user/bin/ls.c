/* ls [-l] [-a] [PATH...] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <time.h>
#include <sys/stat.h>

static int g_long, g_all;

static int cmp(const void* a, const void* b) { return strcmp(*(char* const*)a, *(char* const*)b); }

static void print_entry(const char* dir, const char* name) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", strcmp(dir, "/") ? dir : "", name);
    struct stat st;
    int ok = stat(path, &st) == 0;
    int isdir = ok && S_ISDIR(st.st_mode);
    if (g_long) {
        char perm[11] = "----------";
        if (ok) {
            perm[0] = isdir ? 'd' : S_ISCHR(st.st_mode) ? 'c' : '-';
            const char* rwx = "rwxrwxrwx";
            for (int i = 0; i < 9; i++)
                if (st.st_mode & (0400 >> i)) perm[i + 1] = rwx[i];
        }
        char when[48] = "";
        if (ok && st.st_mtime) {
            time_t t = st.st_mtime;
            long days = t / 86400;
            /* civil date from days (Hinnant) */
            long z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
            long doe = z - era * 146097, yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
            long y = yoe + era * 400, doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
            long d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
            snprintf(when, sizeof when, "%04d-%02d-%02d %02d:%02d", (int)(y + (m <= 2)) % 10000, (int)m, (int)d, (int)(t / 3600 % 24), (int)(t / 60 % 60));
        }
        printf("%s %9ld %s %s%s\033[0m\n", perm, ok ? (long)st.st_size : 0L, when, isdir ? "\033[94m" : "", name);
    } else {
        printf("%s%s\033[0m%s  ", isdir ? "\033[94m" : "", name, isdir ? "/" : "");
    }
}

static int list(const char* path, int header) {
    struct stat st;
    if (stat(path, &st) != 0) {
        fprintf(stderr, "ls: %s: no such file or directory\n", path);
        return 1;
    }
    if (!S_ISDIR(st.st_mode)) {
        print_entry(".", path);
        if (!g_long) putchar('\n');
        return 0;
    }
    DIR* d = opendir(path);
    if (!d) { perror(path); return 1; }
    char* names[1024];
    int n = 0;
    struct dirent* e;
    while ((e = readdir(d)) && n < 1024) {
        if (!g_all && e->d_name[0] == '.') continue;
        names[n++] = strdup(e->d_name);
    }
    closedir(d);
    qsort(names, n, sizeof(char*), cmp);
    if (header) printf("%s:\n", path);
    for (int i = 0; i < n; i++) {
        print_entry(path, names[i]);
        free(names[i]);
    }
    if (!g_long && n) putchar('\n');
    return 0;
}

int main(int argc, char** argv) {
    int first = 1;
    for (; first < argc && argv[first][0] == '-'; first++) {
        for (char* f = argv[first] + 1; *f; f++) {
            if (*f == 'l') g_long = 1;
            else if (*f == 'a') g_all = 1;
        }
    }
    if (first == argc) return list(".", 0);
    int r = 0;
    for (int i = first; i < argc; i++) r |= list(argv[i], argc - first > 1);
    return r;
}
