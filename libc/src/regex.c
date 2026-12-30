/* POSIX regular expressions: the pattern is parsed into a tree, the tree compiled to a program
   for a backtracking machine, and regexec tries every way through it from each start position
   in turn, keeping the longest match (leftmost-longest, as POSIX asks). */
#include <regex.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

enum { N_EMPTY, N_CHAR, N_ANY, N_SET, N_BOL, N_EOL, N_WB, N_NWB, N_WBEG, N_WEND, N_BREF, N_GROUP,
       N_CAT, N_ALT, N_REP };
typedef struct { int type, a, b, c; } Node;
enum { O_CHAR, O_ANY, O_SET, O_BOL, O_EOL, O_WB, O_NWB, O_WBEG, O_WEND, O_BREF, O_SAVE, O_SPLIT,
       O_JMP, O_MARK, O_PROG, O_MATCH };
typedef struct { int op, x, y; } Inst;
typedef struct { unsigned char bits[32]; } Set;

typedef struct {
    Inst* code; int ncode;
    Set* sets; int nsets;
    int ngroups, nmarks, flags;
} Prog;

typedef struct {
    const char* p;
    int ere, icase, newline, err, depth, ngroups;
    Node* nodes; int nnodes, cap;
    Set* sets; int nsets, scap;
    Inst* code; int ncode, ccap, nmarks;
} Parser;

#define MAX_CODE 200000

static int node(Parser* ps, int type, int a, int b, int c) {
    if (ps->err) return -1;
    if (ps->nnodes == ps->cap) {
        int cap = ps->cap ? ps->cap * 2 : 64;
        Node* n = realloc(ps->nodes, (size_t)cap * sizeof *n);
        if (!n) { ps->err = REG_ESPACE; return -1; }
        ps->nodes = n; ps->cap = cap;
    }
    ps->nodes[ps->nnodes] = (Node){type, a, b, c};
    return ps->nnodes++;
}

static int new_set(Parser* ps) {
    if (ps->nsets == ps->scap) {
        int cap = ps->scap ? ps->scap * 2 : 8;
        Set* s = realloc(ps->sets, (size_t)cap * sizeof *s);
        if (!s) { ps->err = REG_ESPACE; return -1; }
        ps->sets = s; ps->scap = cap;
    }
    memset(&ps->sets[ps->nsets], 0, sizeof(Set));
    return ps->nsets++;
}
static void set_add(Set* s, int c) { s->bits[(unsigned char)c >> 3] |= (unsigned char)(1 << (c & 7)); }
static int set_has(const Set* s, int c) { return s->bits[(unsigned char)c >> 3] >> (c & 7) & 1; }

static int class_test(const char* name, size_t n, int c) {
#define CL(s, f) if (n == sizeof s - 1 && !strncmp(name, s, n)) return f(c) != 0;
    CL("alpha", isalpha) CL("digit", isdigit) CL("alnum", isalnum) CL("upper", isupper)
    CL("lower", islower) CL("space", isspace) CL("blank", isblank) CL("punct", ispunct)
    CL("print", isprint) CL("graph", isgraph) CL("cntrl", iscntrl) CL("xdigit", isxdigit)
#undef CL
    return -1;
}

static void finish_set(Parser* ps, Set* s, int neg) {
    if (ps->icase)
        for (int c = 0; c < 256; c++)
            if (set_has(s, c)) { set_add(s, tolower(c)); set_add(s, toupper(c)); }
    if (neg) {
        for (int i = 0; i < 32; i++) s->bits[i] = (unsigned char)~s->bits[i];
        if (ps->newline) s->bits['\n' >> 3] &= (unsigned char)~(1 << ('\n' & 7));
        s->bits[0] &= (unsigned char)~1;                     /* never the terminating NUL */
    }
}

/* One element of a bracket expression: a character, or [.c.] / [=c=]. */
static int bracket_char(Parser* ps) {
    const char* p = ps->p;
    if (p[0] == '[' && (p[1] == '.' || p[1] == '=')) {
        char kind = p[1];
        if (!p[2] || !p[3]) { ps->err = REG_EBRACK; return -1; }
        if (p[3] != kind || p[4] != ']') { ps->err = REG_ECOLLATE; return -1; }
        ps->p = p + 5;
        return (unsigned char)p[2];
    }
    ps->p = p + 1;
    return (unsigned char)p[0];
}

