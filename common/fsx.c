/* Generic part of the foreign file system drivers: probing, path walking, shared helpers. */
#include "fsx.h"
#include "mos_common.h"
#include <mos/syscall.h>
#ifdef MOS_HOST_TEST
#include <string.h>
#endif

static const fsx_ops* const g_drivers[] = {&fsx_ext_ops, &fsx_ntfs_ops, &fsx_fat_ops};

const fsx_ops* fsx_probe(fsx_dev* d) {
    for (size_t i = 0; i < sizeof g_drivers / sizeof g_drivers[0]; i++)
        if (g_drivers[i]->probe(d) == 1) return g_drivers[i];
    return 0;
}

const fsx_ops* fsx_by_name(const char* n) {
    if (!strcmp(n, "vfat") || !strcmp(n, "fat") || !strcmp(n, "fat32") || !strcmp(n, "fat16") || !strcmp(n, "msdos"))
        return &fsx_fat_ops;
    if (!strcmp(n, "ext2") || !strcmp(n, "ext3") || !strcmp(n, "ext4") || !strcmp(n, "ext")) return &fsx_ext_ops;
    if (!strcmp(n, "ntfs") || !strcmp(n, "ntfs3")) return &fsx_ntfs_ops;
    return 0;
}

int fsx_mount(fsx_volume* v, const fsx_ops* ops, fsx_dev* d, int flags) {
    if (!ops) ops = fsx_probe(d);
    if (!ops) return -MOS_EINVAL;
    if (ops->probe(d) != 1) return -MOS_EINVAL;
    v->ops = ops;
    v->readonly = flags & FSX_RDONLY;
    return ops->mount(d, flags, &v->fs, &v->root);
}

int fsx_unmount(fsx_volume* v) {
    int r = v->ops->unmount(v->fs);
    v->fs = 0;
    return r;
}

/* Walk path from the root. Symbolic links inside the volume are followed for directories
 * on the way (relative and volume-absolute targets), at most 8 levels. */
static int walk_from(fsx_volume* v, uint64_t start, const char* path, uint64_t* ino, int depth) {
    uint64_t cur = start;
    const char* p = path;
    for (;;) {
        while (*p == '/') p++;
        if (!*p) break;
        const char* e = p;
        while (*e && *e != '/') e++;
        size_t len = (size_t)(e - p);
        if (len > FSX_NAME_MAX * 3) return -MOS_ENAMETOOLONG;
        if (!(len == 1 && p[0] == '.')) {
            fsx_stat st;
            int r = v->ops->getattr(v->fs, cur, &st);
            if (r) return r;
            if ((st.mode & FSX_IFMT) != FSX_IFDIR) return -MOS_ENOTDIR;
            uint64_t next;
            if ((r = v->ops->lookup(v->fs, cur, p, len, &next))) return r;
            while (*e == '/') e++;
            if (*e && v->ops->readlink) { /* an intermediate symlink: follow it */
                if ((r = v->ops->getattr(v->fs, next, &st))) return r;
                if ((st.mode & FSX_IFMT) == FSX_IFLNK) {
                    if (depth >= 8) return -MOS_EINVAL;
                    char tmp[512];
                    int n = v->ops->readlink(v->fs, next, tmp, sizeof tmp - 1);
                    if (n < 0) return n;
                    tmp[n] = 0;
                    /* volume-absolute targets start at the root, relative ones at the link's
                     * directory ("..": walk_from handles it through the driver's lookup) */
                    if ((r = walk_from(v, tmp[0] == '/' ? v->root : cur, tmp, &next, depth + 1))) return r;
                }
            }
            cur = next;
        }
        p = e;
    }
    *ino = cur;
    return 0;
}

static int walk(fsx_volume* v, const char* path, uint64_t* ino, int depth) {
    return walk_from(v, v->root, path, ino, depth);
}

int fsx_lookup(fsx_volume* v, const char* path, uint64_t* ino) { return walk(v, path, ino, 0); }

