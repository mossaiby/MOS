/* Run-time loading of shared objects: dlopen, dlsym, dlclose, dlerror, dladdr, dl_iterate_phdr.
 *
 * MOS programs are static PIEs with their own copy of the C library. A program linked with
 * -rdynamic exports its symbols (a .dynsym table with a GNU hash), and the objects it loads take
 * the C library, and anything else they need, from it. An object (built with -shared -fPIC) is
 * read into anonymous memory, its DT_NEEDED objects are loaded the same way (names of the C
 * library itself are skipped: the program is the C library), every relocation is applied at once
 * (no lazy binding), the pages get their segments' protection, and DT_INIT and DT_INIT_ARRAY run.
 *
 * Symbols are looked up as on other ELF systems: first in the program, then in objects loaded
 * with RTLD_GLOBAL in load order, then in the object itself and its dependencies.
 * Not supported: thread-local variables in loaded objects, GNU indirect functions, RTLD_NEXT. */
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <pthread.h>
#include <sys/mman.h>

#if defined(__arm__)
typedef Elf32_Rel Reloc;              /* REL: the addend is in the relocated word */
#define RELOC_TAG DT_REL
#define RELOC_SZ_TAG DT_RELSZ
#define R_SYM(i) ELF32_R_SYM(i)
#define R_TYPE(i) ELF32_R_TYPE(i)
#define ST_BIND(i) ELF32_ST_BIND(i)
#define ST_TYPE(i) ELF32_ST_TYPE(i)
#define MACHINE EM_ARM
#define ELFCLASS 1
#define R_NONE R_ARM_NONE
#define R_ABS R_ARM_ABS32
#define R_GLOB_DAT R_ARM_GLOB_DAT
#define R_JUMP_SLOT R_ARM_JUMP_SLOT
#define R_RELATIVE R_ARM_RELATIVE
#define RELOC_HAS_ADDEND 0
#else
typedef Elf64_Rela Reloc;
#define RELOC_TAG DT_RELA
#define RELOC_SZ_TAG DT_RELASZ
#define R_SYM(i) ELF64_R_SYM(i)
#define R_TYPE(i) ELF64_R_TYPE(i)
#define ST_BIND(i) ELF64_ST_BIND(i)
#define ST_TYPE(i) ELF64_ST_TYPE(i)
#define ELFCLASS 2
#define RELOC_HAS_ADDEND 1
#if defined(__aarch64__)
#define MACHINE EM_AARCH64
#define R_NONE R_AARCH64_NONE
#define R_ABS R_AARCH64_ABS64
#define R_GLOB_DAT R_AARCH64_GLOB_DAT
#define R_JUMP_SLOT R_AARCH64_JUMP_SLOT
#define R_RELATIVE R_AARCH64_RELATIVE
#else
#define MACHINE EM_X86_64
#define R_NONE R_X86_64_NONE
#define R_ABS R_X86_64_64
#define R_GLOB_DAT R_X86_64_GLOB_DAT
#define R_JUMP_SLOT R_X86_64_JUMP_SLOT
#define R_RELATIVE R_X86_64_RELATIVE
#endif
#endif

typedef ElfW(Addr) Addr;
#define PAGE 4096ul
#define PG_DOWN(x) ((x) & ~(PAGE - 1))
#define PG_UP(x) (((x) + PAGE - 1) & ~(PAGE - 1))

struct dso {
    struct dso* next;              /* load order; the program is first */
    char* path;                    /* "" for the program */
    const char* soname;            /* DT_SONAME, or 0 */
    int refs, global, nodelete;
    Addr base;                     /* load bias */
    void* map;
    size_t map_len;
    const ElfW(Phdr)* phdr;
    int phnum;
    const ElfW(Dyn)* dyn;
    const ElfW(Sym)* syms;
    const char* strs;
    const uint32_t* hash;
    const uint32_t* gnu_hash;
    struct dso** deps;
    int ndeps;
    void (**fini_array)(void);
    size_t nfini;
    void (*fini)(void);
    unsigned long long adds;       /* g_adds when it was loaded */
};

extern const void* __mos_phdr;
extern uintptr_t __mos_phnum, __mos_load_bias;

