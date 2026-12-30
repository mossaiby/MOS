/* getopt, getopt_long and getopt_long_only. */
#include <getopt.h>
#include <stdio.h>
#include <string.h>

char* optarg;
int optind = 1, opterr = 1, optopt;
static int g_next;              /* position within a group of short options ("-abc") */

static int short_opt(int argc, char* const argv[], const char* opts) {
    const char* arg = argv[optind];
    if (!g_next) g_next = 1;
    int c = (unsigned char)arg[g_next++];
    const char* p = c != ':' ? strchr(opts, c) : 0;
    int quiet = opts[0] == ':';
    if (!p) {
        optopt = c;
        if (!arg[g_next]) { optind++; g_next = 0; }
        if (opterr && !quiet) fprintf(stderr, "%s: unknown option -%c\n", argv[0], c);
        return '?';
    }
    if (p[1] != ':') {
        if (!arg[g_next]) { optind++; g_next = 0; }
        return c;
    }
    if (arg[g_next]) optarg = (char*)arg + g_next;            /* "-ofile" */
    else if (p[2] == ':') optarg = 0;                          /* optional: only attached */
    else if (optind + 1 < argc) optarg = argv[++optind];       /* "-o file" */
    else {
        optopt = c;
        optind++; g_next = 0;
        if (opterr && !quiet) fprintf(stderr, "%s: option -%c needs an argument\n", argv[0], c);
        return quiet ? ':' : '?';
    }
    optind++; g_next = 0;
    return c;
}

static int long_opt(int argc, char* const argv[], const char* opts, const struct option* lo,
                    int* idx, const char* name) {
    size_t n = strcspn(name, "=");
    int found = -1, exact = 0, many = 0;
    for (int i = 0; lo[i].name; i++) {
        if (strncmp(lo[i].name, name, n)) continue;
        if (strlen(lo[i].name) == n) { found = i; exact = 1; break; }
        if (found < 0) found = i;
        else many = 1;
    }
    int quiet = opts[0] == ':';
    const char* arg0 = argv[optind];
    optind++;
    if (found < 0 || (many && !exact)) {
        optopt = 0;
        if (opterr && !quiet)
            fprintf(stderr, "%s: %s option %s\n", argv[0], found < 0 ? "unknown" : "ambiguous", arg0);
        return '?';
    }
    const struct option* o = &lo[found];
    optarg = 0;
    if (name[n] == '=') {
        if (o->has_arg == no_argument) {
            optopt = o->flag ? 0 : o->val;
            if (opterr && !quiet) fprintf(stderr, "%s: option --%s takes no argument\n", argv[0], o->name);
            return '?';
        }
        optarg = (char*)name + n + 1;
    } else if (o->has_arg == required_argument) {
        if (optind >= argc) {
            optopt = o->flag ? 0 : o->val;
            if (opterr && !quiet) fprintf(stderr, "%s: option --%s needs an argument\n", argv[0], o->name);
            return quiet ? ':' : '?';
        }
        optarg = argv[optind++];
    }
    if (idx) *idx = found;
    if (o->flag) { *o->flag = o->val; return 0; }
    return o->val;
}

static int getopt_any(int argc, char* const argv[], const char* opts, const struct option* lo,
                      int* idx, int only) {
    if (optind == 0) { optind = 1; g_next = 0; }      /* a reset (GNU) */
    if (*opts == '+' || *opts == '-') opts++;
    optarg = 0;
    if (!g_next) {
        if (optind >= argc || !argv[optind] || argv[optind][0] != '-' || !argv[optind][1]) return -1;
        if (!strcmp(argv[optind], "--")) { optind++; return -1; }
        const char* a = argv[optind];
        if (lo && a[1] == '-') return long_opt(argc, argv, opts, lo, idx, a + 2);
        if (lo && only) {
            /* -name is a long option, unless it is a short option that is not a long one */
            size_t n = strcspn(a + 1, "=");
            int known = 0;
            for (int i = 0; lo[i].name && !known; i++) known = !strncmp(lo[i].name, a + 1, n);
            if (known || n > 1 || !strchr(opts, a[1])) return long_opt(argc, argv, opts, lo, idx, a + 1);
        }
    }
    return short_opt(argc, argv, opts);
}

int getopt(int argc, char* const argv[], const char* opts) {
    return getopt_any(argc, argv, opts, 0, 0, 0);
}
int getopt_long(int argc, char* const argv[], const char* opts, const struct option* lo, int* idx) {
    return getopt_any(argc, argv, opts, lo, idx, 0);
}
int getopt_long_only(int argc, char* const argv[], const char* opts, const struct option* lo, int* idx) {
    return getopt_any(argc, argv, opts, lo, idx, 1);
}
