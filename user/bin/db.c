/* db: a small source-level debugger built on ptrace(3).
 *
 *   db [-q] PROGRAM [ARGS...]     debug PROGRAM (start it with "run")
 *   db [-q] -p PID [PROGRAM]      attach to a running process
 *
 * Symbols come from the ELF symbol table; file and line information and local
 * variables come from the stabs that "tcc -g" writes. A program without stabs (one gcc
 * built with -g) gets its file and line information from the DWARF line table
 * (.debug_line, versions 2 to 5), and its functions from the symbol table; it has no
 * local variables. Commands are read from
 * standard input, one per line, so a script can be piped in. Type "help".
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ptrace.h>
#include <sys/wait.h>

/* ---- ELF and stabs layouts ---------------------------------------------- */

/* the ELF class of the programs db debugs: 32-bit on ARMv7, 64-bit elsewhere */
#if UINTPTR_MAX == 0xffffffffu
#define ELF_CLASS 1
typedef uint32_t Addr;
#else
#define ELF_CLASS 2
typedef uint64_t Addr;
#endif

typedef struct {
    unsigned char ident[16];
    uint16_t type, machine;
    uint32_t version;
    Addr entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} Ehdr;

typedef struct {
    uint32_t name, type;
    Addr flags, addr, offset, size;
    uint32_t link, info;
    Addr addralign, entsize;
} Shdr;

#if ELF_CLASS == 1
typedef struct {
    uint32_t name;
    uint32_t value, size;
    unsigned char info, other;
    uint16_t shndx;
} Sym;
#else
typedef struct {
    uint32_t name;
    unsigned char info, other;
    uint16_t shndx;
    uint64_t value, size;
} Sym;
#endif

typedef struct {
    uint32_t strx;
    uint8_t type, other;
    uint16_t desc;
    uint32_t value;
} Stab;

enum { SHT_SYMTAB = 2, STT_OBJECT = 1, STT_FUNC = 2 };
enum { N_GSYM = 0x20, N_FUN = 0x24, N_STSYM = 0x26, N_LCSYM = 0x28, N_RSYM = 0x40,
       N_SLINE = 0x44, N_SO = 0x64, N_LSYM = 0x80, N_SOL = 0x84, N_PSYM = 0xa0 };

/* ---- architecture -------------------------------------------------------- */

#if defined(__x86_64__)
#define PC(r) ((r).rip)
#define SP(r) ((r).rsp)
#define FP(r) ((r).rbp)
#define RET(r) ((r).rax)
#define BP_SIZE 1
#define BP_INSN 0xccull
#define BP_PC_AFTER 1 /* int3 leaves the pc after the instruction */
#define LR(r) ((r).rbp) /* unused */
static const char* const k_regnames[] = { "r15", "r14", "r13", "r12", "r11", "r10", "r9", "r8",
                                          "rbp", "rdi", "rsi", "rdx", "rcx", "rbx", "rax",
                                          "rip", "rflags", "rsp" };
#define NREGS 18
static uint64_t* reg_slot(mos_regs* r, int i) { return &((uint64_t*)r)[i]; }
#elif defined(__aarch64__)
#define PC(r) ((r).pc)
#define SP(r) ((r).sp)
#define FP(r) ((r).x[29])
#define RET(r) ((r).x[0])
#define LR(r) ((r).x[30])
#define BP_SIZE 4
#define BP_INSN 0xd4200000ull /* brk #0 */
#define BP_PC_AFTER 0
static const char* const k_regnames[] = {
    "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
    "x14", "x15", "x16", "x17", "x18", "x19", "x20", "x21", "x22", "x23", "x24", "x25", "x26",
    "x27", "x28", "x29", "x30", "sp", "pc", "pstate" };
#define NREGS 34
static uint64_t* reg_slot(mos_regs* r, int i) {
    if (i < 31) return &r->x[i];
    return i == 31 ? &r->sp : i == 32 ? &r->pc : &r->pstate;
}
#elif defined(__arm__)
#define PC(x) ((x).r[15])
#define SP(x) ((x).r[13])
#define FP(x) ((x).r[11])
#define RET(x) ((x).r[0])
#define LR(x) ((x).r[14])
#define BP_SIZE 4
#define BP_INSN 0xe1200070ull /* bkpt #0 */
#define BP_PC_AFTER 0
#define SOFT_STEP 1 /* no hardware single-step: breakpoints at the possible next instructions */
static const char* const k_regnames[] = {
    "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r11", "r12",
    "sp", "lr", "pc", "cpsr" };
#define NREGS 17
/* the registers are 32 bits: one 64-bit slot per read or write, copied back by sync_slot */
static uint64_t g_slots[NREGS];
static uint64_t* reg_slot(mos_regs* r, int i) {
    g_slots[i] = i < 16 ? r->r[i] : r->cpsr;
    return &g_slots[i];
}
static void sync_slot(mos_regs* r, int i) {
    if (i < 16) r->r[i] = (uint32_t)g_slots[i];
    else r->cpsr = (uint32_t)g_slots[i];
}
#else
#error "db: unsupported architecture"
#endif

#ifndef SOFT_STEP
static void sync_slot(mos_regs* r, int i) { (void)r, (void)i; }
#endif
#define WORD ((uint64_t)sizeof(long)) /* the size of a ptrace word and of a saved register */

/* ---- program information ------------------------------------------------- */

typedef struct { uint64_t addr, size; char* name; int func; } Symbol;
typedef struct { uint64_t addr; int line, file, func; } Line;
typedef struct { char* name; uint64_t lo, hi; int file, line, first_var, nvars; } Func;
typedef struct { char* name; char* type; int kind; long value; } Var; /* kind: N_LSYM/N_PSYM/... */

static Symbol* g_syms;
static int g_nsyms;
static Line* g_lines;
static int g_nlines;
static Func* g_funcs;
static int g_nfuncs;
static Var* g_vars;
static int g_nvars;
static char** g_files;
static int g_nfiles;
static Var* g_globals;
static int g_nglobals;
static int g_pie;          /* the program is position-independent */
static uint64_t g_bias;    /* added to every link-time address in the tables */

static void* grow(void* p, int n, int* cap, size_t size) {
    if (n < *cap) return p;
    *cap = *cap ? *cap * 2 : 64;
    p = realloc(p, (size_t)*cap * size);
    if (!p) { fprintf(stderr, "db: out of memory\n"); exit(1); }
    return p;
}

static int add_file(const char* dir, const char* name) {
    char buf[512];
    if (name[0] == '/' || !dir || !dir[0]) snprintf(buf, sizeof buf, "%s", name);
    else snprintf(buf, sizeof buf, "%s%s", dir, name);
    for (int i = 0; i < g_nfiles; i++)
        if (!strcmp(g_files[i], buf)) return i;
    static int cap;
    g_files = grow(g_files, g_nfiles, &cap, sizeof *g_files);
    g_files[g_nfiles] = strdup(buf);
    return g_nfiles++;
}

static const char* base_name(const char* p) {
    const char* s = strrchr(p, '/');
    return s ? s + 1 : p;
}

static int cmp_sym(const void* a, const void* b) {
    const Symbol *x = a, *y = b;
    return x->addr < y->addr ? -1 : x->addr > y->addr;
}

static int cmp_line(const void* a, const void* b) {
    const Line *x = a, *y = b;
    return x->addr < y->addr ? -1 : x->addr > y->addr;
}

static char* stab_name(const char* s) { /* "name:F1" -> "name" */
    const char* c = strchr(s, ':');
    size_t n = c ? (size_t)(c - s) : strlen(s);
    char* r = malloc(n + 1);
    memcpy(r, s, n);
    r[n] = 0;
    return r;
}

static void load_stabs(const unsigned char* img, size_t len, const Shdr* stab, const Shdr* str) {
    if (stab->offset + stab->size > len || str->offset + str->size > len) return;
    const Stab* st = (const Stab*)(img + stab->offset);
    size_t n = stab->size / sizeof(Stab);
    const char* strs = (const char*)img + str->offset;
    char dir[256] = "";
    int file = -1, sofile = -1, func = -1;
    static int lcap, fcap, vcap, gcap;
    for (size_t i = 0; i < n; i++) {
        const char* s = st[i].strx < str->size ? strs + st[i].strx : "";
        switch (st[i].type) {
        case N_SO:
            if (!s[0]) { file = sofile = -1; func = -1; break; }
            if (s[strlen(s) - 1] == '/') { snprintf(dir, sizeof dir, "%s", s); break; }
            file = sofile = add_file(dir, s);
            break;
        case N_SOL:
            if (s[0]) file = add_file(dir, s);
            break;
        case N_FUN:
            if (!s[0]) { /* end of a function: n_value is its size */
                if (func >= 0) g_funcs[func].hi = g_funcs[func].lo + st[i].value;
                break;
            }
            g_funcs = grow(g_funcs, g_nfuncs, &fcap, sizeof *g_funcs);
            func = g_nfuncs++;
            g_funcs[func] = (Func){ stab_name(s), st[i].value, st[i].value, file >= 0 ? file : sofile,
                                    st[i].desc, g_nvars, 0 };
            if (func > 0 && g_funcs[func - 1].hi == g_funcs[func - 1].lo)
                g_funcs[func - 1].hi = st[i].value;
            break;
        case N_SLINE:
            if (func < 0) break;
            g_lines = grow(g_lines, g_nlines, &lcap, sizeof *g_lines);
            g_lines[g_nlines++] = (Line){ g_funcs[func].lo + st[i].value, st[i].desc, file, func };
            break;
        case N_LSYM: case N_PSYM: case N_RSYM:
            if (func < 0 || !strchr(s, ':')) break; /* type definitions outside functions */
            {
                const char* t = strchr(s, ':') + 1;
                if (*t == 't' || *t == 'T') break; /* a local typedef or tag */
                g_vars = grow(g_vars, g_nvars, &vcap, sizeof *g_vars);
                g_vars[g_nvars++] = (Var){ stab_name(s), strdup(t), st[i].type, (int32_t)st[i].value };
                g_funcs[func].nvars++;
            }
            break;
        case N_GSYM: case N_STSYM: case N_LCSYM:
            if (!strchr(s, ':')) break;
            g_globals = grow(g_globals, g_nglobals, &gcap, sizeof *g_globals);
            g_globals[g_nglobals++] = (Var){ stab_name(s), strdup(strchr(s, ':') + 1), st[i].type,
                                             (long)st[i].value };
            break;
        }
    }
    qsort(g_lines, (size_t)g_nlines, sizeof *g_lines, cmp_line);
}