static pthread_mutex_t g_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
static struct dso g_main;
static struct dso* g_tail;
static int g_ready;
static unsigned long long g_adds, g_subs;
static __thread char t_err[256];
static __thread int t_err_set;

static void set_error(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t_err, sizeof t_err, fmt, ap);
    va_end(ap);
    t_err_set = 1;
}

char* dlerror(void) {
    if (!t_err_set) return 0;
    t_err_set = 0;
    return t_err;
}

/* ---- dynamic sections and symbol lookup */

static void read_dynamic(struct dso* d) {
    for (const ElfW(Dyn)* e = d->dyn; e && e->d_tag != DT_NULL; e++) {
        switch (e->d_tag) {
        case DT_SYMTAB: d->syms = (const ElfW(Sym)*)(d->base + e->d_un.d_ptr); break;
        case DT_STRTAB: d->strs = (const char*)(d->base + e->d_un.d_ptr); break;
        case DT_HASH: d->hash = (const uint32_t*)(d->base + e->d_un.d_ptr); break;
        case DT_GNU_HASH: d->gnu_hash = (const uint32_t*)(d->base + e->d_un.d_ptr); break;
        }
    }
    for (const ElfW(Dyn)* e = d->dyn; e && e->d_tag != DT_NULL; e++)
        if (e->d_tag == DT_SONAME && d->strs) d->soname = d->strs + e->d_un.d_val;
}

static uint32_t sysv_hash(const char* s) {
    uint32_t h = 0;
    for (; *s; s++) {
        h = (h << 4) + (unsigned char)*s;
        uint32_t g = h & 0xf0000000u;
        if (g) h ^= g >> 24;
        h &= ~g;
    }
    return h;
}

static uint32_t gnu_hash(const char* s) {
    uint32_t h = 5381;
    for (; *s; s++) h = h * 33 + (unsigned char)*s;
    return h;
}

static int sym_ok(const struct dso* d, const ElfW(Sym)* s, const char* name) {
    if (s->st_shndx == SHN_UNDEF) return 0;
    int b = ST_BIND(s->st_info), t = ST_TYPE(s->st_info);
    if (b != STB_GLOBAL && b != STB_WEAK) return 0;
    if (t == STT_TLS || t == STT_GNU_IFUNC) return 0;
    return !strcmp(d->strs + s->st_name, name);
}

/* The definition of name in d (not its dependencies), or 0. */
static const ElfW(Sym)* find_in(const struct dso* d, const char* name, uint32_t gh, uint32_t sh) {
    if (!d->syms || !d->strs) return 0;
    if (d->gnu_hash) {
        const uint32_t* h = d->gnu_hash;
        uint32_t nbuckets = h[0], symoffset = h[1], bloom_size = h[2], shift = h[3];
        const Addr* bloom = (const Addr*)(h + 4);
        const uint32_t* buckets = (const uint32_t*)(bloom + bloom_size);
        const uint32_t* chain = buckets + nbuckets;
        if (!nbuckets || !bloom_size) return 0;
        const unsigned bits = sizeof(Addr) * 8;
        Addr word = bloom[(gh / bits) % bloom_size];
        Addr mask = ((Addr)1 << (gh % bits)) | ((Addr)1 << ((gh >> shift) % bits));
        if ((word & mask) != mask) return 0;
        uint32_t i = buckets[gh % nbuckets];
        if (i < symoffset) return 0;
        for (;; i++) {
            uint32_t ch = chain[i - symoffset];
            if ((ch | 1) == (gh | 1) && sym_ok(d, &d->syms[i], name)) return &d->syms[i];
            if (ch & 1) return 0;
        }
    }
    if (d->hash) {
        uint32_t nbucket = d->hash[0];
        const uint32_t* bucket = d->hash + 2;
        const uint32_t* chain = bucket + nbucket;
        if (!nbucket) return 0;
        for (uint32_t i = bucket[sh % nbucket]; i; i = chain[i])
            if (sym_ok(d, &d->syms[i], name)) return &d->syms[i];
    }
    return 0;
}

