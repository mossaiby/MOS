/* man: show manual pages from /usr/share/man.
 *   man [SECTION] NAME | -k WORD | -f NAME | -w [SECTION] NAME | -a
 * /usr/share/man/whatis (built by tools/mkman.py) maps every documented name to its page:
 * "name<TAB>section<TAB>manN/PAGE.N<TAB>description". On a terminal the page goes through
 * $PAGER or /bin/more; otherwise it is copied to standard output. */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <mos/mos.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define MANDIR "/usr/share/man"

typedef struct {
    char* name;
    char* sec;
    char* path;
    char* desc;
} entry;

static entry* g_ent;
static int g_n;
static const char g_order[] = "18237";

static int load(void) {
    FILE* f = fopen(MANDIR "/whatis", "r");
    if (!f) {
        fprintf(stderr, "man: %s/whatis: %s\n", MANDIR, strerror(errno));
        return -1;
    }
    char line[1024];
    int cap = 0;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char* field[4];
        char* p = line;
        int k;
        for (k = 0; k < 4 && p; k++) {
            field[k] = p;
            p = strchr(p, '\t');
            if (p) *p++ = 0;
        }
        if (k < 4) continue;
        if (g_n == cap) {
            cap = cap ? cap * 2 : 256;
            entry* t = realloc(g_ent, (size_t)cap * sizeof *t);
            if (!t) { fclose(f); return -1; }
            g_ent = t;
        }
        g_ent[g_n].name = strdup(field[0]);
        g_ent[g_n].sec = strdup(field[1]);
        g_ent[g_n].path = strdup(field[2]);
        g_ent[g_n].desc = strdup(field[3]);
        g_n++;
    }
    fclose(f);
    return 0;
}

/* The page name of an entry: the file name without its section suffix. */
static void page_name(const entry* e, char* out, size_t cap) {
    const char* b = strrchr(e->path, '/');
    b = b ? b + 1 : e->path;
    size_t n = strcspn(b, ".");
    if (n >= cap) n = cap - 1;
    memcpy(out, b, n);
    out[n] = 0;
}

static const entry* find(const char* sec, const char* name) {
    for (const char* o = g_order; *o; o++) {
        if (sec && *sec != *o) continue;
        for (int i = 0; i < g_n; i++)
            if (g_ent[i].sec[0] == *o && !strcmp(g_ent[i].name, name)) return &g_ent[i];
    }
    if (sec)   /* a section outside the usual order */
        for (int i = 0; i < g_n; i++)
            if (!strcmp(g_ent[i].sec, sec) && !strcmp(g_ent[i].name, name)) return &g_ent[i];
    return 0;
}

static int contains_ci(const char* hay, const char* needle) {
    size_t n = strlen(needle);
    for (; *hay; hay++) {
        size_t i = 0;
        while (i < n && hay[i] && tolower((unsigned char)hay[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == n) return 1;
    }
    return n == 0;
}

static void print_entry(const char* name, const entry* e) {
    char head[96];
    snprintf(head, sizeof head, "%s(%s)", name, e->sec);
    printf("%-22s - %s\n", head, e->desc);
}

/* -k: pages whose names or description contain word; -a: every page. */
static int list(const char* word) {
    int found = 0;
    for (int i = 0; i < g_n; i++) {
        const entry* e = &g_ent[i];
        if (word && !contains_ci(e->name, word) && !contains_ci(e->desc, word)) continue;
        int dup = 0;   /* one line per page */
        for (int j = 0; j < i && !dup; j++)
            if (!strcmp(g_ent[j].path, e->path) &&
                (!word || contains_ci(g_ent[j].name, word) || contains_ci(g_ent[j].desc, word)))
                dup = 1;
        if (dup) continue;
        char page[64];
        page_name(e, page, sizeof page);
        print_entry(page, e);
        found = 1;
    }
    if (!found && word) fprintf(stderr, "man: nothing appropriate for %s\n", word);
    return found ? 0 : 1;
}

static int copy_out(const char* path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "man: %s: %s\n", path, strerror(errno));
        return 1;
    }
    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0)
        if (write(1, buf, (size_t)n) != n) break;
    close(fd);
    return 0;
}

static int show(const char* path) {
    if (!isatty(1)) return copy_out(path);
    const char* pager = getenv("PAGER");
    if (!pager || !*pager) pager = "/bin/more";
    char prog[256];
    if (strchr(pager, '/')) snprintf(prog, sizeof prog, "%s", pager);
    else snprintf(prog, sizeof prog, "/bin/%s", pager);
    char* argv[] = {prog, (char*)path, 0};
    pid_t pid = mos_spawn(prog, argv, environ, 0, 0);
    if (pid < 0) {
        fprintf(stderr, "man: %s: %s\n", prog, strerror(errno));
        return copy_out(path);
    }
    int st;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return 0;
}

static int usage(void) {
    fprintf(stderr, "usage: man [SECTION] NAME\n"
                    "       man -k WORD | -f NAME | -w [SECTION] NAME | -a\n");
    return 2;
}

static int is_section(const char* s) { return isdigit((unsigned char)s[0]) && !s[1]; }

int main(int argc, char** argv) {
    int where = 0;
    int i = 1;
    if (argc < 2) return usage();
    if (!strcmp(argv[1], "-k") || !strcmp(argv[1], "-f")) {
        if (argc != 3) return usage();
        if (load() < 0) return 1;
        if (argv[1][1] == 'k') return list(argv[2]);
        int found = 0;
        for (int j = 0; j < g_n; j++)
            if (!strcmp(g_ent[j].name, argv[2])) { print_entry(argv[2], &g_ent[j]); found = 1; }
        if (!found) fprintf(stderr, "%s: nothing appropriate\n", argv[2]);
        return found ? 0 : 1;
    }
    if (!strcmp(argv[1], "-a")) {
        if (argc != 2) return usage();
        if (load() < 0) return 1;
        return list(0);
    }
    if (!strcmp(argv[1], "-w")) { where = 1; i++; }
    if (argv[i] && argv[i][0] == '-') return usage();
    const char* sec = 0;
    if (i + 1 < argc && is_section(argv[i])) sec = argv[i++];
    if (i + 1 != argc) return usage();
    const char* name = argv[i];
    if (load() < 0) return 1;
    const entry* e = find(sec, name);
    if (!e) {
        if (sec) fprintf(stderr, "No manual entry for %s in section %s\n", name, sec);
        else fprintf(stderr, "No manual entry for %s\n", name);
        return 1;
    }
    char path[512];
    snprintf(path, sizeof path, "%s/%s", MANDIR, e->path);
    if (where) {
        printf("%s\n", path);
        return 0;
    }
    return show(path);
}