/* ---- DWARF line tables (gcc -g) ------------------------------------------ */

typedef struct { const unsigned char *p, *end; int bad; } Rd;

static uint64_t rd_n(Rd* r, int n) {
    if (r->end - r->p < n) { r->bad = 1; r->p = r->end; return 0; }
    uint64_t v = 0;
    for (int i = 0; i < n; i++) v |= (uint64_t)r->p[i] << (8 * i);
    r->p += n;
    return v;
}

static uint64_t rd_uleb(Rd* r) {
    uint64_t v = 0;
    for (int sh = 0; r->p < r->end; sh += 7) {
        unsigned char b = *r->p++;
        if (sh < 64) v |= (uint64_t)(b & 0x7f) << sh;
        if (!(b & 0x80)) return v;
    }
    r->bad = 1;
    return v;
}

static int64_t rd_sleb(Rd* r) {
    int64_t v = 0;
    int sh = 0;
    unsigned char b = 0x80;
    while (r->p < r->end && (b & 0x80)) {
        b = *r->p++;
        if (sh < 64) v |= (int64_t)(b & 0x7f) << sh;
        sh += 7;
    }
    if (b & 0x80) r->bad = 1;
    else if (sh < 64 && (b & 0x40)) v |= -((int64_t)1 << sh);
    return v;
}

static const char* rd_str(Rd* r) {
    const char* s = (const char*)r->p;
    while (r->p < r->end && *r->p) r->p++;
    if (r->p >= r->end) { r->bad = 1; return ""; }
    r->p++;
    return s;
}

typedef struct { const unsigned char* p; size_t n; } Sect;

static const char* sect_str(const Sect* s, uint64_t off) {
    if (!s->p || off >= s->n || !memchr(s->p + off, 0, s->n - off)) return "";
    return (const char*)s->p + off;
}

/* one attribute of a v5 directory or file entry: a string, a number, or skipped */
static void rd_form(Rd* r, uint64_t form, int off64, const Sect* str, const Sect* lstr,
                    const char** s, uint64_t* v) {
    *s = NULL;
    *v = 0;
    switch (form) {
    case 0x08: *s = rd_str(r); break;                                  /* string */
    case 0x0e: *s = sect_str(str, rd_n(r, off64 ? 8 : 4)); break;      /* strp */
    case 0x1f: *s = sect_str(lstr, rd_n(r, off64 ? 8 : 4)); break;     /* line_strp */
    case 0x0b: *v = rd_n(r, 1); break;                                 /* data1 */
    case 0x05: *v = rd_n(r, 2); break;                                 /* data2 */
    case 0x06: *v = rd_n(r, 4); break;                                 /* data4 */
    case 0x07: *v = rd_n(r, 8); break;                                 /* data8 */
    case 0x1e: rd_n(r, 8); rd_n(r, 8); break;                          /* data16 (MD5) */
    case 0x0f: *v = rd_uleb(r); break;                                 /* udata */
    case 0x09: { uint64_t n = rd_uleb(r);                              /* block */
        if ((uint64_t)(r->end - r->p) < n) r->bad = 1; else r->p += n; break; }
    default: r->bad = 1;
    }
}

typedef struct { uint64_t addr; int line, file; } Row;

static Row* g_rows;
static int g_nrows, g_rowcap;

static void add_row(uint64_t addr, int line, int file) {
    if (file < 0 || line <= 0) return;
    if (g_nrows && g_rows[g_nrows - 1].addr == addr) { /* the last row at an address wins */
        g_rows[g_nrows - 1] = (Row){ addr, line, file };
        return;
    }
    g_rows = grow(g_rows, g_nrows, &g_rowcap, sizeof *g_rows);
    g_rows[g_nrows++] = (Row){ addr, line, file };
}

/* a file's name: dir is a directory name or NULL */
static int dwarf_file(const char* dir, const char* name) {
    char d[400];
    if (!name || !name[0]) return -1;
    if (!dir || !dir[0] || name[0] == '/') return add_file(NULL, name);
    snprintf(d, sizeof d, "%s/", dir);
    return add_file(d, name);
}

/* every unit of .debug_line: its rows (address, file, line) go to g_rows */
static void load_dwarf_lines(const Sect* line, const Sect* str, const Sect* lstr) {
    Rd all = { line->p, line->p + line->n, 0 };
    while (all.p < all.end && !all.bad) {
        uint64_t ulen = rd_n(&all, 4);
        int off64 = 0;
        if (ulen == 0xffffffffull) { ulen = rd_n(&all, 8); off64 = 1; }
        if (all.bad || ulen > (uint64_t)(all.end - all.p)) return;
        Rd r = { all.p, all.p + ulen, 0 };
        all.p += ulen;
        int ver = (int)rd_n(&r, 2);
        if (ver < 2 || ver > 5) continue;
        int asize = 8;
        if (ver >= 5) { asize = (int)rd_n(&r, 1); rd_n(&r, 1); }
        uint64_t hlen = rd_n(&r, off64 ? 8 : 4);
        if (hlen > (uint64_t)(r.end - r.p)) continue;
        const unsigned char* prog = r.p + hlen;
        int min_inst = (int)rd_n(&r, 1);
        if (ver >= 4) rd_n(&r, 1); /* maximum operations per instruction: 1 on these machines */
        int def_stmt = (int)rd_n(&r, 1);
        int line_base = (int)(signed char)rd_n(&r, 1);
        int line_range = (int)rd_n(&r, 1);
        int op_base = (int)rd_n(&r, 1);
        unsigned char oplen[256] = {0};
        for (int i = 1; i < op_base; i++) oplen[i] = (unsigned char)rd_n(&r, 1);
        if (r.bad || !line_range) continue;
        /* directories and files: our numbers in g_files */
        const char* dirs[256];
        int ndirs = 0;
        int files[512];
        int nfiles = 0;
        if (ver < 5) {
            dirs[ndirs++] = NULL; /* 0: the compilation directory (relative names stay so) */
            files[nfiles++] = -1; /* files count from 1 */
            for (;;) {
                const char* d = rd_str(&r);
                if (r.bad || !d[0]) break;
                if (ndirs < 256) dirs[ndirs++] = d;
            }
            for (;;) {
                const char* f = rd_str(&r);
                if (r.bad || !f[0]) break;
                uint64_t di = rd_uleb(&r);
                rd_uleb(&r);
                rd_uleb(&r);
                if (nfiles < 512) files[nfiles++] = dwarf_file(di < (uint64_t)ndirs ? dirs[di] : NULL, f);
            }
        } else {
            for (int pass = 0; pass < 2 && !r.bad; pass++) { /* directories, then files */
                int nfmt = (int)rd_n(&r, 1);
                uint64_t fmt[16][2];
                for (int i = 0; i < nfmt; i++) {
                    uint64_t ct = rd_uleb(&r), fo = rd_uleb(&r);
                    if (i < 16) { fmt[i][0] = ct; fmt[i][1] = fo; }
                }
                if (nfmt > 16) { r.bad = 1; break; }
                uint64_t n = rd_uleb(&r);
                for (uint64_t k = 0; k < n && !r.bad; k++) {
                    const char* path = NULL;
                    uint64_t di = 0;
                    for (int i = 0; i < nfmt; i++) {
                        const char* s;
                        uint64_t v;
                        rd_form(&r, fmt[i][1], off64, str, lstr, &s, &v);
                        if (fmt[i][0] == 1) path = s;      /* DW_LNCT_path */
                        else if (fmt[i][0] == 2) di = v;   /* DW_LNCT_directory_index */
                    }
                    if (!pass) {
                        if (ndirs < 256) dirs[ndirs++] = path;
                    } else if (nfiles < 512) {
                        /* directory 0 is the compilation directory: keep names relative to it */
                        files[nfiles++] = dwarf_file(di && di < (uint64_t)ndirs ? dirs[di] : NULL, path);
                    }
                }
            }
        }
        if (r.bad) continue;
        /* the line number program */
        r.p = prog;
        uint64_t addr = 0;
        int file = 1, ln = 1, stmt = def_stmt;
        /* a sequence counts from its DW_LNE_set_address on; the linker sets the address of a
           discarded function's sequence to 0 (or -1, -2), which would overlap real code */
        int live = 0;
        while (r.p < r.end && !r.bad) {
            int op = *r.p++;
            if (op >= op_base) {
                int adj = op - op_base;
                addr += (uint64_t)(adj / line_range) * (uint64_t)min_inst;
                ln += line_base + adj % line_range;
                if (stmt && live) add_row(addr, ln, file >= 0 && file < nfiles ? files[file] : -1);
                continue;
            }
            switch (op) {
            case 0: {
                uint64_t n = rd_uleb(&r);
                if (!n || n > (uint64_t)(r.end - r.p)) { r.bad = 1; break; }
                const unsigned char* next = r.p + n;
                int sub = *r.p++;
                if (sub == 1) { /* end of a sequence (functions end where their symbols say) */
                    addr = 0;
                    file = 1;
                    ln = 1;
                    stmt = def_stmt;
                    live = 0;
                } else if (sub == 2) {
                    addr = rd_n(&r, asize);
                    live = addr && addr < (uint64_t)-2;
                }
                r.p = next;
                break;
            }
            case 1: if (stmt && live) add_row(addr, ln, file >= 0 && file < nfiles ? files[file] : -1); break;
            case 2: addr += rd_uleb(&r) * (uint64_t)min_inst; break;
            case 3: ln += (int)rd_sleb(&r); break;
            case 4: file = (int)rd_uleb(&r); break;
            case 6: stmt = !stmt; break;
            case 8: addr += (uint64_t)((255 - op_base) / line_range) * (uint64_t)min_inst; break;
            case 9: addr += rd_n(&r, 2); break;
            default:
                for (int i = 0; i < oplen[op]; i++) rd_uleb(&r);
            }
        }
    }
}

static int cmp_row(const void* a, const void* b) {
    const Row *x = a, *y = b;
    return x->addr < y->addr ? -1 : x->addr > y->addr;
}