/* Breadth-first over d and its dependencies; returns the first definition. */
static const ElfW(Sym)* find_tree(struct dso* d, const char* name, uint32_t gh, uint32_t sh, struct dso** owner) {
    struct dso* q[64];
    int n = 0, i = 0;
    q[n++] = d;
    while (i < n) {
        struct dso* c = q[i++];
        const ElfW(Sym)* s = find_in(c, name, gh, sh);
        if (s) {
            *owner = c;
            return s;
        }
        for (int k = 0; k < c->ndeps; k++) {
            int seen = 0;
            for (int j = 0; j < n; j++) seen |= q[j] == c->deps[k];
            if (!seen && n < 64) q[n++] = c->deps[k];
        }
    }
    return 0;
}

/* The program, then RTLD_GLOBAL objects, then `self` and its dependencies (self may be 0). */
static const ElfW(Sym)* lookup(const char* name, struct dso* self, struct dso** owner) {
    uint32_t gh = gnu_hash(name), sh = sysv_hash(name);
    for (struct dso* d = &g_main; d; d = d->next) {
        if (d != &g_main && !d->global) continue;
        const ElfW(Sym)* s = find_in(d, name, gh, sh);
        if (s) {
            *owner = d;
            return s;
        }
    }
    return self ? find_tree(self, name, gh, sh, owner) : 0;
}

static void init_main(void) {
    if (g_ready) return;
    g_ready = 1;
    g_main.path = "";
    g_main.refs = 1;
    g_main.global = 1;
    g_main.nodelete = 1;
    g_main.base = __mos_load_bias;
    g_main.phdr = (const ElfW(Phdr)*)__mos_phdr;
    g_main.phnum = (int)__mos_phnum;
    for (int i = 0; i < g_main.phnum; i++)
        if (g_main.phdr[i].p_type == PT_DYNAMIC) g_main.dyn = (const ElfW(Dyn)*)(g_main.base + g_main.phdr[i].p_vaddr);
    read_dynamic(&g_main);
    g_tail = &g_main;
    g_adds = 1;
}

/* ---- loading */

static struct dso* load(const char* name, int global, int depth);

static int is_libc_name(const char* n) {
    static const char* const k[] = {"libc.so", "libm.so", "libdl.so", "libpthread.so", "librt.so", "ld-linux"};
    const char* b = strrchr(n, '/');
    b = b ? b + 1 : n;
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++)
        if (!strncmp(b, k[i], strlen(k[i]))) return 1;
    return 0;
}

static struct dso* find_loaded(const char* path, const char* name) {
    const char* b = strrchr(name, '/');
    b = b ? b + 1 : name;
    for (struct dso* d = g_main.next; d; d = d->next) {
        if (path && !strcmp(d->path, path)) return d;
        if (!strchr(name, '/') && d->soname && !strcmp(d->soname, b)) return d;
    }
    return 0;
}

/* Open name: a path as given, else in $LD_LIBRARY_PATH, /lib, /usr/lib, /usr/local/lib. */
static int open_object(const char* name, char* path, size_t n) {
    if (strchr(name, '/')) {
        snprintf(path, n, "%s", name);
        return open(name, O_RDONLY);
    }
    const char* env = getenv("LD_LIBRARY_PATH");
    char dirs[512];
    snprintf(dirs, sizeof dirs, "%s%s/lib:/usr/lib:/usr/local/lib", env ? env : "", env && *env ? ":" : "");
    for (char *s = dirs, *e; s && *s; s = e) {
        e = strchr(s, ':');
        if (e) *e++ = 0;
        if (!*s) continue;
        snprintf(path, n, "%s/%s", s, name);
        int fd = open(path, O_RDONLY);
        if (fd >= 0) return fd;
    }
    return -1;
}

static int read_at(int fd, void* buf, size_t n, off_t off) {
    unsigned char* p = buf;
    while (n) {
        ssize_t r = pread(fd, p, n, off);
        if (r <= 0) return -1;
        p += r, n -= (size_t)r, off += r;
    }
    return 0;
}