static int parse_bracket(Parser* ps) {     /* ps->p just after '[' */
    int si = new_set(ps);
    if (si < 0) return -1;
    int neg = 0, first = 1;
    if (*ps->p == '^') { neg = 1; ps->p++; }
    for (;;) {
        Set* s = &ps->sets[si];
        const char* p = ps->p;
        if (!*p) { ps->err = REG_EBRACK; return -1; }
        if (*p == ']' && !first) { ps->p++; break; }
        first = 0;
        if (p[0] == '[' && p[1] == ':') {
            const char* e = strstr(p + 2, ":]");
            if (!e) { ps->err = REG_EBRACK; return -1; }
            if (class_test(p + 2, (size_t)(e - p - 2), 'a') < 0) { ps->err = REG_ECTYPE; return -1; }
            for (int c = 1; c < 256; c++)
                if (class_test(p + 2, (size_t)(e - p - 2), c)) set_add(s, c);
            ps->p = e + 2;
            continue;
        }
        int lo = bracket_char(ps);
        if (lo < 0) return -1;
        if (ps->p[0] == '-' && ps->p[1] && ps->p[1] != ']') {
            ps->p++;
            int hi = bracket_char(ps);
            if (hi < 0) return -1;
            if (hi < lo) { ps->err = REG_ERANGE; return -1; }
            for (int c = lo; c <= hi; c++) set_add(s, c);
        } else set_add(s, lo);
    }
    finish_set(ps, &ps->sets[si], neg);
    return node(ps, N_SET, si, 0, 0);
}

static int class_node(Parser* ps, int word, int neg) {
    int si = new_set(ps);
    if (si < 0) return -1;
    for (int c = 1; c < 256; c++)
        if (word ? isalnum(c) || c == '_' : isspace(c)) set_add(&ps->sets[si], c);
    finish_set(ps, &ps->sets[si], neg);
    return node(ps, N_SET, si, 0, 0);
}

static int parse_alt(Parser* ps);

static int literal(Parser* ps, int c) {
    return node(ps, N_CHAR, ps->icase ? tolower(c) : c, 0, 0);
}

static int parse_escape(Parser* ps) {     /* ps->p at the backslash */
    int c = (unsigned char)ps->p[1];
    if (!c) { ps->err = REG_EESCAPE; return -1; }
    ps->p += 2;
    if (c >= '1' && c <= '9') {
        if (c - '0' > ps->ngroups) { ps->err = REG_ESUBREG; return -1; }
        return node(ps, N_BREF, c - '0', 0, 0);
    }
    switch (c) {
    case 'w': return class_node(ps, 1, 0);
    case 'W': return class_node(ps, 1, 1);
    case 's': return class_node(ps, 0, 0);
    case 'S': return class_node(ps, 0, 1);
    case 'b': return node(ps, N_WB, 0, 0, 0);
    case 'B': return node(ps, N_NWB, 0, 0, 0);
    case '<': return node(ps, N_WBEG, 0, 0, 0);
    case '>': return node(ps, N_WEND, 0, 0, 0);
    }
    return literal(ps, c);
}

static int parse_group(Parser* ps) {      /* after the opening parenthesis */
    int g = ++ps->ngroups;
    ps->depth++;
    int child = parse_alt(ps);
    ps->depth--;
    if (child < 0) return -1;
    if (ps->ere ? *ps->p != ')' : !(ps->p[0] == '\\' && ps->p[1] == ')')) { ps->err = REG_EPAREN; return -1; }
    ps->p += ps->ere ? 1 : 2;
    return node(ps, N_GROUP, child, g, 0);
}