/* no stabs: functions from the symbol table, lines from the rows inside them */
static void dwarf_tables(void) {
    qsort(g_rows, (size_t)g_nrows, sizeof *g_rows, cmp_row);
    static int fcap, lcap;
    for (int i = 0; i < g_nsyms; i++) {
        const Symbol* s = &g_syms[i];
        if (!s->func || (g_nfuncs && g_funcs[g_nfuncs - 1].lo == s->addr)) continue;
        uint64_t hi = s->addr + s->size;
        if (!s->size) /* no size: up to the next function */
            for (int k = i + 1; k < g_nsyms; k++)
                if (g_syms[k].func && g_syms[k].addr > s->addr) { hi = g_syms[k].addr; break; }
        if (hi <= s->addr) continue;
        /* the first row at or after the entry */
        int lo = 0, top = g_nrows;
        while (lo < top) {
            int mid = (lo + top) / 2;
            if (g_rows[mid].addr < s->addr) lo = mid + 1; else top = mid;
        }
        if (lo >= g_nrows || g_rows[lo].addr >= hi) continue; /* no line information */
        g_funcs = grow(g_funcs, g_nfuncs, &fcap, sizeof *g_funcs);
        int f = g_nfuncs++;
        g_funcs[f] = (Func){ s->name, s->addr, hi, g_rows[lo].file, g_rows[lo].line, g_nvars, 0 };
        for (int k = lo; k < g_nrows && g_rows[k].addr < hi; k++) {
            g_lines = grow(g_lines, g_nlines, &lcap, sizeof *g_lines);
            g_lines[g_nlines++] = (Line){ g_rows[k].addr, g_rows[k].line, g_rows[k].file, f };
        }
    }
    free(g_rows);
    g_rows = NULL;
    g_nrows = 0;
    qsort(g_lines, (size_t)g_nlines, sizeof *g_lines, cmp_line);
}

static const Symbol* sym_named(const char* name);

static int load_program(const char* path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    off_t len = lseek(fd, 0, SEEK_END);
    unsigned char* img = len > 0 ? malloc((size_t)len) : NULL;
    off_t got = 0;
    if (img && lseek(fd, 0, SEEK_SET) == 0)
        while (got < len) { /* read may return less than asked */
            ssize_t r = read(fd, img + got, (size_t)(len - got));
            if (r <= 0) break;
            got += r;
        }
    if (!img || got != len) {
        close(fd);
        free(img);
        return -1;
    }
    close(fd);
    const Ehdr* eh = (const Ehdr*)img;
    if (len < (off_t)sizeof *eh || memcmp(eh->ident, "\177ELF", 4) || eh->ident[4] != ELF_CLASS ||
        eh->shoff + (uint64_t)eh->shnum * sizeof(Shdr) > (uint64_t)len) {
        free(img);
        return -1;
    }
    g_pie = eh->type == 3; /* ET_DYN: a static PIE, loaded at a random base */
    const Shdr* sh = (const Shdr*)(img + eh->shoff);
    const char* shstr = eh->shstrndx < eh->shnum ? (const char*)img + sh[eh->shstrndx].offset : "";
    static int scap;
    Sect dline = {0}, dstr = {0}, dlstr = {0};
    for (int i = 0; i < eh->shnum; i++) {
        const char* nm = shstr + sh[i].name;
        if (sh[i].offset + sh[i].size <= (uint64_t)len && sh[i].type != 8 /* SHT_NOBITS */) {
            Sect s = { img + sh[i].offset, (size_t)sh[i].size };
            if (!strcmp(nm, ".debug_line")) dline = s;
            else if (!strcmp(nm, ".debug_str")) dstr = s;
            else if (!strcmp(nm, ".debug_line_str")) dlstr = s;
        }
        if (sh[i].type == SHT_SYMTAB && sh[i].link < eh->shnum) {
            const Sym* sy = (const Sym*)(img + sh[i].offset);
            const char* strs = (const char*)img + sh[sh[i].link].offset;
            size_t n = sh[i].size / sizeof(Sym);
            for (size_t k = 0; k < n; k++) {
                int type = sy[k].info & 15;
                if ((type != STT_FUNC && type != STT_OBJECT) || !sy[k].shndx || !sy[k].name) continue;
                g_syms = grow(g_syms, g_nsyms, &scap, sizeof *g_syms);
                g_syms[g_nsyms++] = (Symbol){ sy[k].value, sy[k].size, strdup(strs + sy[k].name),
                                              type == STT_FUNC };
            }
        } else if (!strcmp(nm, ".stab") && sh[i].link < eh->shnum) {
            const Shdr* str = &sh[sh[i].link];
            if (strcmp(shstr + str->name, ".stabstr"))
                for (int k = 0; k < eh->shnum; k++)
                    if (!strcmp(shstr + sh[k].name, ".stabstr")) str = &sh[k];
            load_stabs(img, (size_t)len, &sh[i], str);
        }
    }
    qsort(g_syms, (size_t)g_nsyms, sizeof *g_syms, cmp_sym);
    if (!g_nfuncs && dline.p) {
        load_dwarf_lines(&dline, &dstr, &dlstr);
        dwarf_tables();
    }
    for (int f = 0; f < g_nfuncs; f++) { /* stabs give no end to the last function of a file */
        const Symbol* s = sym_named(g_funcs[f].name);
        if (s && s->addr == g_funcs[f].lo && s->size) g_funcs[f].hi = s->addr + s->size;
    }
    free(img);
    return 0;
}

static const Symbol* sym_at(uint64_t addr) {
    const Symbol* best = NULL;
    for (int i = 0; i < g_nsyms && g_syms[i].addr <= addr; i++)
        if (g_syms[i].func) best = &g_syms[i];
    if (best && best->size && addr >= best->addr + best->size) return NULL;
    return best;
}

static const Symbol* sym_named(const char* name) {
    for (int i = 0; i < g_nsyms; i++)
        if (!strcmp(g_syms[i].name, name)) return &g_syms[i];
    return NULL;
}

static int func_at(uint64_t addr) {
    for (int i = 0; i < g_nfuncs; i++)
        if (addr >= g_funcs[i].lo && addr < g_funcs[i].hi) return i;
    return -1;
}

static int func_named(const char* name) {
    for (int i = 0; i < g_nfuncs; i++)
        if (!strcmp(g_funcs[i].name, name)) return i;
    return -1;
}

static const Line* line_at(uint64_t addr) { /* the line entry that covers addr */
    int f = func_at(addr);
    if (f < 0) return NULL;
    int lo = 0, top = g_nlines; /* the first entry after addr */
    while (lo < top) {
        int mid = (lo + top) / 2;
        if (g_lines[mid].addr <= addr) lo = mid + 1; else top = mid;
    }
    for (int i = lo - 1; i >= 0 && g_lines[i].addr >= g_funcs[f].lo; i--)
        if (g_lines[i].func == f) return &g_lines[i];
    return NULL;
}

static int is_line_start(uint64_t addr) {
    for (int i = 0; i < g_nlines; i++)
        if (g_lines[i].addr == addr) return 1;
    return 0;
}

static uint64_t func_body(int f) { /* the first line of a function, after its prologue */
    uint64_t first = 0; /* tcc gives the line of the opening brace to the entry address itself */
    for (int i = 0; i < g_nlines; i++) {
        if (g_lines[i].func != f) continue;
        if (g_lines[i].addr > g_funcs[f].lo) return g_lines[i].addr;
        if (!first) first = g_lines[i].addr;
    }
    return first ? first : g_funcs[f].lo;
}

static int find_file(const char* name) {
    for (int i = 0; i < g_nfiles; i++)
        if (!strcmp(g_files[i], name) || !strcmp(base_name(g_files[i]), base_name(name))) return i;
    return -1;
}

static uint64_t line_addr(int file, int line, int* found) { /* lowest address of the line, or a later one */
    uint64_t best = 0;
    int bestline = 0;
    for (int i = 0; i < g_nlines; i++) {
        const Line* l = &g_lines[i];
        if (file >= 0 && l->file != file) continue;
        if (l->line < line) continue;
        if (!best || l->line < bestline || (l->line == bestline && l->addr < best)) {
            best = l->addr;
            bestline = l->line;
        }
    }
    *found = bestline;
    return best;
}

/* ---- the process ----------------------------------------------------------- */

static pid_t g_pid;
static int g_attached;      /* attached with -p rather than started */
static int g_pending_sig;   /* passed on with the next resume */
static mos_regs g_regs;
static char* g_prog;
static char** g_args;
static int g_quiet;

/* temp: 0 a breakpoint, 1 db's own (stepping over a call, finish), 2 a tbreak */
typedef struct { uint64_t addr; int id, temp, enabled, inserted; uint64_t saved; char* cond; } Breakpoint;
static Breakpoint g_bps[64];
static int g_nbps, g_next_bp = 1;

/* hardware watchpoints (PTRACE_SETWATCH), one per slot; numbered with the breakpoints */
typedef struct { int id, type; uint64_t addr, len, old; char expr[64]; } Watch;
static Watch g_watch[MOS_WATCH_SLOTS];
static int g_nwatch;

static int peek(uint64_t addr, uint64_t* out) {
    errno = 0;
    long v = ptrace(PTRACE_PEEKDATA, g_pid, (void*)addr, NULL);
    if (errno) return -1;
    *out = (uint64_t)v;
    return 0;
}

static int poke(uint64_t addr, uint64_t v) {
    return (int)ptrace(PTRACE_POKEDATA, g_pid, (void*)addr, (void*)v);
}

static int get_regs(void) { return (int)ptrace(PTRACE_GETREGS, g_pid, NULL, &g_regs); }
static int set_regs(void) { return (int)ptrace(PTRACE_SETREGS, g_pid, NULL, &g_regs); }

static int insert_bp(Breakpoint* b) {
    uint64_t base = b->addr & ~(WORD - 1), w;
    int shift = (int)(b->addr - base) * 8;
    uint64_t mask = (BP_SIZE == 8 ? ~0ull : ((1ull << (BP_SIZE * 8)) - 1)) << shift;
    if (peek(base, &w) < 0) return -1;
    b->saved = (w & mask) >> shift;
    if (poke(base, (w & ~mask) | (BP_INSN << shift)) < 0) return -1;
    b->inserted = 1;
    return 0;
}

static void remove_bp(Breakpoint* b) {
    uint64_t base = b->addr & ~(WORD - 1), w;
    int shift = (int)(b->addr - base) * 8;
    uint64_t mask = (BP_SIZE == 8 ? ~0ull : ((1ull << (BP_SIZE * 8)) - 1)) << shift;
    if (!b->inserted || peek(base, &w) < 0) return;
    poke(base, (w & ~mask) | (b->saved << shift));
    b->inserted = 0;
}