static int relocate_table(struct dso* d, const Reloc* r, size_t bytes) {
    for (size_t i = 0; i < bytes / sizeof(Reloc); i++) {
        unsigned type = R_TYPE(r[i].r_info), symi = R_SYM(r[i].r_info);
        Addr* where = (Addr*)(d->base + r[i].r_offset);
#if RELOC_HAS_ADDEND
        Addr addend = (Addr)r[i].r_addend;
#else
        Addr addend = *where;
#endif
        if (type == R_NONE) continue;
        if (type == R_RELATIVE) {
            *where = d->base + addend;
            continue;
        }
        Addr value = 0;
        if (symi) {
            const ElfW(Sym)* s = &d->syms[symi];
            const char* name = d->strs + s->st_name;
            struct dso* owner = d;
            const ElfW(Sym)* def = ST_BIND(s->st_info) == STB_LOCAL ? s : lookup(name, d, &owner);
            if (def) value = (def->st_shndx == SHN_ABS ? 0 : owner->base) + def->st_value;
            else if (ST_BIND(s->st_info) != STB_WEAK) {
                set_error("%s: undefined symbol '%s'%s", d->path, name,
                          g_main.syms ? "" : " (link the program with -rdynamic)");
                return -1;
            }
        }
        switch (type) {
        case R_ABS: *where = value + addend; break;
        case R_GLOB_DAT:
        case R_JUMP_SLOT: *where = value; break;
        default:
            set_error("%s: relocation type %u is not supported (thread-local variables?)", d->path, type);
            return -1;
        }
    }
    return 0;
}

static void relocate_relr(struct dso* d, const Addr* r, size_t bytes) {
    Addr* where = 0;
    for (size_t i = 0; i < bytes / sizeof(Addr); i++) {
        Addr e = r[i];
        if (!(e & 1)) {
            where = (Addr*)(d->base + e);
            *where++ += d->base;
        } else {
            for (Addr* p = where; (e >>= 1); p++)
                if (e & 1) *p += d->base;
            where += sizeof(Addr) * 8 - 1;
        }
    }
}

static int relocate(struct dso* d) {
    Addr rel = 0, relsz = 0, jmprel = 0, pltsz = 0, relr = 0, relrsz = 0;
    for (const ElfW(Dyn)* e = d->dyn; e->d_tag != DT_NULL; e++) {
        switch (e->d_tag) {
        case RELOC_TAG: rel = e->d_un.d_ptr; break;
        case RELOC_SZ_TAG: relsz = e->d_un.d_val; break;
        case DT_JMPREL: jmprel = e->d_un.d_ptr; break;
        case DT_PLTRELSZ: pltsz = e->d_un.d_val; break;
        case DT_RELR: relr = e->d_un.d_ptr; break;
        case DT_RELRSZ: relrsz = e->d_un.d_val; break;
        case DT_TEXTREL:
            set_error("%s: has text relocations (build it with -fPIC)", d->path);
            return -1;
        }
    }
    if (relr) relocate_relr(d, (const Addr*)(d->base + relr), relrsz);
    if (rel && relocate_table(d, (const Reloc*)(d->base + rel), relsz) < 0) return -1;
    if (jmprel && relocate_table(d, (const Reloc*)(d->base + jmprel), pltsz) < 0) return -1;
    return 0;
}

static int prot_of(unsigned f) {
    return (f & PF_R ? PROT_READ : 0) | (f & PF_W ? PROT_WRITE : 0) | (f & PF_X ? PROT_EXEC : 0);
}

/* Give each page the union of the protections of the segments on it, then RELRO read-only. */
static void protect(struct dso* d) {
    Addr lo = (Addr)d->map, hi = lo + d->map_len;
    for (Addr p = lo; p < hi; p += PAGE) {
        int prot = 0;
        for (int i = 0; i < d->phnum; i++) {
            const ElfW(Phdr)* ph = &d->phdr[i];
            if (ph->p_type != PT_LOAD) continue;
            Addr s = PG_DOWN(d->base + ph->p_vaddr), e = PG_UP(d->base + ph->p_vaddr + ph->p_memsz);
            if (p >= s && p < e) prot |= prot_of(ph->p_flags);
        }
        mprotect((void*)p, PAGE, prot ? prot : PROT_NONE);
    }
    for (int i = 0; i < d->phnum; i++) {
        const ElfW(Phdr)* ph = &d->phdr[i];
        if (ph->p_type != PT_GNU_RELRO) continue;
        Addr s = PG_DOWN(d->base + ph->p_vaddr), e = PG_DOWN(d->base + ph->p_vaddr + ph->p_memsz);
        if (e > s) mprotect((void*)s, e - s, PROT_READ);
    }
}