int fsx_parent(fsx_volume* v, const char* path, uint64_t* dir, const char** name, size_t* len) {
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/') n--;
    size_t s = n;
    while (s > 0 && path[s - 1] != '/') s--;
    if (s == n) return -MOS_EINVAL; /* the root, or empty */
    *name = path + s;
    *len = n - s;
    if (*len == 1 && (*name)[0] == '.') return -MOS_EINVAL;
    if (*len == 2 && (*name)[0] == '.' && (*name)[1] == '.') return -MOS_EINVAL;
    if (*len > FSX_NAME_MAX * 3) return -MOS_ENAMETOOLONG;
    char buf[1024];
    if (s >= sizeof buf) return -MOS_ENAMETOOLONG;
    memcpy(buf, path, s);
    buf[s] = 0;
    int r = walk(v, s ? buf : "/", dir, 0);
    if (r) return r;
    fsx_stat st;
    if ((r = v->ops->getattr(v->fs, *dir, &st))) return r;
    return (st.mode & FSX_IFMT) == FSX_IFDIR ? 0 : -MOS_ENOTDIR;
}

int fsx_create(fsx_volume* v, const char* path, uint32_t mode, uint64_t* ino) {
    if (v->readonly) return -MOS_EROFS;
    uint64_t dir;
    const char* name;
    size_t len;
    int r = fsx_parent(v, path, &dir, &name, &len);
    if (r) return r;
    uint64_t x;
    if (v->ops->lookup(v->fs, dir, name, len, &x) == 0) return -MOS_EEXIST;
    return v->ops->create(v->fs, dir, name, len, mode, ino ? ino : &x);
}

int fsx_remove(fsx_volume* v, const char* path, int is_dir) {
    if (v->readonly) return -MOS_EROFS;
    uint64_t dir;
    const char* name;
    size_t len;
    int r = fsx_parent(v, path, &dir, &name, &len);
    return r ? r : v->ops->remove(v->fs, dir, name, len, is_dir);
}

int fsx_rename(fsx_volume* v, const char* from, const char* to) {
    if (v->readonly) return -MOS_EROFS;
    uint64_t sd, dd, src;
    const char *sn, *dn;
    size_t sl, dl;
    int r = fsx_parent(v, from, &sd, &sn, &sl);
    if (!r) r = fsx_parent(v, to, &dd, &dn, &dl);
    if (!r) r = v->ops->lookup(v->fs, sd, sn, sl, &src);
    if (r) return r;
    /* a directory may not move into itself */
    size_t fl = strlen(from);
    if (!strncmp(to, from, fl) && to[fl] == '/') return -MOS_EINVAL;
    return v->ops->rename(v->fs, sd, sn, sl, dd, dn, dl);
}

/* ---------------------------------------------------------------- helpers */
uint64_t fsx_now(fsx_dev* d) { return d->now ? d->now(d->ctx) : 0; }

int fsx_utf16_to_utf8(const uint16_t* in, size_t n, char* out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t c = in[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && in[i + 1] >= 0xDC00 && in[i + 1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (in[i + 1] - 0xDC00);
            i++;
        }
        if (c < 0x80) {
            if (o + 1 > cap) return -1;
            out[o++] = (char)c;
        } else if (c < 0x800) {
            if (o + 2 > cap) return -1;
            out[o++] = (char)(0xC0 | (c >> 6));
            out[o++] = (char)(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            if (o + 3 > cap) return -1;
            out[o++] = (char)(0xE0 | (c >> 12));
            out[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (c & 0x3F));
        } else {
            if (o + 4 > cap) return -1;
            out[o++] = (char)(0xF0 | (c >> 18));
            out[o++] = (char)(0x80 | ((c >> 12) & 0x3F));
            out[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (c & 0x3F));
        }
    }
    return (int)o;
}

/* Decode one UTF-8 sequence; invalid bytes come out as themselves (Latin-1). */
static uint32_t utf8_next(const char* s, size_t n, size_t* i) {
    const uint8_t* p = (const uint8_t*)s;
    uint32_t c = p[*i];
    int extra = c >= 0xF8 ? 0 : c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    if (extra) {
        uint32_t v = c & (0x3F >> extra);
        size_t k;
        for (k = 1; k <= (size_t)extra; k++) {
            if (*i + k >= n || (p[*i + k] & 0xC0) != 0x80) break;
            v = v << 6 | (p[*i + k] & 0x3F);
        }
        if (k > (size_t)extra) {
            *i += (size_t)extra + 1;
            return v;
        }
    }
    (*i)++;
    return c;
}

int fsx_utf8_to_utf16(const char* in, size_t n, uint16_t* out, size_t cap) {
    size_t o = 0, i = 0;
    while (i < n) {
        uint32_t c = utf8_next(in, n, &i);
        if (c >= 0x10000) {
            if (o + 2 > cap) return -1;
            c -= 0x10000;
            out[o++] = (uint16_t)(0xD800 + (c >> 10));
            out[o++] = (uint16_t)(0xDC00 + (c & 0x3FF));
        } else {
            if (o + 1 > cap) return -1;
            out[o++] = (uint16_t)c;
        }
    }
    return (int)o;
}

uint16_t fsx_upcase16(uint16_t c) {
    if (c >= 'a' && c <= 'z') return (uint16_t)(c - 32);
    if (c < 0xE0) return c;
    if ((c >= 0xE0 && c <= 0xFE && c != 0xF7)) return (uint16_t)(c - 32);
    if (c == 0xFF) return 0x178;
    if (c >= 0x100 && c <= 0x17F) { /* Latin Extended-A: pairs, mostly even upper */
        if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E)) return (c & 1) ? c : (uint16_t)(c - 1);
        return (c & 1) ? (uint16_t)(c - 1) : c;
    }
    if (c >= 0x3B1 && c <= 0x3C9 && c != 0x3C2) return (uint16_t)(c - 32); /* Greek */
    if (c >= 0x430 && c <= 0x44F) return (uint16_t)(c - 32);                /* Cyrillic */
    if (c >= 0x450 && c <= 0x45F) return (uint16_t)(c - 80);
    if (c >= 0xFF41 && c <= 0xFF5A) return (uint16_t)(c - 32);              /* fullwidth */
    return c;
}