static void insert_all(void) {
    for (int i = 0; i < g_nbps; i++)
        if (g_bps[i].enabled && insert_bp(&g_bps[i]) < 0)
            printf("Cannot insert breakpoint %d at 0x%lx\n", g_bps[i].id, (unsigned long)g_bps[i].addr);
}

static void remove_all(void) {
    for (int i = g_nbps - 1; i >= 0; i--) remove_bp(&g_bps[i]);
}

static Breakpoint* bp_at(uint64_t addr) {
    for (int i = 0; i < g_nbps; i++)
        if (g_bps[i].addr == addr && g_bps[i].enabled) return &g_bps[i];
    return NULL;
}

static void delete_bp_index(int i) {
    free(g_bps[i].cond);
    memmove(&g_bps[i], &g_bps[i + 1], (size_t)(g_nbps - i - 1) * sizeof *g_bps);
    g_nbps--;
}

static void clear_internal(void) {
    for (int i = 0; i < g_nbps; i++)
        if (g_bps[i].temp == 1) delete_bp_index(i--);
}

static void describe(uint64_t pc, int with_addr) {
    const Line* l = line_at(pc);
    const Symbol* s = sym_at(pc);
    if (with_addr || !l) printf("0x%lx", (unsigned long)pc);
    if (l) printf("%s%s () at %s:%d", with_addr || !l ? " in " : "", g_funcs[l->func].name,
                  base_name(g_files[l->file]), l->line);
    else if (s) printf(" in %s+%lu", s->name, (unsigned long)(pc - s->addr));
}

static void show_source_line(const char* path, int line);

static void show_stop(void) {
    const Line* l = line_at(PC(g_regs));
    if (l && l->file >= 0) {
        if (!(l->addr == PC(g_regs))) printf("0x%lx\t", (unsigned long)PC(g_regs));
        show_source_line(g_files[l->file], l->line);
    } else {
        describe(PC(g_regs), 1);
        printf("\n");
    }
}

/* the process ended: its watchpoints are deleted (they were on its addresses) */
static void drop_watches(void) {
    for (int i = 0; i < MOS_WATCH_SLOTS; i++)
        if (g_watch[i].id) printf("Watchpoint %d deleted.\n", g_watch[i].id);
    memset(g_watch, 0, sizeof g_watch);
    g_nwatch = 0;
}

/* waits for the process to stop or end: 1 stopped (g_regs read), 0 gone */
static int wait_stop(int* sig) {
    int st;
    for (;;) {
        pid_t r = waitpid(g_pid, &st, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            printf("[process %d is gone]\n", g_pid);
            g_pid = 0;
            return 0;
        }
        if (WIFEXITED(st)) {
            printf("[process %d exited with code %d]\n", g_pid, WEXITSTATUS(st));
            drop_watches();
            g_pid = 0;
            return 0;
        }
        if (WIFSIGNALED(st)) {
            printf("[process %d killed by %s]\n", g_pid, strsignal_name(WTERMSIG(st)));
            drop_watches();
            g_pid = 0;
            return 0;
        }
        if (WIFSTOPPED(st)) {
            *sig = WSTOPSIG(st);
            get_regs();
            return 1;
        }
    }
}

#ifdef SOFT_STEP
static int read_mem(uint64_t addr, void* buf, size_t n);

/* the register an ARM instruction reads (the pc reads 8 bytes ahead) */
static uint64_t arm_reg(int n) { return n == 15 ? PC(g_regs) + 8 : g_regs.r[n]; }

/* the places an ARM instruction may continue at: the next one and a jump's target */
static int arm_next_pcs(uint64_t out[2]) {
    uint64_t pc = PC(g_regs), w;
    out[0] = pc + 4;
    if (peek(pc, &w) < 0) return 1;
    uint32_t in = (uint32_t)w, t = 0;
    int have = 0;
    if ((in >> 28) == 0xf) return 1;                          /* unconditional space (blx imm) */
    if ((in & 0x0e000000u) == 0x0a000000u) {                  /* b, bl */
        int32_t off = (int32_t)(in << 8) >> 6;
        t = (uint32_t)(pc + 8 + (uint64_t)(int64_t)off), have = 1;
    } else if ((in & 0x0ffffff0u) == 0x012fff10u || (in & 0x0ffffff0u) == 0x012fff30u) { /* bx, blx */
        t = (uint32_t)arm_reg((int)(in & 15)), have = 1;
    } else if ((in & 0x0e108000u) == 0x08108000u) {           /* ldm with the pc in the list */
        int count = __builtin_popcount(in & 0xffff);
        uint64_t rn = arm_reg((int)(in >> 16) & 15), start;
        int p = (in >> 24) & 1, u = (in >> 23) & 1;
        start = u ? rn + (p ? 4 : 0) : rn - 4 * (uint64_t)count + (p ? 0 : 4);
        uint64_t v = 0;
        if (read_mem(start + 4 * (uint64_t)(count - 1), &v, 4) == 0) t = (uint32_t)v, have = 1;
    } else if ((in & 0x0c50f000u) == 0x0410f000u) {           /* ldr pc, [rn, ...] */
        uint64_t rn = arm_reg((int)(in >> 16) & 15), off;
        if (in & (1u << 25)) {                                /* register offset, lsl only */
            if (in & 0x60) return 1;
            off = arm_reg((int)(in & 15)) << ((in >> 7) & 31);
        } else {
            off = in & 0xfff;
        }
        uint64_t a = (in & (1u << 24)) ? ((in & (1u << 23)) ? rn + off : rn - off) : rn, v = 0;
        if (read_mem(a & 0xffffffffu, &v, 4) == 0) t = (uint32_t)v, have = 1;
    } else if ((in & 0x0de0f000u) == 0x01a0f000u && !(in & 0x02000ff0u)) { /* mov pc, rm */
        t = (uint32_t)arm_reg((int)(in & 15)), have = 1;
    }
    if (!have || (t & ~1u) == (uint32_t)out[0]) return 1;
    out[1] = t & ~1u;                                         /* thumb targets are not stepped into */
    return 2;
}
#endif

/* one instruction with no breakpoints in memory: 1 stopped, 0 gone */
static int step_insn(void) {
    int sig;
#ifdef SOFT_STEP
    if (g_regs.cpsr & 0x20) {
        printf("Cannot step Thumb code.\n");
        return 0;
    }
    uint64_t next[2];
    int n = arm_next_pcs(next);
    Breakpoint tmp[2];
    memset(tmp, 0, sizeof tmp);
    for (int i = 0; i < n; i++) {
        tmp[i].addr = next[i];
        insert_bp(&tmp[i]);
    }
    long r = ptrace(PTRACE_CONT, g_pid, NULL, (void*)(long)g_pending_sig);
    g_pending_sig = 0;
    int alive = r >= 0 && wait_stop(&sig);
    for (int i = n - 1; alive && i >= 0; i--) remove_bp(&tmp[i]);
    if (r < 0) {
        perror("db: ptrace");
        return 0;
    }
    if (!alive) return 0;
#else
    if (ptrace(PTRACE_SINGLESTEP, g_pid, NULL, (void*)(long)g_pending_sig) < 0) {
        perror("db: ptrace");
        return 0;
    }
    g_pending_sig = 0;
    if (!wait_stop(&sig)) return 0;
#endif
    if (sig != SIGTRAP) {
        g_pending_sig = sig;
        printf("\nProgram received signal %s.\n", strsignal_name(sig));
        return 2;
    }
    return 1;
}

static int cond_true(const char* e);
static int watch_stop(void);

/* runs until a breakpoint, a watchpoint, a signal or the end: 1 db's own breakpoint, 3 a
 * user's breakpoint or watchpoint, 2 a signal, 0 gone. A breakpoint whose condition is false
 * and a write watchpoint whose value did not change let the program go on. */
static int run_on(void) {
    for (;;) {
        if (bp_at(PC(g_regs))) { /* first move off the breakpoint the process sits on */
            int r = step_insn();
            if (r != 1) return r;
        }
        insert_all();
        int sig;
        if (ptrace(PTRACE_CONT, g_pid, NULL, (void*)(long)g_pending_sig) < 0) {
            perror("db: ptrace");
            remove_all();
            return 0;
        }
        g_pending_sig = 0;
        int alive = wait_stop(&sig);
        if (!alive) {
            for (int i = 0; i < g_nbps; i++) g_bps[i].inserted = 0;
            return 0;
        }
        remove_all();
        if (sig != SIGTRAP) {
            g_pending_sig = sig == SIGSTOP ? 0 : sig;
            printf("\nProgram received signal %s.\n", strsignal_name(sig));
            return 2;
        }
        int w = watch_stop();
        if (w == 0) continue;
        if (w > 0) return w;
        uint64_t at = PC(g_regs) - BP_PC_AFTER;
        Breakpoint* own = NULL;
        int hit = 0;
        for (int i = 0; i < g_nbps; i++)
            if (g_bps[i].addr == at && g_bps[i].enabled) {
                hit = 1;
                if (g_bps[i].temp == 1) own = &g_bps[i];
            }
        if (!hit) {
            printf("\nProgram stopped (SIGTRAP).\n");
            return 2;
        }
        PC(g_regs) = at;
        set_regs();
        Breakpoint* b = NULL; /* a user's breakpoint whose condition holds wins over db's own */
        for (int i = 0; i < g_nbps && !b; i++)
            if (g_bps[i].addr == at && g_bps[i].enabled && g_bps[i].temp != 1 &&
                (!g_bps[i].cond || cond_true(g_bps[i].cond)))
                b = &g_bps[i];
        if (!b) b = own;
        if (!b) continue;
        if (b->temp != 1) {
            printf("\n%s %d, ", b->temp ? "Temporary breakpoint" : "Breakpoint", b->id);
            describe(PC(g_regs), 0);
            printf("\n");
        }
        int user = b->temp != 1;
        if (b->temp == 2) delete_bp_index((int)(b - g_bps));
        return user ? 3 : 1;
    }
}

static int add_bp(uint64_t addr, int temp) {
    if (g_nbps == (int)(sizeof g_bps / sizeof *g_bps)) {
        printf("Too many breakpoints\n");
        return -1;
    }
    Breakpoint* b = &g_bps[g_nbps++];
    *b = (Breakpoint){ addr, temp ? 0 : g_next_bp++, temp, 1, 0, 0, NULL };
    return b->id;
}

