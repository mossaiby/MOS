/* Multi-call file utilities. Installed under each name below (argv[0] selects the tool):
 *   cat cp mv rm mkdir rmdir touch echo wc head tail grep find hexdump sleep cmp chmod chown getfacl setfacl */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <sys/stat.h>
#include <utime.h>
#include <pwd.h>
#include <grp.h>
#include <ctype.h>
#include <regex.h>
#include <fnmatch.h>
#include <strings.h>
#include <mos/mos.h>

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

/* Same file? Opening dst with O_TRUNC would empty src before it is read. There is no
 * st_dev, so the inode number is checked together with size and times. */
static int same_file(const char* a, const char* b) {
    struct stat sa, sb;
    if (stat(a, &sa) || stat(b, &sb)) return 0;
    return sa.st_ino == sb.st_ino && sa.st_size == sb.st_size && sa.st_mtime == sb.st_mtime &&
           sa.st_ctime == sb.st_ctime && sa.st_mode == sb.st_mode;
}

/* cp -p: the owner (root only; others keep their own), the permission bits and an extended
 * ACL (more than the three entries the mode already gives). The ACL comes last: setting it
 * also sets the group bits from its MASK. */
static int preserve(const char* src, const char* dst, const struct stat* st) {
    int r = 0;
    if (geteuid() == 0 && chown(dst, st->st_uid, st->st_gid)) r |= err(dst);
    if (chmod(dst, st->st_mode & 07777)) r |= err(dst);
    mos_acl_entry acl[MOS_ACL_MAX];
    int n = mos_acl_get(src, acl, MOS_ACL_MAX);
    if (n > 3 && mos_acl_set(dst, acl, n)) {
        fprintf(stderr, "%s: %s: cannot keep the ACL: %s\n", g_prog, dst, strerror(errno));
        r = 1;
    }
    return r;
}

static int copy_file(const char* src, const char* dst, int keep) {
    if (same_file(src, dst)) {
        fprintf(stderr, "%s: %s and %s are the same file\n", g_prog, src, dst);
        return 1;
    }
    struct stat st;
    int in = open(src, O_RDONLY);
    if (in < 0) return err(src);
    if (fstat(in, &st)) { close(in); return err(src); }
    /* a new file gets the source's permission bits less the umask, as POSIX asks */
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode & 0777);
    if (out < 0) { close(in); return err(dst); }
    int r = copy_fd(in, out) ? err(dst) : 0;
    close(in);
    close(out);
    if (!r && keep) r = preserve(src, dst, &st);
    return r;
}