int fsx_name_eq_nocase(const char* a, size_t alen, const char* b, size_t blen) {
    size_t i = 0, j = 0;
    while (i < alen && j < blen) {
        uint32_t x = utf8_next(a, alen, &i), y = utf8_next(b, blen, &j);
        if (x < 0x10000) x = fsx_upcase16((uint16_t)x);
        if (y < 0x10000) y = fsx_upcase16((uint16_t)y);
        if (x != y) return 0;
    }
    return i == alen && j == blen;
}

/* Howard Hinnant's civil-date algorithms */
int64_t fsx_days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

void fsx_civil_from_days(int64_t z, int* y, unsigned* m, unsigned* d) {
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t yy = (int64_t)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = (int)(yy + (*m <= 2));
}

/* ---------------------------------------------------------------- block cache */
#define CHASH 512
#define RA_UNITS 16

typedef struct centry {
    uint64_t unit;
    struct centry *hnext, *prev, *next; /* hash chain; LRU list (head = most recent) */
    uint8_t valid, dirty;
    uint8_t* data;
} centry;

struct fsx_cache {
    fsx_dev* d;
    uint32_t bsize, spu; /* bytes and sectors per unit */
    uint32_t n;
    centry* e;
    centry* hash[CHASH];
    centry lru; /* sentinel */
    uint32_t ndirty;
    uint8_t* tmp; /* RA_UNITS units, for read-ahead and merged flushes */
};

static void lru_unlink(centry* e) {
    e->prev->next = e->next;
    e->next->prev = e->prev;
}
static void lru_front(fsx_cache* c, centry* e) {
    e->next = c->lru.next;
    e->prev = &c->lru;
    c->lru.next->prev = e;
    c->lru.next = e;
}

fsx_cache* fsx_cache_new(fsx_dev* d, uint32_t bsize, uint32_t nunits) {
    fsx_cache* c = (fsx_cache*)d->alloc(sizeof *c);
    if (!c) return 0;
    memset(c, 0, sizeof *c);
    c->d = d;
    c->bsize = bsize;
    c->spu = bsize / 512;
    c->n = nunits;
    c->lru.next = c->lru.prev = &c->lru;
    c->e = (centry*)d->alloc(sizeof(centry) * nunits);
    c->tmp = (uint8_t*)d->alloc((size_t)bsize * RA_UNITS);
    if (!c->e || !c->tmp) goto fail;
    memset(c->e, 0, sizeof(centry) * nunits);
    for (uint32_t i = 0; i < nunits; i++) {
        c->e[i].data = (uint8_t*)d->alloc(bsize);
        if (!c->e[i].data) goto fail;
        c->e[i].prev = c->e[i].next = &c->e[i];
        lru_front(c, &c->e[i]);
    }
    return c;
fail:
    fsx_cache_free(c);
    return 0;
}

void fsx_cache_free(fsx_cache* c) {
    if (!c) return;
    fsx_dev* d = c->d;
    if (c->e) {
        for (uint32_t i = 0; i < c->n; i++)
            if (c->e[i].data) d->free(c->e[i].data);
        d->free(c->e);
    }
    if (c->tmp) d->free(c->tmp);
    d->free(c);
}