/* runs to a return address (stepping over a call or finishing a frame) */
static int run_to(uint64_t addr, uint64_t sp_above) {
    for (;;) {
        add_bp(addr, 1);
        int r = run_on();
        clear_internal();
        if (r != 1) return r;
        if (SP(g_regs) > sp_above) return 1; /* not a deeper recursive call */
    }
}

/* A PIE image lands at a random base: move every address db knows (symbols, lines,
   functions, static variables, breakpoints) by the difference to the last base. The
   base is the start of the first "[image]" region in /proc/PID/maps (linked at 0). */
static int is_static_kind(int k) { return k == N_STSYM || k == N_LCSYM; }

static void relocate_tables(void) {
    if (!g_pie || !g_pid) return;
    char path[32], line[128];
    snprintf(path, sizeof path, "/proc/%d/maps", (int)g_pid);
    FILE* f = fopen(path, "r");
    if (!f) return;
    uint64_t base = 0;
    while (fgets(line, sizeof line, f))
        if (strstr(line, "[image]")) {
            base = strtoull(line, NULL, 16);
            break;
        }
    fclose(f);
    if (!base || base == g_bias) return;
    uint64_t d = base - g_bias;
    for (int i = 0; i < g_nsyms; i++) g_syms[i].addr += d;
    for (int i = 0; i < g_nlines; i++) g_lines[i].addr += d;
    for (int i = 0; i < g_nfuncs; i++) g_funcs[i].lo += d, g_funcs[i].hi += d;
    for (int i = 0; i < g_nglobals; i++)
        if (is_static_kind(g_globals[i].kind) && g_globals[i].value) g_globals[i].value += (long)d;
    for (int i = 0; i < g_nvars; i++)
        if (is_static_kind(g_vars[i].kind)) g_vars[i].value += (long)d;
    for (int i = 0; i < g_nbps; i++) g_bps[i].addr += d; /* none are inserted in a new process */
    g_bias = base;
}

static int start_program(void) {
    pid_t pid = fork();
    if (pid < 0) { perror("db: fork"); return -1; }
    if (pid == 0) {
        ptrace(PTRACE_TRACEME, 0, NULL, NULL);
        execvp(g_prog, g_args);
        fprintf(stderr, "db: cannot run %s: %s\n", g_prog, strerror(errno));
        _exit(127);
    }
    g_pid = pid;
    g_attached = 0;
    g_pending_sig = 0;
    int sig;
    if (!wait_stop(&sig)) return -1;
    if (sig != SIGTRAP) printf("db: unexpected first stop: %s\n", strsignal_name(sig));
    relocate_tables();
    return 0;
}

/* ---- expressions --------------------------------------------------------- */

typedef struct { int size, sign, ptr, flt; int target; } TypeInfo;

static TypeInfo base_type(int num) {
    switch (num) {
    case 1: return (TypeInfo){ 4, 1, 0, 0, 0 };
    case 2: case 12: return (TypeInfo){ 1, 1, 0, 0, 0 };
    case 3: case 8: return (TypeInfo){ 8, 1, 0, 0, 0 };
    case 4: return (TypeInfo){ 4, 0, 0, 0, 0 };
    case 5: case 9: return (TypeInfo){ 8, 0, 0, 0, 0 };
    case 10: return (TypeInfo){ 2, 1, 0, 0, 0 };
    case 11: return (TypeInfo){ 2, 0, 0, 0, 0 };
    case 13: case 25: case 26: return (TypeInfo){ 1, 0, 0, 0, 0 };
    case 14: case 17: return (TypeInfo){ 4, 0, 0, 1, 0 };
    case 15: case 16: case 18: case 20: return (TypeInfo){ 8, 0, 0, 1, 0 };
    default: return (TypeInfo){ 0, 0, 0, 0, 0 };
    }
}

static TypeInfo parse_type(const char* t) { /* after "name:", e.g. "1", "p1", "27=*2" */
    if (*t && !isdigit((unsigned char)*t) && *t != '(') t++; /* symbol class letter */
    int num = (int)strtol(t, (char**)&t, 10);
    if (*t != '=') return base_type(num);
    t++;
    if (*t == '*') {
        const char* u = t + 1;
        int target = (int)strtol(u, NULL, 10);
        return (TypeInfo){ 8, 0, 1, 0, target };
    }
    if (*t == 'r') return base_type(num);
    return (TypeInfo){ 0, 0, 0, 0, 0 };
}

static int cur_func(void) { return g_pid ? func_at(PC(g_regs)) : -1; }

static const Var* find_local(const char* name) {
    int f = cur_func();
    if (f < 0) return NULL;
    for (int i = 0; i < g_funcs[f].nvars; i++) {
        const Var* v = &g_vars[g_funcs[f].first_var + i];
        if (!strcmp(v->name, name)) return v;
    }
    return NULL;
}

static const Var* find_global(const char* name) {
    for (int i = 0; i < g_nglobals; i++)
        if (!strcmp(g_globals[i].name, name)) return &g_globals[i];
    return NULL;
}

static int read_mem(uint64_t addr, void* buf, size_t n) {
    unsigned char* out = buf;
    while (n) {
        uint64_t base = addr & ~(WORD - 1), w;
        if (peek(base, &w) < 0) return -1;
        size_t off = (size_t)(addr - base), k = WORD - off < n ? WORD - off : n;
        memcpy(out, (unsigned char*)&w + off, k);
        out += k, addr += k, n -= k;
    }
    return 0;
}

static int reg_index(const char* name) {
    for (int i = 0; i < NREGS; i++)
        if (!strcmp(k_regnames[i], name)) return i;
    if (!strcmp(name, "pc")) return -2;
    if (!strcmp(name, "sp")) return -3;
    if (!strcmp(name, "fp")) return -4;
    return -1;
}

static int reg_value(const char* name, uint64_t* out) {
    int i = reg_index(name);
    if (i >= 0) *out = *reg_slot(&g_regs, i);
    else if (i == -2) *out = PC(g_regs);
    else if (i == -3) *out = SP(g_regs);
    else if (i == -4) *out = FP(g_regs);
    else return -1;
    return 0;
}

/* the address of a variable; *ti gets its type (size 0: unknown) */
static int var_addr(const char* name, uint64_t* addr, TypeInfo* ti) {
    const Var* v = find_local(name);
    if (v && v->kind != N_RSYM) {
        *addr = FP(g_regs) + (uint64_t)v->value;
        *ti = parse_type(v->type);
        return 0;
    }
    const Var* g = find_global(name);
    const Symbol* s = sym_named(name);
    if (g && g->kind != N_GSYM && g->value) *addr = (uint64_t)g->value;
    else if (s && !s->func) *addr = s->addr;
    else return -1;
    *ti = g ? parse_type(g->type) : (TypeInfo){ 0, 0, 0, 0, 0 };
    return 0;
}

static int load_value(uint64_t addr, TypeInfo ti, uint64_t* out) {
    int size = ti.size ? ti.size : 8;
    uint64_t v = 0;
    if (read_mem(addr, &v, (size_t)size) < 0) return -1;
    if (ti.sign && size < 8 && (v >> (size * 8 - 1)) & 1) v |= ~0ull << (size * 8);
    *out = v;
    return 0;
}

/* evaluates NUMBER, $REG, NAME (value), &NAME (address), FUNCTION (address) */
static int eval(const char* e, uint64_t* out, TypeInfo* ti) {
    TypeInfo none = { 0, 0, 0, 0, 0 };
    if (ti) *ti = none;
    while (isspace((unsigned char)*e)) e++;
    if (!*e) return -1;
    size_t n = strlen(e);
    if (isspace((unsigned char)e[n - 1])) { /* "x " from "x == 3": names match without the blanks */
        char buf[128];
        while (n && isspace((unsigned char)e[n - 1])) n--;
        if (n >= sizeof buf) return -1;
        memcpy(buf, e, n);
        buf[n] = 0;
        return eval(buf, out, ti);
    }
    if (*e == '$') return reg_value(e + 1, out);
    if (isdigit((unsigned char)*e) || *e == '-') {
        char* end;
        *out = (uint64_t)strtoll(e, &end, 0);
        return *end && !isspace((unsigned char)*end) ? -1 : 0;
    }
    int amp = *e == '&';
    if (amp) e++;
    uint64_t addr;
    TypeInfo t;
    if (var_addr(e, &addr, &t) == 0) {
        if (amp) { *out = addr; return 0; }
        if (ti) *ti = t;
        return load_value(addr, t, out);
    }
    const Symbol* s = sym_named(e);
    if (s) { *out = s->addr; return 0; }
    return -1;
}

static void print_string(uint64_t addr) {
    printf("\"");
    for (int i = 0; i < 200; i++) {
        unsigned char c;
        if (read_mem(addr + (uint64_t)i, &c, 1) < 0) { printf("<unreadable>"); break; }
        if (!c) break;
        if (c == '\n') printf("\\n");
        else if (c == '"' || c == '\\') printf("\\%c", c);
        else if (c < 32 || c >= 127) printf("\\%03o", c);
        else putchar(c);
    }
    printf("\"");
}

static void print_value(uint64_t v, TypeInfo ti, int hex) {
    if (hex) { printf("0x%lx", (unsigned long)v); return; }
    if (ti.ptr) {
        printf("0x%lx", (unsigned long)v);
        TypeInfo target = base_type(ti.target);
        if (target.size == 1 && v) { printf(" "); print_string(v); }
        return;
    }
    if (ti.flt) {
        if (ti.size == 4) { float f; uint32_t u = (uint32_t)v; memcpy(&f, &u, 4); printf("%g", (double)f); }
        else { double d; memcpy(&d, &v, 8); printf("%g", d); }
        return;
    }
    if (ti.size == 1 && v >= 32 && v < 127) { printf("%ld '%c'", (long)v, (int)v); return; }
    if (ti.sign || !ti.size) printf("%ld", (long)v);
    else printf("%lu", (unsigned long)v);
}

/* ---- source -------------------------------------------------------------- */

static int g_list_file = -1, g_list_line;

static void print_lines(const char* path, int from, int to) {
    FILE* f = fopen(path, "r");
    if (!f) f = fopen(base_name(path), "r");
    if (!f) { printf("%d\tin %s\n", from, path); return; }
    char buf[512];
    int n = 1;
    while (n <= to && fgets(buf, sizeof buf, f)) {
        size_t len = strlen(buf);
        int whole = len && buf[len - 1] == '\n';
        if (n >= from) printf("%d\t%s%s", n, buf, whole ? "" : "\n");
        if (whole) n++;
    }
    fclose(f);
}