static void run_init(struct dso* d) {
    void (*init)(void) = 0;
    void (**arr)(void) = 0;
    size_t n = 0;
    for (const ElfW(Dyn)* e = d->dyn; e->d_tag != DT_NULL; e++) {
        switch (e->d_tag) {
        case DT_INIT: init = (void (*)(void))(d->base + e->d_un.d_ptr); break;
        case DT_FINI: d->fini = (void (*)(void))(d->base + e->d_un.d_ptr); break;
        case DT_INIT_ARRAY: arr = (void (**)(void))(d->base + e->d_un.d_ptr); break;
        case DT_INIT_ARRAYSZ: n = e->d_un.d_val / sizeof(void*); break;
        case DT_FINI_ARRAY: d->fini_array = (void (**)(void))(d->base + e->d_un.d_ptr); break;
        case DT_FINI_ARRAYSZ: d->nfini = e->d_un.d_val / sizeof(void*); break;
        }
    }
    if (init) init();
    for (size_t i = 0; i < n; i++)
        if (arr[i] && arr[i] != (void (*)(void))-1) arr[i]();
}

static void unload(struct dso* d);

static void free_dso(struct dso* d) {
    for (int i = 0; i < d->ndeps; i++) unload(d->deps[i]);
    free(d->deps);
    if (d->map) munmap(d->map, d->map_len);
    free(d->path);
    free(d);
}