/* at_start: the first item of a branch, where '*' (and '^' in a BRE) has its special meaning. */
static int parse_atom(Parser* ps, int at_start) {
    const char* p = ps->p;
    int c = (unsigned char)*p;
    if (ps->ere) {
        switch (c) {
        case '(': ps->p++; return parse_group(ps);
        case '^': ps->p++; return node(ps, N_BOL, 0, 0, 0);
        case '$': ps->p++; return node(ps, N_EOL, 0, 0, 0);
        case '*': case '+': case '?': case '{':
            if (!at_start) { ps->err = REG_BADRPT; return -1; }
            break;
        }
    } else {
        if (c == '\\' && p[1] == '(') { ps->p += 2; return parse_group(ps); }
        if (c == '\\' && p[1] == '{' && at_start) { ps->err = REG_BADRPT; return -1; }
        if (c == '^' && at_start) { ps->p++; return node(ps, N_BOL, 0, 0, 0); }
        if (c == '$' && (!p[1] || (p[1] == '\\' && (p[2] == ')' || p[2] == '|')))) {
            ps->p++;
            return node(ps, N_EOL, 0, 0, 0);
        }
    }
    if (c == '.') { ps->p++; return node(ps, N_ANY, 0, 0, 0); }
    if (c == '[') { ps->p++; return parse_bracket(ps); }
    if (c == '\\') return parse_escape(ps);
    ps->p++;
    return literal(ps, c);
}

static int parse_count(Parser* ps, int* out) {
    int n = 0, any = 0;
    while (isdigit((unsigned char)*ps->p)) {
        n = n * 10 + (*ps->p++ - '0');
        any = 1;
        if (n > RE_DUP_MAX) { ps->err = REG_BADBR; return 0; }
    }
    *out = n;
    return any;
}

static int parse_quants(Parser* ps, int a) {
    for (;;) {
        const char* p = ps->p;
        int mn, mx;
        if (*p == '*') { ps->p++; mn = 0; mx = -1; }
        else if (ps->ere && *p == '+') { ps->p++; mn = 1; mx = -1; }
        else if (ps->ere && *p == '?') { ps->p++; mn = 0; mx = 1; }
        else if (!ps->ere && p[0] == '\\' && p[1] == '+') { ps->p += 2; mn = 1; mx = -1; }
        else if (!ps->ere && p[0] == '\\' && p[1] == '?') { ps->p += 2; mn = 0; mx = 1; }
        else if (ps->ere ? *p == '{' : p[0] == '\\' && p[1] == '{') {
            ps->p += ps->ere ? 1 : 2;
            if (!parse_count(ps, &mn)) { if (!ps->err) ps->err = REG_BADBR; return -1; }
            mx = mn;
            if (*ps->p == ',') {
                ps->p++;
                if (!parse_count(ps, &mx)) mx = -1;
                if (ps->err) return -1;
            }
            if (ps->ere ? *ps->p != '}' : !(ps->p[0] == '\\' && ps->p[1] == '}')) {
                ps->err = *ps->p ? REG_BADBR : REG_EBRACE;
                return -1;
            }
            ps->p += ps->ere ? 1 : 2;
            if (mx >= 0 && mx < mn) { ps->err = REG_BADBR; return -1; }
        } else return a;
        a = node(ps, N_REP, a, mn, mx);
        if (a < 0) return -1;
    }
}

static int at_branch_end(Parser* ps) {
    const char* p = ps->p;
    if (!*p) return 1;
    if (ps->ere) return *p == '|' || (*p == ')' && ps->depth > 0);
    return p[0] == '\\' && (p[1] == '|' || (p[1] == ')' && ps->depth > 0));
}

static int parse_branch(Parser* ps) {
    int n = -1, at_start = 1;
    while (!at_branch_end(ps)) {
        if (!ps->ere && ps->p[0] == '\\' && ps->p[1] == ')') { ps->err = REG_EPAREN; return -1; }
        int a = parse_atom(ps, at_start);
        if (a < 0) return -1;
        /* in a BRE, '*' right after a leading '^' is literal too */
        at_start = !ps->ere && at_start && ps->nodes[a].type == N_BOL;
        if (!at_start) {
            a = parse_quants(ps, a);
            if (a < 0) return -1;
        }
        n = n < 0 ? a : node(ps, N_CAT, n, a, 0);
        if (n < 0) return -1;
    }
    return n < 0 ? node(ps, N_EMPTY, 0, 0, 0) : n;
}