static void show_source_line(const char* path, int line) {
    print_lines(path, line, line);
    g_list_file = find_file(path);
    g_list_line = line;
}

/* ---- commands ------------------------------------------------------------ */

static int need_process(void) {
    if (!g_pid) printf("The program is not being run.\n");
    return g_pid != 0;
}

static uint64_t location(const char* arg, int quiet) { /* FUNCTION, FILE:LINE, LINE, *ADDR */
    while (isspace((unsigned char)*arg)) arg++;
    if (*arg == '*') {
        uint64_t v;
        if (eval(arg + 1, &v, NULL) == 0) return v;
        if (!quiet) printf("Bad address: %s\n", arg + 1);
        return 0;
    }
    const char* colon = strrchr(arg, ':');
    if (colon || isdigit((unsigned char)*arg)) {
        int file = -1;
        if (colon) {
            char name[256];
            snprintf(name, sizeof name, "%.*s", (int)(colon - arg), arg);
            file = find_file(name);
            if (file < 0) { if (!quiet) printf("No source file named %s.\n", name); return 0; }
        } else if (g_list_file >= 0) {
            file = g_list_file;
        }
        int want = atoi(colon ? colon + 1 : arg), got;
        uint64_t a = line_addr(file, want, &got);
        if (!a && !quiet) printf("No line %d in the program.\n", want);
        return a;
    }
    int f = func_named(arg);
    if (f >= 0) return func_body(f);
    const Symbol* s = sym_named(arg);
    if (s && s->func) return s->addr;
    if (!quiet) printf("Function \"%s\" not defined.\n", arg);
    return 0;
}

/* "break LOC if COND": splits off the condition (NULL if none) */
static char* split_cond(char* arg) {
    char* c;
    if (!strncmp(arg, "if ", 3)) {
        c = arg + 3;
    } else {
        char* at = strstr(arg, " if ");
        if (!at) return NULL;
        c = at + 4;
    }
    char* e = c - 3; /* cut the location before "if" */
    while (e > arg && isspace((unsigned char)e[-1])) e--;
    while (isspace((unsigned char)*c)) c++;
    char* cond = *c ? strdup(c) : NULL;
    *e = 0;
    return cond;
}

static void cmd_break(const char* arg0, int temp) {
    char arg[256];
    snprintf(arg, sizeof arg, "%s", arg0);
    char* cond = split_cond(arg);
    uint64_t a;
    if (!*arg) {
        if (!need_process()) { free(cond); return; }
        a = PC(g_regs);
    } else if (!(a = location(arg, 0))) {
        free(cond);
        return;
    }
    int id = add_bp(a, 0);
    if (id < 0) { free(cond); return; }
    if (temp) g_bps[g_nbps - 1].temp = 2; /* removed when hit, but reported */
    g_bps[g_nbps - 1].cond = cond;
    printf("Breakpoint %d at 0x%lx", id, (unsigned long)a);
    const Line* l = line_at(a);
    if (l) printf(": file %s, line %d.", base_name(g_files[l->file]), l->line);
    printf("\n");
}

static void clear_watch(int slot) {
    mos_watch off = { 0, 0, MOS_WATCH_OFF };
    if (g_pid) ptrace(PTRACE_SETWATCH, g_pid, (void*)(long)slot, &off);
    memset(&g_watch[slot], 0, sizeof g_watch[slot]);
    g_nwatch--;
}

static void cmd_delete(const char* arg) {
    if (!*arg) {
        for (int i = 0; i < g_nbps; i++)
            if (!g_bps[i].temp) delete_bp_index(i--);
        for (int i = 0; i < MOS_WATCH_SLOTS; i++)
            if (g_watch[i].id) clear_watch(i);
        return;
    }
    int id = atoi(arg);
    for (int i = 0; i < g_nbps; i++)
        if (g_bps[i].id == id) { delete_bp_index(i); return; }
    for (int i = 0; i < MOS_WATCH_SLOTS; i++)
        if (g_watch[i].id == id) { clear_watch(i); return; }
    printf("No breakpoint number %d.\n", id);
}

static void cmd_info_break(void) {
    int any = 0;
    for (int i = 0; i < g_nbps; i++) {
        if (g_bps[i].temp == 1) continue;
        if (!any++) printf("Num  Address             What\n");
        printf("%-4d 0x%016lx  ", g_bps[i].id, (unsigned long)g_bps[i].addr);
        describe(g_bps[i].addr, 0);
        printf("\n");
        if (g_bps[i].cond) printf("\tstop only if %s\n", g_bps[i].cond);
    }
    for (int i = 0; i < MOS_WATCH_SLOTS; i++) {
        if (!g_watch[i].id) continue;
        if (!any++) printf("Num  Address             What\n");
        printf("%-4d 0x%016lx  %s %s\n", g_watch[i].id, (unsigned long)g_watch[i].addr,
               g_watch[i].type == MOS_WATCH_WRITE ? "hw watchpoint" : "acc watchpoint", g_watch[i].expr);
    }
    if (!any) printf("No breakpoints.\n");
}

static void cmd_regs(void) {
    if (!need_process()) return;
    for (int i = 0; i < NREGS; i++) {
        uint64_t v = *reg_slot(&g_regs, i);
        printf("%-7s 0x%016lx %ld\n", k_regnames[i], (unsigned long)v, (long)v);
    }
}

static void cmd_locals(void) {
    if (!need_process()) return;
    int f = cur_func();
    if (f < 0 || !g_funcs[f].nvars) { printf("No locals.\n"); return; }
    for (int i = 0; i < g_funcs[f].nvars; i++) {
        const Var* v = &g_vars[g_funcs[f].first_var + i];
        uint64_t val;
        TypeInfo ti;
        printf("%s = ", v->name);
        if (eval(v->name, &val, &ti) == 0) print_value(val, ti, 0);
        else printf("<unavailable>");
        printf("\n");
    }
}

static void cmd_print(const char* arg) {
    int hex = 0;
    if (arg[0] == '/' && arg[1] == 'x') { hex = 1; arg += 2; }
    while (isspace((unsigned char)*arg)) arg++;
    uint64_t v;
    TypeInfo ti;
    if (eval(arg, &v, &ti) < 0) {
        if (!g_pid && (find_global(arg) || sym_named(arg))) printf("The program is not being run.\n");
        else printf("No symbol \"%s\" in current context.\n", arg);
        return;
    }
    printf("$ = ");
    if (arg[0] == '$' && !hex) printf("0x%lx %ld", (unsigned long)v, (long)v);
    else print_value(v, ti, hex);
    printf("\n");
}

/* COND for a conditional breakpoint: EXPR, or EXPR OP EXPR with OP one of == != <= >= < >.
 * An expression that cannot be evaluated counts as true, so the program stops. */
static int cond_true(const char* e) {
    static const char* const ops[] = { "==", "!=", "<=", ">=", "<", ">" };
    char lhs[128];
    const char* op = NULL;
    int k = 0;
    for (const char* q = e; *q && !op; q++)
        for (k = 0; k < 6; k++)
            if (!strncmp(q, ops[k], strlen(ops[k]))) { op = q; break; }
    uint64_t a, b = 0;
    TypeInfo ta, tb;
    int bad;
    if (!op) {
        bad = eval(e, &a, &ta) < 0;
    } else {
        snprintf(lhs, sizeof lhs, "%.*s", (int)(op - e), e);
        bad = eval(lhs, &a, &ta) < 0 || eval(op + strlen(ops[k]), &b, &tb) < 0;
    }
    if (bad) {
        printf("Error in breakpoint condition \"%s\".\n", e);
        return 1;
    }
    if (!op) return a != 0;
    int sign = ta.sign || !ta.size;
    long sa = (long)a, sb = (long)b;
    switch (k) {
    case 0: return a == b;
    case 1: return a != b;
    case 2: return sign ? sa <= sb : a <= b;
    case 3: return sign ? sa >= sb : a >= b;
    case 4: return sign ? sa < sb : a < b;
    default: return sign ? sa > sb : a > b;
    }
}

static void cmd_condition(const char* arg) {
    char* end;
    long id = strtol(arg, &end, 10);
    while (isspace((unsigned char)*end)) end++;
    for (int i = 0; i < g_nbps; i++) {
        if (g_bps[i].id != id || g_bps[i].temp == 1) continue;
        free(g_bps[i].cond);
        g_bps[i].cond = *end ? strdup(end) : NULL;
        if (!*end) printf("Breakpoint %ld now unconditional.\n", id);
        return;
    }
    printf("No breakpoint number %ld.\n", id);
}

/* the value of a watchpoint's bytes, sign-extended as its variable's type says */
static TypeInfo watch_type(const Watch* w) {
    uint64_t addr;
    TypeInfo ti = { (int)w->len, 1, 0, 0, 0 };
    if (w->expr[0] != '*' && var_addr(w->expr, &addr, &ti) == 0 && ti.size == (int)w->len) return ti;
    ti = (TypeInfo){ (int)w->len, 1, 0, 0, 0 };
    return ti;
}

/* watch EXPR / awatch EXPR: a variable, or *ADDR (8 bytes) */
static void cmd_watch(const char* arg, int type) {
    if (!need_process()) return;
    while (isspace((unsigned char)*arg)) arg++;
    uint64_t addr, len = 8;
    TypeInfo ti;
    if (*arg == '*') {
        if (eval(arg + 1, &addr, NULL) < 0) { printf("Bad address \"%s\".\n", arg + 1); return; }
    } else {
        if (var_addr(arg, &addr, &ti) < 0) { printf("No symbol \"%s\" in current context.\n", arg); return; }
        if (ti.size) len = (uint64_t)ti.size;
    }
    if ((len != 1 && len != 2 && len != 4 && len != 8) || (addr & (len - 1))) {
        printf("Cannot watch %s: %lu bytes at 0x%lx (1, 2, 4 or 8 aligned bytes only).\n", arg,
               (unsigned long)len, (unsigned long)addr);
        return;
    }
    int slot = 0;
    while (slot < MOS_WATCH_SLOTS && g_watch[slot].id) slot++;
    if (slot == MOS_WATCH_SLOTS) { printf("No free hardware watchpoint (%d in use).\n", MOS_WATCH_SLOTS); return; }
    mos_watch mw = { addr, (uint32_t)len, (uint32_t)type };
    if (ptrace(PTRACE_SETWATCH, g_pid, (void*)(long)slot, &mw) < 0) { perror("db: watch"); return; }
    Watch* w = &g_watch[slot];
    *w = (Watch){ g_next_bp++, type, addr, len, 0, "" };
    snprintf(w->expr, sizeof w->expr, "%s", arg);
    load_value(addr, watch_type(w), &w->old);
    g_nwatch++;
    printf("Hardware %swatchpoint %d: %s\n", type == MOS_WATCH_WRITE ? "" : "access (read/write) ", w->id, arg);
}