static struct dso* load(const char* name, int global, int depth) {
    char path[512];
    struct dso* d = find_loaded(0, name);
    if (d) goto found;
    if (depth > 16) {
        set_error("%s: dependencies nested too deeply", name);
        return 0;
    }
    int fd = open_object(name, path, sizeof path);
    if (fd < 0) {
        set_error("%s: cannot open shared object", name);
        return 0;
    }
    if ((d = find_loaded(path, name))) {
        close(fd);
        goto found;
    }
    ElfW(Ehdr) eh;
    if (read_at(fd, &eh, sizeof eh, 0) || memcmp(eh.e_ident, "\177ELF", 4) || eh.e_ident[4] != ELFCLASS ||
        eh.e_type != ET_DYN || eh.e_machine != MACHINE || eh.e_phentsize != sizeof(ElfW(Phdr)) ||
        !eh.e_phnum || eh.e_phnum > 64) {
        close(fd);
        set_error("%s: not a shared object for this machine", path);
        return 0;
    }
    ElfW(Phdr) ph[64];
    if (read_at(fd, ph, eh.e_phnum * sizeof(ElfW(Phdr)), (off_t)eh.e_phoff)) {
        close(fd);
        set_error("%s: cannot read the program headers", path);
        return 0;
    }
    Addr lo = ~(Addr)0, hi = 0;
    const ElfW(Phdr)* dynph = 0;
    for (int i = 0; i < eh.e_phnum; i++) {
        if (ph[i].p_type == PT_DYNAMIC) dynph = &ph[i];
        if (ph[i].p_type == PT_TLS && ph[i].p_memsz) {
            close(fd);
            set_error("%s: thread-local variables in shared objects are not supported", path);
            return 0;
        }
        if (ph[i].p_type != PT_LOAD || !ph[i].p_memsz) continue;
        if (ph[i].p_vaddr < lo) lo = ph[i].p_vaddr;
        if (ph[i].p_vaddr + ph[i].p_memsz > hi) hi = ph[i].p_vaddr + ph[i].p_memsz;
    }
    if (!dynph || hi <= lo) {
        close(fd);
        set_error("%s: no loadable segments or dynamic section", path);
        return 0;
    }
    lo = PG_DOWN(lo);
    hi = PG_UP(hi);
    d = calloc(1, sizeof *d);
    if (!d || !(d->path = strdup(path))) {
        free(d);
        close(fd);
        set_error("%s: out of memory", path);
        return 0;
    }
    d->map_len = hi - lo;
    d->map = mmap(0, d->map_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (d->map == MAP_FAILED) {
        d->map = 0;
        close(fd);
        set_error("%s: out of memory", path);
        free_dso(d);
        return 0;
    }
    d->base = (Addr)d->map - lo;
    for (int i = 0; i < eh.e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD || !ph[i].p_filesz) continue;
        if (ph[i].p_filesz > ph[i].p_memsz || read_at(fd, (void*)(d->base + ph[i].p_vaddr), ph[i].p_filesz, (off_t)ph[i].p_offset)) {
            close(fd);
            set_error("%s: truncated file", path);
            free_dso(d);
            return 0;
        }
    }
    close(fd);
    /* the program headers inside the image (PT_PHDR, or the segment that holds them) */
    for (int i = 0; i < eh.e_phnum && !d->phdr; i++) {
        if (ph[i].p_type == PT_PHDR) d->phdr = (const ElfW(Phdr)*)(d->base + ph[i].p_vaddr);
        else if (ph[i].p_type == PT_LOAD && eh.e_phoff >= ph[i].p_offset &&
                 eh.e_phoff + eh.e_phnum * sizeof(ElfW(Phdr)) <= ph[i].p_offset + ph[i].p_filesz)
            d->phdr = (const ElfW(Phdr)*)(d->base + ph[i].p_vaddr + (eh.e_phoff - ph[i].p_offset));
    }
    if (!d->phdr) {
        set_error("%s: program headers are not loaded", path);
        free_dso(d);
        return 0;
    }
    d->phnum = eh.e_phnum;
    d->dyn = (const ElfW(Dyn)*)(d->base + dynph->p_vaddr);
    d->refs = 1;
    d->global = global;
    read_dynamic(d);
    if (!d->syms || !d->strs) {
        set_error("%s: no dynamic symbol table", path);
        free_dso(d);
        return 0;
    }
    /* dependencies first, so their constructors run before ours */
    for (const ElfW(Dyn)* e = d->dyn; e->d_tag != DT_NULL; e++) {
        if (e->d_tag != DT_NEEDED || is_libc_name(d->strs + e->d_un.d_val)) continue;
        struct dso* dep = load(d->strs + e->d_un.d_val, 0, depth + 1);
        struct dso** nd = dep ? realloc(d->deps, (d->ndeps + 1) * sizeof *nd) : 0;
        if (!nd) {
            if (dep) {
                unload(dep);
                set_error("%s: out of memory", path);
            }
            free_dso(d);
            return 0;
        }
        d->deps = nd;
        d->deps[d->ndeps++] = dep;
    }
    if (relocate(d) < 0) {
        free_dso(d);
        return 0;
    }
    protect(d);
    d->adds = ++g_adds;
    g_tail->next = d;
    g_tail = d;
    run_init(d);
    return d;
found:
    d->refs++;
    if (global) d->global = 1;
    return d;
}

static void unload(struct dso* d) {
    if (d == &g_main || --d->refs > 0) return;
    if (d->nodelete) {
        d->refs = 1;
        return;
    }
    for (size_t i = d->nfini; i > 0; i--)
        if (d->fini_array[i - 1] && d->fini_array[i - 1] != (void (*)(void))-1) d->fini_array[i - 1]();
    if (d->fini) d->fini();
    struct dso* p = &g_main;
    while (p->next != d) p = p->next;
    p->next = d->next;
    if (g_tail == d) g_tail = p;
    g_subs++;
    free_dso(d);
}

/* ---- the interface */

void* dlopen(const char* file, int mode) {
    pthread_mutex_lock(&g_lock);
    init_main();
    struct dso* d;
    if (!file) {
        d = &g_main;
    } else if (mode & RTLD_NOLOAD) {
        char path[512];
        d = 0;
        if (strchr(file, '/')) snprintf(path, sizeof path, "%s", file);
        d = find_loaded(strchr(file, '/') ? path : 0, file);
        if (d) {
            d->refs++;
            if (mode & RTLD_GLOBAL) d->global = 1;
        } else set_error("%s: not loaded", file);
    } else {
        d = load(file, (mode & RTLD_GLOBAL) != 0, 0);
    }
    if (d && (mode & RTLD_NODELETE)) d->nodelete = 1;
    pthread_mutex_unlock(&g_lock);
    return d;
}