static int cp_mv(int argc, char** argv, int move) {
    int keep = 0;
    if (!move && argc > 1 && !strcmp(argv[1], "-p")) {
        keep = 1;
        argv++;
        argc--;
    }
    if (argc < 3) {
        fprintf(stderr, move ? "usage: %s SRC... DEST\n" : "usage: %s [-p] SRC... DEST\n", g_prog);
        return 2;
    }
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
            r |= copy_file(argv[i], target, keep);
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

/* touch [-c] FILE...: set the access and modification times to now, creating missing files
   (not with -c) */
static int touch(int argc, char** argv) {
    int r = 0, i = 1, create = 1;
    if (i < argc && !strcmp(argv[i], "-c")) { create = 0; i++; }
    for (; i < argc; i++) {
        if (utime(argv[i], NULL) == 0) continue;
        if (errno != ENOENT) { r |= err(argv[i]); continue; }
        if (!create) continue;
        int fd = open(argv[i], O_WRONLY | O_CREAT, 0644);
        if (fd < 0) r |= err(argv[i]);
        else close(fd);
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

/* A count for head and tail: -n N, -c N, -N; *bytes is set for -c. Returns the next argument. */
static int count_opt(int argc, char** argv, long* n, int* bytes, int* from_start) {
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char* a = argv[i];
        if (!strcmp(a, "--")) return i + 1;
        if ((a[1] == 'n' || a[1] == 'c') && (a[2] || i + 1 < argc)) {
            *bytes = a[1] == 'c';
            const char* v = a[2] ? a + 2 : argv[++i];
            if (from_start) *from_start = *v == '+';
            *n = atol(*v == '+' ? v + 1 : v);
        } else if (a[1] >= '0' && a[1] <= '9') *n = atol(a + 1);
        else { fprintf(stderr, "%s: unknown option %s\n", g_prog, a); return -1; }
    }
    return i;
}

static int head(int argc, char** argv) {
    long n = 10;
    int bytes = 0, rc = 0;
    int i = count_opt(argc, argv, &n, &bytes, 0);
    if (i < 0) return 2;
    int files = argc - i;
    for (int k = i; k < argc || (k == i && !files); k++) {
        FILE* f = open_or_stdin(files ? argv[k] : 0);
        if (!f) { rc = err(argv[k]); continue; }
        if (files > 1) printf("%s==> %s <==\n", k > i ? "\n" : "", argv[k]);
        long left = n;
        int c;
        while (left > 0 && (c = fgetc(f)) != EOF) {
            putchar(c);
            if (bytes || c == '\n') left--;
        }
        if (f != stdin) fclose(f);
    }
    return rc;
}

/* tail: the last N lines (or bytes, -c), or from line (byte) N on with +N. */
static int tail_one(FILE* f, long n, int bytes, int from_start) {
    char* buf = 0;
    size_t len = 0, cap = 0;
    int c;
    while ((c = fgetc(f)) != EOF) { /* the whole input: pipes cannot seek */
        if (len == cap) {
            char* nb = realloc(buf, cap = cap ? cap * 2 : 65536);
            if (!nb) { free(buf); fprintf(stderr, "%s: out of memory\n", g_prog); return 1; }
            buf = nb;
        }
        buf[len++] = (char)c;
    }
    size_t start = 0;
    if (from_start) {
        long skip = n > 0 ? n - 1 : 0;
        if (bytes) start = (size_t)skip < len ? (size_t)skip : len;
        else
            while (skip > 0 && start < len)
                if (buf[start++] == '\n') skip--;
    } else if (bytes) start = (size_t)n < len ? len - (size_t)n : 0;
    else {
        size_t e = len;
        if (e && buf[e - 1] == '\n') e--; /* the last line's newline does not start a line */
        long seen = 0;
        start = e;
        while (start > 0 && !(buf[start - 1] == '\n' && ++seen >= n)) start--;
        if (n <= 0) start = len;
    }
    fwrite(buf + start, 1, len - start, stdout);
    free(buf);
    return 0;
}

static int tail(int argc, char** argv) {
    long n = 10;
    int bytes = 0, from_start = 0, rc = 0;
    int i = count_opt(argc, argv, &n, &bytes, &from_start);
    if (i < 0) return 2;
    int files = argc - i;
    for (int k = i; k < argc || (k == i && !files); k++) {
        FILE* f = open_or_stdin(files ? argv[k] : 0);
        if (!f) { rc = err(argv[k]); continue; }
        if (files > 1) printf("%s==> %s <==\n", k > i ? "\n" : "", argv[k]);
        rc |= tail_one(f, n, bytes, from_start);
        if (f != stdin) fclose(f);
    }
    return rc;
}

/* grep [-EFivcnlqhsw] [-e PATTERN]... [PATTERN] [FILE...]: basic regular expressions, or
   extended ones with -E, or plain strings with -F. */
static int grep(int argc, char** argv) {
    int invert = 0, count_only = 0, icase = 0, number = 0, names_only = 0, quiet = 0, ere = 0,
        fixed = 0, no_names = 0, silent = 0, word = 0, i = 1;
    const char* pats[32];
    int npats = 0;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) { i++; break; }
        for (const char* o = argv[i] + 1; *o; o++) {
            switch (*o) {
            case 'v': invert = 1; break;
            case 'c': count_only = 1; break;
            case 'i': icase = 1; break;
            case 'n': number = 1; break;
            case 'l': names_only = 1; break;
            case 'q': quiet = 1; break;
            case 'E': ere = 1; break;
            case 'F': fixed = 1; break;
            case 'h': no_names = 1; break;
            case 's': silent = 1; break;
            case 'w': word = 1; break;
            case 'e':
                if (npats == 32) break;
                if (o[1]) pats[npats++] = o + 1;
                else if (i + 1 < argc) pats[npats++] = argv[++i];
                o += strlen(o) - 1; /* the rest of the word was the pattern */
                break;
            default: fprintf(stderr, "grep: unknown option -%c\n", *o); return 2;
            }
        }
    }
    if (!npats && i < argc) pats[npats++] = argv[i++];
    if (!npats) {
        fputs("usage: grep [-EFivcnlqhsw] [-e PATTERN]... PATTERN [FILE...]\n", stderr);
        return 2;
    }
    regex_t re[32];
    if (!fixed)
        for (int k = 0; k < npats; k++) {
            int e = regcomp(&re[k], pats[k], (ere ? REG_EXTENDED : 0) | (icase ? REG_ICASE : 0) | REG_NOSUB);
            if (e) {
                char msg[128];
                regerror(e, &re[k], msg, sizeof msg);
                fprintf(stderr, "grep: %s: %s\n", pats[k], msg);
                return 2;
            }
        }
    int files = argc - i, matches = 0, rc = 0;
    int show = files > 1 && !no_names;
    char* line = 0;
    size_t cap = 0;
    for (int k = i; k < argc || (k == i && !files); k++) {
        const char* name = files ? argv[k] : "(standard input)";
        FILE* f = open_or_stdin(files ? argv[k] : 0);
        if (!f) { if (!silent) err(argv[k]); rc = 2; continue; }
        long here = 0, lineno = 0;
        ssize_t len;
        while ((len = getline(&line, &cap, f)) >= 0) {
            lineno++;
            if (len && line[len - 1] == '\n') line[--len] = 0;
            int m = 0;
            for (int q = 0; q < npats && !m; q++) {
                if (!fixed) { m = regexec(&re[q], line, 0, 0, 0) == 0; continue; }
                size_t pl = strlen(pats[q]);
                for (const char* at = line; *at || !pl; at++) {
                    int eq = icase ? !strncasecmp(at, pats[q], pl) : !strncmp(at, pats[q], pl);
                    if (eq && word) {
                        int l = at > line && (isalnum((unsigned char)at[-1]) || at[-1] == '_');
                        int r = isalnum((unsigned char)at[pl]) || at[pl] == '_';
                        eq = !l && !r;
                    }
                    if (eq) { m = 1; break; }
                    if (!*at) break;
                }
            }
            if (m == invert) continue;
            here++;
            if (quiet) { if (f != stdin) fclose(f); free(line); return 0; }
            if (names_only) break;
            if (count_only) continue;
            if (show) printf("%s:", name);
            if (number) printf("%ld:", lineno);
            fwrite(line, 1, (size_t)len, stdout);
            putchar('\n');
        }
        if (f != stdin) fclose(f);
        matches += (int)here;
        if (names_only && here) puts(name);
        else if (count_only) {
            if (show) printf("%s:", name);
            printf("%ld\n", here);
        }
    }
    free(line);
    if (!fixed)
        for (int k = 0; k < npats; k++) regfree(&re[k]);
    return rc == 2 && !matches ? 2 : matches ? 0 : 1;
}