/* after a SIGTRAP: -1 not a watchpoint, 0 go on (a write that kept the value), 3 reported */
static int watch_stop(void) {
    if (!g_nwatch) return -1;
    mos_siginfo si;
    if (ptrace(PTRACE_GETSIGINFO, g_pid, NULL, &si) < 0 || si.si_code != TRAP_HWBKPT) return -1;
    if (si.si_errno < 0 || si.si_errno >= MOS_WATCH_SLOTS || !g_watch[si.si_errno].id) return 0;
    Watch* w = &g_watch[si.si_errno];
    TypeInfo ti = watch_type(w);
    uint64_t v = w->old;
    load_value(w->addr, ti, &v);
    if (w->type == MOS_WATCH_WRITE && v == w->old) return 0;
    printf("\nHardware %swatchpoint %d: %s\n\n", w->type == MOS_WATCH_WRITE ? "" : "access (read/write) ", w->id,
           w->expr);
    if (v != w->old) {
        printf("Old value = ");
        print_value(w->old, ti, 0);
        printf("\nNew value = ");
    } else {
        printf("Value = ");
    }
    print_value(v, ti, 0);
    printf("\n");
    w->old = v;
    return 3;
}

static void cmd_examine(const char* arg) { /* x/Nx ADDR, x/Nw ADDR, x/s ADDR, x/Ni ADDR (hex words) */
    int count = 1;
    char fmt = 'x';
    if (*arg == '/') {
        arg++;
        if (isdigit((unsigned char)*arg)) count = (int)strtol(arg, (char**)&arg, 10);
        if (isalpha((unsigned char)*arg)) fmt = *arg++;
    }
    uint64_t a;
    if (!need_process()) return;
    if (eval(arg, &a, NULL) < 0) { printf("Bad address: %s\n", arg); return; }
    if (fmt == 's') {
        printf("0x%lx: ", (unsigned long)a);
        print_string(a);
        printf("\n");
        return;
    }
    int size = fmt == 'w' ? 4 : fmt == 'b' ? 1 : 8;
    for (int i = 0; i < count; i++) {
        uint64_t v = 0;
        if (i % 4 == 0) printf("%s0x%lx:", i ? "\n" : "", (unsigned long)(a + (uint64_t)(i * size)));
        if (read_mem(a + (uint64_t)(i * size), &v, (size_t)size) < 0) { printf(" <unreadable>"); break; }
        printf(" 0x%0*lx", size * 2, (unsigned long)v);
    }
    printf("\n");
}

static uint64_t func_start(uint64_t pc) {
    int f = func_at(pc);
    const Symbol* s = sym_at(pc);
    return f >= 0 ? g_funcs[f].lo : s ? s->addr : 0;
}

#if defined(__arm__)
/* ARM frames come in two layouts. Clang: push {..., r11, lr}, r11 at the saved r11 and the
   return address above it. TinyCC: mov r12, sp; push {r11, r12, lr}; mov r11, sp, so the
   saved sp sits between the two. */
static uint64_t ret_offset(uint64_t pc) {
    uint64_t lo = func_start(pc), w;
    if (lo && peek(lo, &w) == 0 && (uint32_t)w == 0xe1a0c00du) return 2 * WORD; /* mov r12, sp */
    return WORD;
}
#else
static uint64_t ret_offset(uint64_t pc) { (void)pc; return WORD; }
#endif

/* The return address of the innermost frame while its prologue has not yet set up the frame
   pointer (a stop at a function's entry): 1 and *ret if so. */
static int prologue_return(uint64_t* ret) {
    uint64_t pc = PC(g_regs);
    uint64_t lo = func_start(pc);
    if (!lo || pc < lo) return 0;
#if defined(__x86_64__)
    if (pc == lo) return read_mem(SP(g_regs), ret, 8) == 0;         /* before push rbp */
    if (pc == lo + 1) return read_mem(SP(g_regs) + 8, ret, 8) == 0; /* before mov rbp, rsp */
#elif defined(__arm__)
    /* up to and including the instruction that sets r11 (mov r11, sp or add r11, sp, #n) */
    for (uint64_t a = lo; a < lo + 8 * 4; a += 4) {
        uint64_t w;
        if (peek(a, &w) < 0) break;
        uint32_t in = (uint32_t)w;
        if (in == 0xe1a0b00du || (in & 0xfffff000u) == 0xe28db000u) {
            if (pc > a) return 0;
            *ret = LR(g_regs);
            return 1;
        }
    }
#else
    if (pc < lo + 8) { *ret = LR(g_regs); return 1; } /* before mov x29, sp */
#endif
    return 0;
}

static void cmd_backtrace(void) {
    if (!need_process()) return;
    uint64_t pc = PC(g_regs), fp = FP(g_regs);
    for (int n = 0; n < 64; n++) {
        printf("#%-2d ", n);
        describe(pc, n > 0);
        printf("\n");
        uint64_t next = 0, ret = 0;
        if (n == 0 && prologue_return(&ret)) { /* the caller's frame pointer is still in place */
            if (!ret) break;
            pc = ret;
            continue;
        }
        if (!fp) break;
        if (read_mem(fp, &next, WORD) < 0 || read_mem(fp + ret_offset(pc), &ret, WORD) < 0 || !ret) break;
        if (next && next <= fp) break;
        int f = func_at(pc);
        const Symbol* s = sym_at(pc);
        if ((f >= 0 && !strcmp(g_funcs[f].name, "main")) || (s && !strcmp(s->name, "main"))) break;
        pc = ret;
        fp = next;
    }
}

static void cmd_list(const char* arg) {
    while (isspace((unsigned char)*arg)) arg++;
    int file = g_list_file, center = g_list_line;
    if (*arg) {
        uint64_t a = location(arg, 0);
        if (!a) return;
        const Line* l = line_at(a);
        if (!l) { printf("No line information for %s.\n", arg); return; }
        file = l->file;
        center = l->line;
        if (isdigit((unsigned char)*arg) || strchr(arg, ':')) center = atoi(strchr(arg, ':') ? strrchr(arg, ':') + 1 : arg);
    } else if (file < 0) {
        int f = func_named("main");
        if (f < 0) { printf("No line information.\n"); return; }
        file = g_funcs[f].file;
        center = g_funcs[f].line;
    }
    if (file < 0) { printf("No line information.\n"); return; }
    int from = center > 5 ? center - 5 : 1;
    print_lines(g_files[file], from, from + 9);
    g_list_file = file;
    g_list_line = from + 15; /* a second "list" goes on */
}

/* does the instruction just executed look like a call? (the old pc is the return target) */
static int entered_call(uint64_t old_pc, uint64_t old_sp, uint64_t* ret) {
#if defined(__x86_64__)
    uint64_t top;
    if (SP(g_regs) != old_sp - 8 || read_mem(SP(g_regs), &top, 8) < 0) return 0;
    if (top <= old_pc || top > old_pc + 16) return 0;
    *ret = top;
    return 1;
#else
    (void)old_sp;
    if (LR(g_regs) != old_pc + 4 || PC(g_regs) == old_pc + 4) return 0;
    *ret = old_pc + 4;
    return 1;
#endif
}

/* step or next: runs until the program reaches the start of another line */
static int step_line(int over) {
    const Line* start = line_at(PC(g_regs));
    if (!start) { /* no line information here: one instruction, like stepi */
        return step_insn();
    }
    int sfunc = start->func, sline = start->line, sfile = start->file;
    for (long n = 0; n < 1000000; n++) {
        uint64_t old_pc = PC(g_regs), old_sp = SP(g_regs), ret;
        int r = step_insn();
        if (r != 1) return r;
        if (entered_call(old_pc, old_sp, &ret)) {
            int f = func_at(PC(g_regs));
            if (over || f < 0) { /* run to the return address */
                r = run_to(ret, old_sp - 1);
                if (r != 1) return r; /* a user's breakpoint inside the call, a signal or the end */
                continue;
            }
            /* step into a function with line information: stop at its first line */
            uint64_t body = func_body(f);
            if (PC(g_regs) != body) {
                add_bp(body, 1);
                r = run_on();
                clear_internal();
                return r;
            }
            return 1;
        }
        int f = func_at(PC(g_regs));
        if (f < 0) return run_on(); /* returned into code without line information: run on */
        if (!is_line_start(PC(g_regs))) continue;
        const Line* l = line_at(PC(g_regs));
        if (l && (l->func != sfunc || l->line != sline || l->file != sfile)) return 1;
        if (l && l->func == sfunc && l->line == sline && PC(g_regs) == start->addr) return 1; /* a loop */
    }
    return 1;
}

static void cmd_finish(void) {
    if (!need_process()) return;
    uint64_t ret = 0, fp = FP(g_regs), sp = SP(g_regs);
    int f = cur_func();
    if (f >= 0 && !strcmp(g_funcs[f].name, "main")) {
        printf("\"finish\" not meaningful in the outermost frame.\n");
        return;
    }
    if ((!prologue_return(&ret) && read_mem(fp + ret_offset(PC(g_regs)), &ret, WORD) < 0) || !ret) {
        printf("Cannot find the caller.\n");
        return;
    }
    printf("Run till exit from ");
    describe(PC(g_regs), 1);
    printf("\n");
    int r = run_to(ret, sp); /* the return pops this frame: sp ends up above it */
    if (r == 1) {
        printf("Returned to ");
        describe(PC(g_regs), 1);
        printf("\nValue returned: %ld\n", (long)RET(g_regs));
        show_stop();
    } else if (r == 3) {
        show_stop();
    }
}