static int valid(struct dso* h) {
    for (struct dso* d = &g_main; d; d = d->next)
        if (d == h) return 1;
    return 0;
}

void* dlsym(void* handle, const char* name) {
    pthread_mutex_lock(&g_lock);
    init_main();
    struct dso* owner = 0;
    const ElfW(Sym)* s = 0;
    void* r = 0;
    if (handle == RTLD_DEFAULT || handle == &g_main) {
        s = lookup(name, 0, &owner);
    } else if (valid(handle)) {
        uint32_t gh = gnu_hash(name), sh = sysv_hash(name);
        s = find_tree(handle, name, gh, sh, &owner);
    } else {
        set_error("dlsym: invalid handle");
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    if (s) r = (void*)((s->st_shndx == SHN_ABS ? 0 : owner->base) + s->st_value);
    else set_error("%s: undefined symbol", name);
    pthread_mutex_unlock(&g_lock);
    return r;
}

int dlclose(void* handle) {
    pthread_mutex_lock(&g_lock);
    init_main();
    int r = 0;
    if (!valid(handle)) {
        set_error("dlclose: invalid handle");
        r = -1;
    } else {
        unload(handle);
    }
    pthread_mutex_unlock(&g_lock);
    return r;
}

static size_t sym_count(const struct dso* d) {
    if (d->hash) return d->hash[1];
    if (!d->gnu_hash) return 0;
    const uint32_t* h = d->gnu_hash;
    uint32_t nbuckets = h[0], symoffset = h[1], bloom_size = h[2];
    const uint32_t* buckets = (const uint32_t*)((const Addr*)(h + 4) + bloom_size);
    const uint32_t* chain = buckets + nbuckets;
    uint32_t last = 0;
    for (uint32_t i = 0; i < nbuckets; i++)
        if (buckets[i] > last) last = buckets[i];
    if (last < symoffset) return symoffset;
    while (!(chain[last - symoffset] & 1)) last++;
    return last + 1;
}

static int contains(const struct dso* d, Addr a) {
    for (int i = 0; i < d->phnum; i++) {
        const ElfW(Phdr)* ph = &d->phdr[i];
        if (ph->p_type == PT_LOAD && a >= d->base + ph->p_vaddr && a < d->base + ph->p_vaddr + ph->p_memsz) return 1;
    }
    return 0;
}

int dladdr(const void* addr, Dl_info* info) {
    pthread_mutex_lock(&g_lock);
    init_main();
    Addr a = (Addr)addr;
    struct dso* d = &g_main;
    while (d && !contains(d, a)) d = d->next;
    if (!d) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    info->dli_fname = d->path;
    info->dli_fbase = d == &g_main ? (void*)__mos_load_bias : d->map;
    info->dli_sname = 0;
    info->dli_saddr = 0;
    Addr best = 0;
    size_t n = d->syms ? sym_count(d) : 0;
    for (size_t i = 1; i < n; i++) {
        const ElfW(Sym)* s = &d->syms[i];
        if (s->st_shndx == SHN_UNDEF || s->st_shndx == SHN_ABS || ST_TYPE(s->st_info) == STT_TLS) continue;
        Addr v = d->base + s->st_value;
        if (v <= a && v >= best && (a < v + s->st_size || !s->st_size)) {
            best = v;
            info->dli_sname = d->strs + s->st_name;
            info->dli_saddr = (void*)v;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return 1;
}

/* <link.h>: the program, then each loaded object (libgcc's unwinder finds PT_GNU_EH_FRAME
 * through it). */
int dl_iterate_phdr(int (*callback)(struct dl_phdr_info*, size_t, void*), void* data) {
    pthread_mutex_lock(&g_lock);
    init_main();
    int r = 0;
    for (struct dso* d = &g_main; d && !r; d = d->next) {
        if (!d->phdr) continue;
        struct dl_phdr_info info = {0};
        info.dlpi_addr = d->base;
        info.dlpi_name = d->path;
        info.dlpi_phdr = d->phdr;
        info.dlpi_phnum = (ElfW(Half))d->phnum;
        info.dlpi_adds = g_adds;
        info.dlpi_subs = g_subs;
        r = callback(&info, sizeof info, data);
    }
    pthread_mutex_unlock(&g_lock);
    return r;
}