static int parse_alt(Parser* ps) {
    int n = parse_branch(ps);
    while (n >= 0 && (ps->ere ? *ps->p == '|' : ps->p[0] == '\\' && ps->p[1] == '|')) {
        ps->p += ps->ere ? 1 : 2;
        int m = parse_branch(ps);
        if (m < 0) return -1;
        n = node(ps, N_ALT, n, m, 0);
    }
    return n;
}

static int emit(Parser* ps, int op, int x, int y) {
    if (ps->err) return 0;
    if (ps->ncode == MAX_CODE) { ps->err = REG_ESPACE; return 0; }
    if (ps->ncode == ps->ccap) {
        int cap = ps->ccap ? ps->ccap * 2 : 64;
        Inst* c = realloc(ps->code, (size_t)cap * sizeof *c);
        if (!c) { ps->err = REG_ESPACE; return 0; }
        ps->code = c; ps->ccap = cap;
    }
    ps->code[ps->ncode] = (Inst){op, x, y};
    return ps->ncode++;
}

static void gen(Parser* ps, int ni) {
    if (ps->err) return;
    Node n = ps->nodes[ni];
    switch (n.type) {
    case N_EMPTY: break;
    case N_CHAR: emit(ps, O_CHAR, n.a, 0); break;
    case N_ANY: emit(ps, O_ANY, 0, 0); break;
    case N_SET: emit(ps, O_SET, n.a, 0); break;
    case N_BOL: emit(ps, O_BOL, 0, 0); break;
    case N_EOL: emit(ps, O_EOL, 0, 0); break;
    case N_WB: emit(ps, O_WB, 0, 0); break;
    case N_NWB: emit(ps, O_NWB, 0, 0); break;
    case N_WBEG: emit(ps, O_WBEG, 0, 0); break;
    case N_WEND: emit(ps, O_WEND, 0, 0); break;
    case N_BREF: emit(ps, O_BREF, n.a, 0); break;
    case N_GROUP:
        emit(ps, O_SAVE, 2 * n.b, 0);
        gen(ps, n.a);
        emit(ps, O_SAVE, 2 * n.b + 1, 0);
        break;
    case N_CAT: gen(ps, n.a); gen(ps, n.b); break;
    case N_ALT: {
        int s = emit(ps, O_SPLIT, 0, 0);
        if (ps->err) return;
        ps->code[s].x = ps->ncode;
        gen(ps, n.a);
        int j = emit(ps, O_JMP, 0, 0);
        if (ps->err) return;
        ps->code[s].y = ps->ncode;
        gen(ps, n.b);
        if (!ps->err) ps->code[j].x = ps->ncode;
        break;
    }
    case N_REP: {
        for (int i = 0; i < n.b && !ps->err; i++) gen(ps, n.a);
        if (n.c < 0) {                 /* the loop stops when an iteration matched nothing */
            int top = ps->ncode, s = emit(ps, O_SPLIT, 0, 0), k = ps->nmarks++;
            if (ps->err) return;
            ps->code[s].x = ps->ncode;
            emit(ps, O_MARK, k, 0);
            gen(ps, n.a);
            emit(ps, O_PROG, k, 0);
            emit(ps, O_JMP, top, 0);
            if (!ps->err) ps->code[s].y = ps->ncode;
        } else {
            int first = ps->ncode, count = n.c - n.b;
            int* splits = count ? malloc((size_t)count * sizeof(int)) : 0;
            if (count && !splits) { ps->err = REG_ESPACE; return; }
            for (int i = 0; i < count && !ps->err; i++) {
                splits[i] = emit(ps, O_SPLIT, 0, 0);
                if (!ps->err) ps->code[splits[i]].x = ps->ncode;
                gen(ps, n.a);
            }
            for (int i = 0; i < count && !ps->err; i++) ps->code[splits[i]].y = ps->ncode;
            free(splits);
            (void)first;
        }
        break;
    }
    }
}