static void kill_program(void) {
    if (!g_pid) return;
    if (ptrace(PTRACE_KILL, g_pid, NULL, NULL) == 0) {
        int st;
        while (waitpid(g_pid, &st, 0) > 0 && !WIFEXITED(st) && !WIFSIGNALED(st)) {}
    }
    g_pid = 0;
    for (int i = 0; i < g_nbps; i++) g_bps[i].inserted = 0;
    memset(g_watch, 0, sizeof g_watch);
    g_nwatch = 0;
}

static void detach_program(void) {
    if (!g_pid) return;
    remove_all();
    memset(g_watch, 0, sizeof g_watch); /* the kernel drops them at the detach */
    g_nwatch = 0;
    ptrace(PTRACE_DETACH, g_pid, NULL, (void*)(long)g_pending_sig);
    printf("Detached from process %d.\n", g_pid);
    g_pid = 0;
}

static int g_resume_func = -1; /* the function the last resume started in */

static void before_resume(void) { g_resume_func = cur_func(); }

static void after_resume(int r) {
    if (!r) return;
    int f = cur_func();
    if (r != 3 && f >= 0 && f != g_resume_func) { /* a new function: say which */
        describe(PC(g_regs), 0);
        printf("\n");
    }
    show_stop();
}

static void help(void) {
    printf("Commands (an empty line repeats step, next, stepi and continue):\n"
           "  run [ARGS]        start the program (r)\n"
           "  break LOC         set a breakpoint: FUNCTION, FILE:LINE, LINE or *ADDR (b)\n"
           "  break LOC if COND stop only when COND holds (EXPR, or EXPR OP EXPR: == != < > <= >=)\n"
           "  condition N [COND] set or remove the condition of breakpoint N\n"
           "  tbreak LOC        a breakpoint that is deleted when hit\n"
           "  watch EXPR        stop when a variable (or *ADDR, 8 bytes) is written and changes\n"
           "  awatch EXPR       stop when it is read or written (hardware, up to 4 in all)\n"
           "  delete [N]        delete breakpoint or watchpoint N, or all (d)\n"
           "  info break        list breakpoints (also: info regs, info locals)\n"
           "  continue          run until a breakpoint or signal (c)\n"
           "  step / next       one source line, into or over calls (s, n)\n"
           "  stepi             one machine instruction (si)\n"
           "  finish            run until the current function returns\n"
           "  print EXPR        print a variable, &VAR, $REG or number; p/x for hex (p)\n"
           "  x/NF ADDR         examine memory: F is x (8 bytes), w (4), b (1) or s\n"
           "  set $REG = VALUE  change a register\n"
           "  backtrace         the call stack (bt, where)\n"
           "  list [LOC]        source lines (l)\n"
           "  regs              all registers\n"
           "  kill, detach      end or release the program\n"
           "  quit              leave db (q)\n");
}

static void cmd_run(const char* arg) {
    if (g_pid) { printf("The program is already running; kill it first.\n"); return; }
    if (*arg) { /* new arguments */
        int n = 1;
        static char* argv[64];
        argv[0] = g_prog;
        char* copy = strdup(arg);
        for (char* t = strtok(copy, " \t"); t && n < 63; t = strtok(NULL, " \t")) argv[n++] = t;
        argv[n] = NULL;
        g_args = argv;
    }
    if (start_program() < 0) return;
    if (!g_quiet) printf("Starting program: %s\n", g_prog);
    before_resume();
    after_resume(run_on());
}

static void cmd_set(const char* arg) {
    while (isspace((unsigned char)*arg)) arg++;
    if (*arg != '$') { printf("Usage: set $REG = VALUE\n"); return; }
    char name[16];
    int n = 0;
    arg++;
    while (n < 15 && (isalnum((unsigned char)*arg))) name[n++] = *arg++;
    name[n] = 0;
    while (isspace((unsigned char)*arg) || *arg == '=') arg++;
    uint64_t v;
    int i = reg_index(name);
    if (i == -1 || eval(arg, &v, NULL) < 0) { printf("Bad register or value.\n"); return; }
    if (!need_process()) return;
    if (i >= 0) {
        *reg_slot(&g_regs, i) = v;
        sync_slot(&g_regs, i);
    }
    else if (i == -2) PC(g_regs) = v;
    else if (i == -3) SP(g_regs) = v;
    else FP(g_regs) = v;
    if (set_regs() < 0) { perror("db: set"); get_regs(); }
}

static char* resolve(const char* prog) {
    if (strchr(prog, '/')) return strdup(prog);
    if (access(prog, R_OK) == 0) { /* a file here, as gdb does; execvp would search PATH */
        char* p = malloc(strlen(prog) + 3);
        if (p) { strcpy(p, "./"); strcat(p, prog); }
        return p;
    }
    const char* path = getenv("PATH");
    if (!path) path = "/bin";
    char buf[512];
    while (*path) {
        const char* e = strchr(path, ':');
        size_t n = e ? (size_t)(e - path) : strlen(path);
        snprintf(buf, sizeof buf, "%.*s/%s", (int)n, path, prog);
        if (access(buf, X_OK) == 0) return strdup(buf);
        path += n + (e ? 1 : 0);
    }
    return strdup(prog);
}

static char g_last[512];

/* runs one command line; returns 0 for quit */
static int command(char* line, int echo) {
    char* cmd = line;
    while (isspace((unsigned char)*cmd)) cmd++;
    if (!*cmd) {
        if (!g_last[0]) return 1;
        snprintf(line, 512, "%s", g_last);
        cmd = line;
    }
    if (echo) printf("%s\n", cmd); /* commands from a script or -ex, so the log reads well */
    char* arg = cmd;
    while (*arg && !isspace((unsigned char)*arg) && *arg != '/') arg++;
    char word[32];
    snprintf(word, sizeof word, "%.*s", (int)(arg - cmd), cmd);
    if (*arg != '/') while (isspace((unsigned char)*arg)) arg++;
    g_last[0] = 0;
    #define IS(a, b) (!strcmp(word, a) || !strcmp(word, b))
    if (IS("quit", "q")) return 0;
    else if (IS("help", "h")) help();
    else if (IS("run", "r")) cmd_run(arg);
    else if (IS("break", "b")) cmd_break(arg, 0);
    else if (IS("tbreak", "tb")) cmd_break(arg, 1);
    else if (IS("delete", "d")) cmd_delete(arg);
    else if (IS("condition", "cond")) cmd_condition(arg);
    else if (IS("watch", "wa")) cmd_watch(arg, MOS_WATCH_WRITE);
    else if (IS("awatch", "aw")) cmd_watch(arg, MOS_WATCH_RW);
    else if (IS("info", "i")) {
        if (!strncmp(arg, "b", 1)) cmd_info_break();
        else if (!strncmp(arg, "r", 1)) cmd_regs();
        else if (!strncmp(arg, "l", 1)) cmd_locals();
        else printf("info break, info regs or info locals\n");
    }
    else if (IS("regs", "registers")) cmd_regs();
    else if (IS("continue", "c")) {
        if (need_process()) { before_resume(); after_resume(run_on()); }
        snprintf(g_last, sizeof g_last, "%s", cmd);
    }
    else if (IS("stepi", "si")) {
        if (need_process() && step_insn()) { describe(PC(g_regs), 1); printf("\n"); }
        snprintf(g_last, sizeof g_last, "%s", cmd);
    }
    else if (IS("step", "s") || IS("next", "n")) {
        if (need_process()) {
            before_resume();
            after_resume(step_line(word[0] == 'n'));
        }
        snprintf(g_last, sizeof g_last, "%s", cmd);
    }
    else if (IS("finish", "fin")) cmd_finish();
    else if (IS("print", "p")) cmd_print(arg);
    else if (!strcmp(word, "x")) cmd_examine(arg);
    else if (!strcmp(word, "set")) cmd_set(arg);
    else if (IS("backtrace", "bt") || !strcmp(word, "where")) cmd_backtrace();
    else if (IS("list", "l")) cmd_list(arg);
    else if (IS("kill", "k")) { if (need_process()) { kill_program(); printf("[process killed]\n"); } }
    else if (!strcmp(word, "detach")) { if (need_process()) detach_program(); }
    else printf("Undefined command: \"%s\". Try \"help\".\n", word);
    #undef IS
    return 1;
}

static void usage(void) {
    fprintf(stderr, "usage: db [-q] [-batch] [-ex CMD]... PROGRAM [ARGS...]\n"
                    "       db [-q] [-batch] [-ex CMD]... -p PID [PROGRAM]\n");
    exit(2);
}

int main(int argc, char** argv) {
    int i = 1, batch = 0, nex = 0;
    char* ex[32];
    pid_t attach = 0;
    setvbuf(stdout, NULL, _IONBF, 0);
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-q")) g_quiet = 1;
        else if (!strcmp(argv[i], "-batch")) batch = 1;
        else if (!strcmp(argv[i], "-ex") && i + 1 < argc && nex < 32) ex[nex++] = argv[++i];
        else if (!strcmp(argv[i], "-p") && i + 1 < argc) attach = atoi(argv[++i]);
        else usage();
    }
    if (i >= argc && !attach) usage();
    if (i < argc) {
        g_prog = resolve(argv[i]);
        g_args = &argv[i];
        argv[i] = g_prog;
        if (load_program(g_prog) < 0) printf("db: cannot read symbols from %s\n", g_prog);
        else if (!g_quiet)
            printf("Reading symbols from %s: %d symbols, %d lines%s\n", g_prog, g_nsyms, g_nlines,
                   g_nlines ? "" : " (compile with tcc -g for source lines)");
    }
    if (attach) {
        if (ptrace(PTRACE_ATTACH, attach, NULL, NULL) < 0) {
            fprintf(stderr, "db: cannot attach to %d: %s\n", attach, strerror(errno));
            return 1;
        }
        g_pid = attach;
        g_attached = 1;
        int sig;
        if (!wait_stop(&sig)) return 1;
        relocate_tables();
        printf("Attached to process %d\n", attach);
        show_stop();
    }

    char line[512];
    int go = 1;
    for (int k = 0; go && k < nex; k++) {
        printf("(db) ");
        snprintf(line, sizeof line, "%s", ex[k]);
        go = command(line, 1);
    }
    while (go && !batch) {
        printf("(db) ");
        if (!fgets(line, sizeof line, stdin)) { printf("\n"); break; }
        line[strcspn(line, "\r\n")] = 0;
        go = command(line, !isatty(0));
    }
    if (g_pid) {
        if (g_attached) detach_program();
        else kill_program();
    }
    return 0;
}