static centry* c_lookup(fsx_cache* c, uint64_t u) {
    for (centry* e = c->hash[u % CHASH]; e; e = e->hnext)
        if (e->unit == u) return e;
    return 0;
}

static void c_unhash(fsx_cache* c, centry* e) {
    centry** pp = &c->hash[e->unit % CHASH];
    while (*pp && *pp != e) pp = &(*pp)->hnext;
    if (*pp) *pp = e->hnext;
    e->valid = 0;
}

static int dev_rd(fsx_cache* c, uint64_t u, uint32_t cnt, void* buf) {
    if ((u + cnt) * c->spu > c->d->sectors) return -MOS_EIO;
    return c->d->read(c->d->ctx, u * c->spu, cnt * c->spu, buf);
}
static int dev_wr(fsx_cache* c, uint64_t u, uint32_t cnt, const void* buf) {
    if ((u + cnt) * c->spu > c->d->sectors) return -MOS_EIO;
    return c->d->write(c->d->ctx, u * c->spu, cnt * c->spu, buf);
}

static int cmp_unit(const void* a, const void* b) {
    uint64_t x = (*(centry* const*)a)->unit, y = (*(centry* const*)b)->unit;
    return x < y ? -1 : x > y;
}

int fsx_cache_flush(fsx_cache* c) {
    if (!c->ndirty) return 0;
    /* collect dirty entries, sort by unit (insertion sort on a small array of pointers) */
    centry** v = (centry**)c->d->alloc(sizeof(centry*) * c->ndirty);
    if (!v) return -MOS_ENOMEM;
    uint32_t k = 0;
    for (uint32_t i = 0; i < c->n && k < c->ndirty; i++)
        if (c->e[i].dirty) v[k++] = &c->e[i];
    for (uint32_t i = 1; i < k; i++) {
        centry* t = v[i];
        uint32_t j = i;
        for (; j > 0 && cmp_unit(&v[j - 1], &t) > 0; j--) v[j] = v[j - 1];
        v[j] = t;
    }
    int r = 0;
    for (uint32_t i = 0; i < k;) {
        uint32_t run = 1;
        while (i + run < k && run < RA_UNITS && v[i + run]->unit == v[i]->unit + run) run++;
        const void* src = v[i]->data;
        if (run > 1) {
            for (uint32_t j = 0; j < run; j++) memcpy(c->tmp + (size_t)j * c->bsize, v[i + j]->data, c->bsize);
            src = c->tmp;
        }
        if ((r = dev_wr(c, v[i]->unit, run, src))) break;
        for (uint32_t j = 0; j < run; j++) v[i + j]->dirty = 0;
        c->ndirty -= run;
        i += run;
    }
    c->d->free(v);
    return r;
}

/* a free entry: least recently used clean one (flushing everything if all are dirty) */
static centry* c_victim(fsx_cache* c) {
    for (centry* e = c->lru.prev; e != &c->lru; e = e->prev)
        if (!e->dirty) {
            if (e->valid) c_unhash(c, e);
            return e;
        }
    if (fsx_cache_flush(c)) return 0;
    centry* e = c->lru.prev;
    if (e->valid) c_unhash(c, e);
    return e;
}

static void c_insert(fsx_cache* c, centry* e, uint64_t u) {
    e->unit = u;
    e->valid = 1;
    e->dirty = 0;
    e->hnext = c->hash[u % CHASH];
    c->hash[u % CHASH] = e;
    lru_unlink(e);
    lru_front(c, e);
}

/* the cached unit u, reading it (and up to RA_UNITS-1 following uncached units) on a miss */
static centry* c_get(fsx_cache* c, uint64_t u, int fill, int* err) {
    centry* e = c_lookup(c, u);
    if (e) {
        lru_unlink(e);
        lru_front(c, e);
        return e;
    }
    if (!fill) {
        if (!(e = c_victim(c))) {
            *err = -MOS_EIO;
            return 0;
        }
        c_insert(c, e, u);
        return e;
    }
    uint64_t total = c->d->sectors / c->spu;
    uint32_t ra = 1;
    while (ra < RA_UNITS && ra < c->n / 4 && u + ra < total && !c_lookup(c, u + ra)) ra++;
    int r = 0;
    /* victims must come without a flush: the flush reuses tmp */
    if (c->ndirty + ra >= c->n && (r = fsx_cache_flush(c))) {
        *err = r;
        return 0;
    }
    r = dev_rd(c, u, ra, c->tmp);
    if (r) {
        *err = r;
        return 0;
    }
    centry* first = 0;
    for (uint32_t i = 0; i < ra; i++) {
        centry* x = c_victim(c);
        if (!x) break;
        memcpy(x->data, c->tmp + (size_t)i * c->bsize, c->bsize);
        c_insert(c, x, u + i);
        if (i == 0) first = x;
    }
    if (first) { /* the unit asked for is the most recent */
        lru_unlink(first);
        lru_front(c, first);
    } else {
        *err = -MOS_EIO;
    }
    return first;
}