/* find [PATH...] [-name PAT] [-iname PAT] [-type f|d|l] [-maxdepth N] [-mindepth N] [-print] */
static const char *g_find_name, *g_find_iname;
static int g_find_type, g_find_max = -1, g_find_min;

static int find_walk(const char* path, const char* leaf, int depth) {
    struct stat st;
    if (lstat(path, &st)) return err(path);
    int t = S_ISDIR(st.st_mode) ? 'd' : S_ISLNK(st.st_mode) ? 'l' : S_ISREG(st.st_mode) ? 'f' : '?';
    int ok = depth >= g_find_min && (!g_find_type || g_find_type == t);
    if (ok && g_find_name && fnmatch(g_find_name, leaf, 0)) ok = 0;
    if (ok && g_find_iname) {
        char a[256], b[256];
        size_t k;
        for (k = 0; g_find_iname[k] && k < 255; k++) a[k] = (char)tolower((unsigned char)g_find_iname[k]);
        a[k] = 0;
        for (k = 0; leaf[k] && k < 255; k++) b[k] = (char)tolower((unsigned char)leaf[k]);
        b[k] = 0;
        if (fnmatch(a, b, 0)) ok = 0;
    }
    if (ok) puts(path);
    if (t != 'd' || (g_find_max >= 0 && depth >= g_find_max)) return 0;
    DIR* d = opendir(path);
    if (!d) return err(path);
    int rc = 0;
    struct dirent* e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        size_t pl = strlen(path);
        char* sub = malloc(pl + strlen(e->d_name) + 2);
        if (!sub) { closedir(d); return 1; }
        sprintf(sub, pl && path[pl - 1] == '/' ? "%s%s" : "%s/%s", path, e->d_name);
        rc |= find_walk(sub, e->d_name, depth + 1);
        free(sub);
    }
    closedir(d);
    return rc;
}