int regcomp(regex_t* re, const char* pattern, int cflags) {
    Parser ps;
    memset(&ps, 0, sizeof ps);
    ps.p = pattern;
    ps.ere = (cflags & REG_EXTENDED) != 0;
    ps.icase = (cflags & REG_ICASE) != 0;
    ps.newline = (cflags & REG_NEWLINE) != 0;
    int root = parse_alt(&ps);
    if (!ps.err && *ps.p) ps.err = ps.ere ? REG_EPAREN : REG_BADPAT;   /* a stray ')' */
    if (!ps.err) { gen(&ps, root); emit(&ps, O_MATCH, 0, 0); }
    free(ps.nodes);
    Prog* pr = ps.err ? 0 : malloc(sizeof *pr);
    if (!pr) {
        free(ps.code); free(ps.sets);
        return ps.err ? ps.err : REG_ESPACE;
    }
    pr->code = ps.code; pr->ncode = ps.ncode;
    pr->sets = ps.sets; pr->nsets = ps.nsets;
    pr->ngroups = ps.ngroups; pr->nmarks = ps.nmarks; pr->flags = cflags;
    re->re_nsub = (size_t)ps.ngroups;
    re->__impl = pr;
    return 0;
}

void regfree(regex_t* re) {
    Prog* pr = re->__impl;
    if (!pr) return;
    free(pr->code); free(pr->sets); free(pr);
    re->__impl = 0;
}

typedef struct { int kind, a, b; } Back;   /* kind 0: try pc a at position b; 1: regs[a] was b */

typedef struct {
    const Prog* pr;
    const unsigned char* s;
    int len, eflags, nregs;
    int *regs, *best;
    int bestend;
    Back* stack; int sp, scap;
    long steps;
    int failed;            /* out of memory */
} Run;

#define STEP_LIMIT 20000000L

static int push(Run* r, int kind, int a, int b) {
    if (r->sp == r->scap) {
        int cap = r->scap ? r->scap * 2 : 256;
        Back* n = realloc(r->stack, (size_t)cap * sizeof *n);
        if (!n) { r->failed = 1; return 0; }
        r->stack = n; r->scap = cap;
    }
    r->stack[r->sp++] = (Back){kind, a, b};
    return 1;
}

static int is_word(int c) { return isalnum(c) || c == '_'; }

/* Every way through the program from start; the longest match goes to r->best. */
static void run_from(Run* r, int start) {
    const Prog* pr = r->pr;
    int icase = pr->flags & REG_ICASE, nl = pr->flags & REG_NEWLINE;
    int stop_first = (pr->flags & REG_NOSUB) != 0;
    for (int i = 0; i < r->nregs; i++) r->regs[i] = -1;
    r->regs[0] = start;
    r->sp = 0;
    int pc = 0, pos = start;
    for (;;) {
        if (++r->steps > STEP_LIMIT) return;
        const Inst* in = &pr->code[pc];
        int ok = 1;
        int c = pos < r->len ? r->s[pos] : -1;
        switch (in->op) {
        case O_CHAR:
            ok = c >= 0 && (icase ? tolower(c) : c) == in->x;
            if (ok) pos++, pc++;
            break;
        case O_ANY:
            ok = c >= 0 && !(nl && c == '\n');
            if (ok) pos++, pc++;
            break;
        case O_SET:
            ok = c >= 0 && set_has(&pr->sets[in->x], c);
            if (ok) pos++, pc++;
            break;
        case O_BOL:
            ok = pos == 0 ? !(r->eflags & REG_NOTBOL) : nl && r->s[pos - 1] == '\n';
            pc++;
            break;
        case O_EOL:
            ok = pos == r->len ? !(r->eflags & REG_NOTEOL) : nl && c == '\n';
            pc++;
            break;
        case O_WB: case O_NWB: case O_WBEG: case O_WEND: {
            int before = pos > 0 && is_word(r->s[pos - 1]), after = c >= 0 && is_word(c);
            ok = in->op == O_WB ? before != after : in->op == O_NWB ? before == after
               : in->op == O_WBEG ? !before && after : before && !after;
            pc++;
            break;
        }
        case O_BREF: {
            int so = r->regs[2 * in->x], eo = r->regs[2 * in->x + 1];
            if (so < 0 || eo < 0) { ok = 0; break; }
            int n = eo - so;
            if (pos + n > r->len) { ok = 0; break; }
            for (int i = 0; i < n && ok; i++) {
                int a = r->s[so + i], b = r->s[pos + i];
                ok = icase ? tolower(a) == tolower(b) : a == b;
            }
            if (ok) pos += n, pc++;
            break;
        }
        case O_SAVE: case O_MARK: {
            int slot = in->op == O_SAVE ? in->x : 2 * (pr->ngroups + 1) + in->x;
            if (!push(r, 1, slot, r->regs[slot])) return;
            r->regs[slot] = pos;
            pc++;
            break;
        }
        case O_PROG:
            ok = r->regs[2 * (pr->ngroups + 1) + in->x] != pos;
            pc++;
            break;
        case O_SPLIT:
            if (!push(r, 0, in->y, pos)) return;
            pc = in->x;
            break;
        case O_JMP: pc = in->x; break;
        case O_MATCH:
            if (pos > r->bestend) {
                r->bestend = pos;
                memcpy(r->best, r->regs, (size_t)r->nregs * sizeof(int));
                r->best[1] = pos;
            }
            if (stop_first || pos == r->len) return;
            ok = 0;
            break;
        }
        if (ok) continue;
        for (;;) {                       /* back to the last choice */
            if (!r->sp) return;
            Back b = r->stack[--r->sp];
            if (b.kind) { r->regs[b.a] = b.b; continue; }
            pc = b.a;
            pos = b.b;
            break;
        }
    }
}