int fsx_cread(fsx_cache* c, uint64_t byte, void* buf, size_t n) {
    uint8_t* out = (uint8_t*)buf;
    while (n) {
        uint64_t u = byte / c->bsize;
        uint32_t off = (uint32_t)(byte % c->bsize);
        size_t take = c->bsize - off < n ? c->bsize - off : n;
        int err = 0;
        centry* e = c_get(c, u, 1, &err);
        if (!e) return err;
        memcpy(out, e->data + off, take);
        out += take;
        byte += take;
        n -= take;
    }
    return 0;
}

int fsx_cwrite(fsx_cache* c, uint64_t byte, const void* buf, size_t n) {
    const uint8_t* in = (const uint8_t*)buf;
    while (n) {
        uint64_t u = byte / c->bsize;
        uint32_t off = (uint32_t)(byte % c->bsize);
        size_t take = c->bsize - off < n ? c->bsize - off : n;
        int err = 0;
        centry* e = c_get(c, u, take != c->bsize, &err);
        if (!e) return err;
        memcpy(e->data + off, in, take);
        if (!e->dirty) {
            e->dirty = 1;
            c->ndirty++;
        }
        in += take;
        byte += take;
        n -= take;
    }
    return 0;
}

int fsx_czero(fsx_cache* c, uint64_t byte, uint64_t n) {
    /* whole units in the middle go straight to the device */
    while (n) {
        uint32_t off = (uint32_t)(byte % c->bsize);
        if (off == 0 && n >= c->bsize) {
            uint64_t units = n / c->bsize;
            uint32_t cnt = units > RA_UNITS ? RA_UNITS : (uint32_t)units;
            memset(c->tmp, 0, (size_t)cnt * c->bsize);
            int r = fsx_cwrite_units(c, byte / c->bsize, cnt, c->tmp);
            if (r) return r;
            byte += (uint64_t)cnt * c->bsize;
            n -= (uint64_t)cnt * c->bsize;
            continue;
        }
        static const uint8_t zeros[512];
        size_t take = c->bsize - off < n ? c->bsize - off : (size_t)n;
        if (take > sizeof zeros) take = sizeof zeros;
        int r = fsx_cwrite(c, byte, zeros, take);
        if (r) return r;
        byte += take;
        n -= take;
    }
    return 0;
}

int fsx_cread_units(fsx_cache* c, uint64_t unit, uint32_t count, void* buf) {
    uint8_t* out = (uint8_t*)buf;
    uint32_t i = 0;
    while (i < count) {
        centry* e = c_lookup(c, unit + i);
        if (e) {
            memcpy(out + (size_t)i * c->bsize, e->data, c->bsize);
            i++;
            continue;
        }
        uint32_t run = 1;
        while (i + run < count && !c_lookup(c, unit + i + run)) run++;
        int r = dev_rd(c, unit + i, run, out + (size_t)i * c->bsize);
        if (r) return r;
        i += run;
    }
    return 0;
}

int fsx_cwrite_units(fsx_cache* c, uint64_t unit, uint32_t count, const void* buf) {
    const uint8_t* in = (const uint8_t*)buf;
    int r = dev_wr(c, unit, count, buf);
    if (r) return r;
    for (uint32_t i = 0; i < count; i++) {
        centry* e = c_lookup(c, unit + i);
        if (!e) continue;
        memcpy(e->data, in + (size_t)i * c->bsize, c->bsize);
        if (e->dirty) {
            e->dirty = 0;
            c->ndirty--;
        }
    }
    return 0;
}

void fsx_cache_forget(fsx_cache* c, uint64_t unit, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        centry* e = c_lookup(c, unit + i);
        if (!e) continue;
        if (e->dirty) {
            e->dirty = 0;
            c->ndirty--;
        }
        c_unhash(c, e);
        lru_unlink(e); /* to the back: reused first */
        e->prev = c->lru.prev;
        e->next = &c->lru;
        c->lru.prev->next = e;
        c->lru.prev = e;
    }
}