static int find(int argc, char** argv) {
    int i = 1, rc = 0;
    while (i < argc && argv[i][0] != '-') i++;
    int paths_end = i;
    for (; i < argc; i++) {
        const char* a = argv[i];
        const char* v = i + 1 < argc ? argv[i + 1] : 0;
        if (!strcmp(a, "-print")) continue;
        if (!v) { fprintf(stderr, "find: %s needs a value\n", a); return 2; }
        if (!strcmp(a, "-name")) g_find_name = v;
        else if (!strcmp(a, "-iname")) g_find_iname = v;
        else if (!strcmp(a, "-type") && strchr("fdl", v[0]) && !v[1]) g_find_type = v[0];
        else if (!strcmp(a, "-maxdepth")) g_find_max = atoi(v);
        else if (!strcmp(a, "-mindepth")) g_find_min = atoi(v);
        else { fprintf(stderr, "find: unknown expression %s %s\n", a, v); return 2; }
        i++;
    }
    if (paths_end == 1) return find_walk(".", ".", 0);
    for (int k = 1; k < paths_end; k++) {
        const char* leaf = strrchr(argv[k], '/');
        rc |= find_walk(argv[k], leaf && leaf[1] ? leaf + 1 : argv[k], 0);
    }
    return rc;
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

/* chmod MODE FILE...: MODE is octal (e.g. 4755) or symbolic: [ugoa]*[+-=][rwxst]*[,...] */
static int parse_mode(const char* spec, mode_t old, mode_t* out) {
    if (*spec >= '0' && *spec <= '7') {
        char* end;
        unsigned long v = strtoul(spec, &end, 8);
        if (*end || v > 07777) return -1;
        *out = (mode_t)v;
        return 0;
    }
    mode_t m = old & 07777;
    const char* p = spec;
    while (*p) {
        mode_t who = 0;
        for (; *p == 'u' || *p == 'g' || *p == 'o' || *p == 'a'; p++)
            who |= *p == 'u' ? 04700 : *p == 'g' ? 02070 : *p == 'o' ? 01007 : 07777;
        if (!who) who = 07777;
        char op = *p++;
        if (op != '+' && op != '-' && op != '=') return -1;
        mode_t bits = 0;
        for (; *p && *p != ','; p++) {
            if (*p == 'r') bits |= 0444;
            else if (*p == 'w') bits |= 0222;
            else if (*p == 'x') bits |= 0111;
            else if (*p == 's') bits |= 06000;
            else if (*p == 't') bits |= 01000;
            else return -1;
        }
        bits &= who;
        if (op == '+') m |= bits;
        else if (op == '-') m &= ~bits;
        else m = (m & ~who) | bits;
        if (*p == ',') p++;
    }
    *out = m;
    return 0;
}

static int chmod_cmd(int argc, char** argv) {
    if (argc < 3) { fputs("usage: chmod MODE FILE...\n", stderr); return 2; }
    int r = 0;
    for (int i = 2; i < argc; i++) {
        struct stat st;
        mode_t m;
        if (stat(argv[i], &st)) { r = err(argv[i]); continue; }
        if (parse_mode(argv[1], st.st_mode, &m)) { fprintf(stderr, "chmod: invalid mode '%s'\n", argv[1]); return 2; }
        if (chmod(argv[i], m)) r = err(argv[i]);
    }
    return r;
}

/* chown USER[:GROUP] FILE... (names or numbers; ":GROUP" changes only the group) */
static int chown_cmd(int argc, char** argv) {
    if (argc < 3) { fputs("usage: chown USER[:GROUP] FILE...\n", stderr); return 2; }
    char spec[64];
    snprintf(spec, sizeof spec, "%s", argv[1]);
    char* colon = strchr(spec, ':');
    if (colon) *colon++ = 0;
    uid_t uid = (uid_t)-1;
    gid_t gid = (gid_t)-1;
    if (spec[0]) {
        struct passwd* pw = getpwnam(spec);
        if (pw) uid = pw->pw_uid;
        else if (spec[0] >= '0' && spec[0] <= '9') uid = (uid_t)atoi(spec);
        else { fprintf(stderr, "chown: unknown user %s\n", spec); return 1; }
    }
    if (colon && *colon) {
        struct group* g = getgrnam(colon);
        if (g) gid = g->gr_gid;
        else if (*colon >= '0' && *colon <= '9') gid = (gid_t)atoi(colon);
        else { fprintf(stderr, "chown: unknown group %s\n", colon); return 1; }
    }
    int r = 0;
    for (int i = 2; i < argc; i++)
        if (chown(argv[i], uid, gid)) r = err(argv[i]);
    return r;
}

static int sleep_cmd(int argc, char** argv) {
    if (argc < 2) return 2;
    double s = atof(argv[1]);
    usleep((unsigned long)(s * 1000000));
    return 0;
}

/* ---- getfacl, setfacl: access control lists (MOSFS) */

static void perm_str(unsigned p, char out[4]) {
    out[0] = p & 4 ? 'r' : '-';
    out[1] = p & 2 ? 'w' : '-';
    out[2] = p & 1 ? 'x' : '-';
    out[3] = 0;
}

static int getfacl_cmd(int argc, char** argv) {
    int rc = 0;
    if (argc < 2) { fprintf(stderr, "usage: getfacl FILE...\n"); return 2; }
    for (int a = 1; a < argc; a++) {
        mos_acl_entry e[MOS_ACL_MAX];
        int n = mos_acl_get(argv[a], e, MOS_ACL_MAX);
        if (n < 0) { rc = err(argv[a]); continue; }
        unsigned mask = 7;
        for (int i = 0; i < n; i++)
            if (e[i].tag == MOS_ACL_MASK) mask = e[i].perm;
        struct stat st;
        if (stat(argv[a], &st) == 0) {
            struct passwd* pw = getpwuid(st.st_uid);
            struct group* gr = getgrgid(st.st_gid);
            printf("# file: %s\n", argv[a]);
            if (pw) printf("# owner: %s\n", pw->pw_name); else printf("# owner: %u\n", (unsigned)st.st_uid);
            if (gr) printf("# group: %s\n", gr->gr_name); else printf("# group: %u\n", (unsigned)st.st_gid);
        }
        for (int i = 0; i < n; i++) {
            char p[4], name[32] = "";
            perm_str(e[i].perm, p);
            const char* kind = "other";
            switch (e[i].tag) {
            case MOS_ACL_USER_OBJ: kind = "user"; break;
            case MOS_ACL_GROUP_OBJ: kind = "group"; break;
            case MOS_ACL_MASK: kind = "mask"; break;
            case MOS_ACL_USER: {
                kind = "user";
                struct passwd* pw = getpwuid(e[i].id);
                if (pw) snprintf(name, sizeof name, "%s", pw->pw_name);
                else snprintf(name, sizeof name, "%u", (unsigned)e[i].id);
                break;
            }
            case MOS_ACL_GROUP: {
                kind = "group";
                struct group* gr = getgrgid(e[i].id);
                if (gr) snprintf(name, sizeof name, "%s", gr->gr_name);
                else snprintf(name, sizeof name, "%u", (unsigned)e[i].id);
                break;
            }
            }
            printf("%s:%s:%s", kind, name, p);
            int limited = e[i].tag == MOS_ACL_USER || e[i].tag == MOS_ACL_GROUP || e[i].tag == MOS_ACL_GROUP_OBJ;
            if (limited && n > 3 && (e[i].perm & ~mask)) {
                char eff[4];
                perm_str(e[i].perm & mask, eff);
                printf("\t#effective:%s", eff);
            }
            putchar('\n');
        }
        putchar('\n');
    }
    return rc;
}

/* "u:NAME:rwx", "g::r-x", "m::rw", "o::0" ...; want_perm = 0 for -x. Returns 0 or -1. */
static int parse_acl_spec(const char* spec, int want_perm, mos_acl_entry* out) {
    char buf[96];
    snprintf(buf, sizeof buf, "%s", spec);
    char* f1 = buf;
    char* f2 = strchr(f1, ':');
    if (!f2) return -1;
    *f2++ = 0;
    char* f3 = strchr(f2, ':');
    if (f3) *f3++ = 0;
    if (want_perm && !f3) return -1;
    int named = *f2 != 0;
    if (!strcmp(f1, "u") || !strcmp(f1, "user")) out->tag = named ? MOS_ACL_USER : MOS_ACL_USER_OBJ;
    else if (!strcmp(f1, "g") || !strcmp(f1, "group")) out->tag = named ? MOS_ACL_GROUP : MOS_ACL_GROUP_OBJ;
    else if ((!strcmp(f1, "m") || !strcmp(f1, "mask")) && !named) out->tag = MOS_ACL_MASK;
    else if ((!strcmp(f1, "o") || !strcmp(f1, "other")) && !named) out->tag = MOS_ACL_OTHER;
    else return -1;
    out->id = 0;
    if (named) {
        char* end;
        unsigned long id = strtoul(f2, &end, 10);
        if (*end == 0) out->id = (uint32_t)id;
        else if (out->tag == MOS_ACL_USER) {
            struct passwd* pw = getpwnam(f2);
            if (!pw) { fprintf(stderr, "setfacl: unknown user %s\n", f2); return -1; }
            out->id = pw->pw_uid;
        } else {
            struct group* gr = getgrnam(f2);
            if (!gr) { fprintf(stderr, "setfacl: unknown group %s\n", f2); return -1; }
            out->id = gr->gr_gid;
        }
    }
    out->perm = 0;
    if (want_perm) {
        if (*f3 >= '0' && *f3 <= '7' && !f3[1]) out->perm = (uint16_t)(*f3 - '0');
        else
            for (const char* p = f3; *p; p++) {
                if (*p == 'r') out->perm |= 4;
                else if (*p == 'w') out->perm |= 2;
                else if (*p == 'x') out->perm |= 1;
                else if (*p != '-') return -1;
            }
    }
    return 0;
}

static int acl_find(const mos_acl_entry* e, int n, const mos_acl_entry* k) {
    for (int i = 0; i < n; i++)
        if (e[i].tag == k->tag && ((k->tag != MOS_ACL_USER && k->tag != MOS_ACL_GROUP) || e[i].id == k->id)) return i;
    return -1;
}

/* setfacl [-b] [-m SPEC[,SPEC...]] [-x SPEC[,SPEC...]] FILE... */
static int setfacl_cmd(int argc, char** argv) {
    const char* mod = 0;
    const char* del = 0;
    int clear = 0, a = 1;
    for (; a < argc && argv[a][0] == '-'; a++) {
        if (!strcmp(argv[a], "-b")) clear = 1;
        else if (!strcmp(argv[a], "-m") && a + 1 < argc) mod = argv[++a];
        else if (!strcmp(argv[a], "-x") && a + 1 < argc) del = argv[++a];
        else break;
    }
    if (a >= argc || (!mod && !del && !clear)) {
        fprintf(stderr, "usage: setfacl [-b] [-m u:USER:rwx,g:GROUP:rx,...] [-x u:USER,...] FILE...\n");
        return 2;
    }
    int rc = 0;
    for (; a < argc; a++) {
        mos_acl_entry e[MOS_ACL_MAX + 1]; /* room for a new mask */
        int n = mos_acl_get(argv[a], e, MOS_ACL_MAX);
        if (n < 0) { rc = err(argv[a]); continue; }
        if (clear) { /* back to the mode bits: owner, owning group, other */
            int k = 0;
            for (int i = 0; i < n; i++)
                if (e[i].tag == MOS_ACL_USER_OBJ || e[i].tag == MOS_ACL_GROUP_OBJ || e[i].tag == MOS_ACL_OTHER) e[k++] = e[i];
            n = k;
        }
        int bad = 0, explicit_mask = 0;
        char list[256];
        for (int pass = 0; pass < 2 && !bad; pass++) {
            const char* specs = pass == 0 ? del : mod;
            if (!specs) continue;
            snprintf(list, sizeof list, "%s", specs);
            for (char* s = strtok(list, ","); s && !bad; s = strtok(0, ",")) {
                mos_acl_entry k;
                if (parse_acl_spec(s, pass == 1, &k)) {
                    fprintf(stderr, "setfacl: bad entry '%s'\n", s);
                    bad = 1;
                    break;
                }
                int i = acl_find(e, n, &k);
                if (pass == 0) { /* remove a named entry (or the mask) */
                    if (k.tag != MOS_ACL_USER && k.tag != MOS_ACL_GROUP && k.tag != MOS_ACL_MASK) {
                        fprintf(stderr, "setfacl: cannot remove '%s'\n", s);
                        bad = 1;
                    } else if (i >= 0) {
                        e[i] = e[--n];
                    }
                } else if (i >= 0) {
                    e[i].perm = k.perm;
                } else if (n < MOS_ACL_MAX) {
                    e[n++] = k;
                } else {
                    fprintf(stderr, "setfacl: %s: too many entries\n", argv[a]);
                    bad = 1;
                }
                if (pass == 1 && k.tag == MOS_ACL_MASK) explicit_mask = 1;
            }
        }
        if (bad) { rc = 1; continue; }
        /* the mask covers the named entries and the owning group, unless given */
        int named = 0, m = -1;
        unsigned want = 0;
        for (int i = 0; i < n; i++) {
            if (e[i].tag == MOS_ACL_USER || e[i].tag == MOS_ACL_GROUP) named++;
            if (e[i].tag == MOS_ACL_USER || e[i].tag == MOS_ACL_GROUP || e[i].tag == MOS_ACL_GROUP_OBJ) want |= e[i].perm;
            if (e[i].tag == MOS_ACL_MASK) m = i;
        }
        if (!named && m >= 0) e[m] = e[--n];
        else if (named && m < 0) e[n++] = (mos_acl_entry){MOS_ACL_MASK, (uint16_t)want, 0};
        else if (named && !explicit_mask) e[m].perm = (uint16_t)want;
        if (n > MOS_ACL_MAX) { fprintf(stderr, "setfacl: %s: too many entries\n", argv[a]); rc = 1; continue; }
        if (mos_acl_set(argv[a], e, n) < 0) rc = err(argv[a]);
    }
    return rc;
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
        {"echo", echo}, {"wc", wc}, {"head", head}, {"tail", tail}, {"grep", grep}, {"find", find}, {"hexdump", hexdump}, {"sleep", sleep_cmd},
        {"cmp", cmp_cmd}, {"chmod", chmod_cmd}, {"chown", chown_cmd}, {"getfacl", getfacl_cmd}, {"setfacl", setfacl_cmd}};
    if (!strcmp(g_prog, "cp")) return cp_mv(argc, argv, 0);
    if (!strcmp(g_prog, "mv")) return cp_mv(argc, argv, 1);
    for (size_t i = 0; i < sizeof tools / sizeof tools[0]; i++)
        if (!strcmp(g_prog, tools[i].name)) return tools[i].fn(argc, argv);
    fprintf(stderr, "fileutils: unknown tool '%s'\n", g_prog);
    return 2;
}