int regexec(const regex_t* re, const char* s, size_t nmatch, regmatch_t pm[], int eflags) {
    const Prog* pr = re->__impl;
    if (!pr) return REG_BADPAT;
    Run r;
    memset(&r, 0, sizeof r);
    r.pr = pr;
    r.s = (const unsigned char*)s;
    r.len = (int)strlen(s);
    r.eflags = eflags;
    r.nregs = 2 * (pr->ngroups + 1) + pr->nmarks;
    r.regs = malloc((size_t)r.nregs * 2 * sizeof(int));
    if (!r.regs) return REG_ESPACE;
    r.best = r.regs + r.nregs;
    r.bestend = -1;
    int anchored = pr->code[0].op == O_BOL && !(pr->flags & REG_NEWLINE);
    int lead = pr->code[0].op == O_CHAR && !(pr->flags & REG_ICASE) ? pr->code[0].x : -1;
    for (int start = 0; start <= r.len && r.bestend < 0 && !r.failed; start++) {
        if (anchored && start > 0) break;
        if (lead >= 0) {
            const char* q = memchr(s + start, lead, (size_t)(r.len - start));
            if (!q) break;
            start = (int)(q - s);
        }
        run_from(&r, start);
        if (r.steps > STEP_LIMIT) break;
    }
    free(r.stack);
    int found = r.bestend >= 0;
    if (r.failed && !found) { free(r.regs); return REG_ESPACE; }
    if (found && !(pr->flags & REG_NOSUB))
        for (size_t i = 0; i < nmatch; i++) {
            int so = -1, eo = -1;
            if (i <= (size_t)pr->ngroups) { so = r.best[2 * i]; eo = r.best[2 * i + 1]; }
            if (so < 0 || eo < 0) so = eo = -1;
            pm[i].rm_so = so;
            pm[i].rm_eo = eo;
        }
    free(r.regs);
    return found ? 0 : REG_NOMATCH;
}

size_t regerror(int err, const regex_t* re, char* buf, size_t size) {
    (void)re;
    static const char* const msg[] = {
        "Success", "No match", "Invalid regular expression", "Invalid collation character",
        "Invalid character class name", "Trailing backslash", "Invalid back reference",
        "Unmatched [ or [^", "Unmatched ( or \\(", "Unmatched \\{", "Invalid content of \\{\\}",
        "Invalid range end", "Memory exhausted", "Invalid preceding regular expression",
    };
    const char* m = err >= 0 && err < (int)(sizeof msg / sizeof msg[0]) ? msg[err] : "Unknown error";
    size_t n = strlen(m) + 1;
    if (size) {
        size_t k = n < size ? n : size;
        memcpy(buf, m, k - 1);
        buf[k - 1] = 0;
    }
    return n;
}
