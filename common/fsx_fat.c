/* FAT12 / FAT16 / FAT32 with VFAT long names, read and write.
 *
 * Written from the on-disk format (Microsoft's FAT specification): BPB, FAT chains,
 * 32-byte directory entries, long-name entries with the short-name checksum, FSInfo.
 *
 * FAT has no inode numbers, so the driver keeps a node table: each file or directory it
 * has seen gets a number for the life of the mount, mapped to the position of its short
 * directory entry (which moves on rename). A file deleted while open keeps its cluster
 * chain, in memory, until release(). Names compare case-insensitively; short names are
 * CP437. Timestamps are stored as UTC. */
#include "fsx.h"
#include "mos_common.h"
#include <mos/syscall.h>
#ifdef MOS_HOST_TEST
#include <string.h>
#endif

#define ATTR_RO 0x01
#define ATTR_HIDDEN 0x02
#define ATTR_SYSTEM 0x04
#define ATTR_VOLUME 0x08
#define ATTR_DIR 0x10
#define ATTR_ARCHIVE 0x20
#define ATTR_LFN 0x0F

#define NHASH 256
#define ROOT_INO 1

typedef struct fnode {
    uint64_t ino;
    uint64_t pos;    /* byte offset of the short entry; 0 for the root and orphans */
    uint64_t parent; /* ino of the directory */
    uint32_t hint_idx, hint_clus; /* last (cluster index, cluster) found in the chain */
    uint8_t orphan;               /* no name left; chain kept until release */
    uint32_t o_first, o_size;
    struct fnode *hino, *hpos;
} fnode;

typedef struct fat {
    fsx_dev* d;
    fsx_cache* c;
    int type; /* 12, 16, 32 */
    int ro;
    uint32_t bps, spc, csize;
    uint32_t rsvd, nfats, fatsz, root_ents;
    uint64_t root_sec, data_sec;
    uint32_t nclus; /* valid clusters are 2 .. nclus + 1 */
    uint32_t root_clus, fsinfo;
    uint16_t ext_flags;
    uint32_t free_count, next_free;
    int fsinfo_dirty;
    uint64_t next_ino;
    fnode root;
    fnode* by_ino[NHASH];
    fnode* by_pos[NHASH];
    char label[12];
} fat;

static uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void wr16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static void wr32(uint8_t* p, uint32_t v) {
    wr16(p, (uint16_t)v);
    wr16(p + 2, (uint16_t)(v >> 16));
}

/* ---------------------------------------------------------------- CP437 */
static const uint16_t cp437_hi[128] = {
    0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7, 0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE,
    0x00EC, 0x00C4, 0x00C5, 0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9, 0x00FF, 0x00D6,
    0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192, 0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA,
    0x00BA, 0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB, 0x2591, 0x2592, 0x2593, 0x2502,
    0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510, 0x2514,
    0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F, 0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550,
    0x256C, 0x2567, 0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B, 0x256A, 0x2518, 0x250C,
    0x2588, 0x2584, 0x258C, 0x2590, 0x2580, 0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4,
    0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229, 0x2261, 0x00B1, 0x2265, 0x2264, 0x2320,
    0x2321, 0x00F7, 0x2248, 0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0};

/* ---------------------------------------------------------------- FAT entries */
static uint64_t fat_base(fat* f, uint32_t copy) { return ((uint64_t)f->rsvd + (uint64_t)copy * f->fatsz) * f->bps; }
static uint32_t active_fat(fat* f) { return (f->type == 32 && (f->ext_flags & 0x80)) ? (f->ext_flags & 0xF) : 0; }
static uint32_t eoc(fat* f) { return f->type == 32 ? 0x0FFFFFFFu : f->type == 16 ? 0xFFFFu : 0xFFFu; }
static int valid_clus(fat* f, uint32_t c) { return c >= 2 && c < f->nclus + 2; }

static int fat_get(fat* f, uint32_t clus, uint32_t* out) {
    uint8_t b[4];
    uint64_t base = fat_base(f, active_fat(f));
    int r;
    if (f->type == 32) {
        if ((r = fsx_cread(f->c, base + (uint64_t)clus * 4, b, 4))) return r;
        *out = rd32(b) & 0x0FFFFFFF;
    } else if (f->type == 16) {
        if ((r = fsx_cread(f->c, base + (uint64_t)clus * 2, b, 2))) return r;
        *out = rd16(b);
    } else {
        if ((r = fsx_cread(f->c, base + clus + clus / 2, b, 2))) return r;
        uint16_t v = rd16(b);
        *out = clus & 1 ? v >> 4 : v & 0xFFF;
    }
    return 0;
}

static int fat_set(fat* f, uint32_t clus, uint32_t val) {
    uint32_t first = 0, last = f->nfats;
    if (f->type == 32 && (f->ext_flags & 0x80)) first = active_fat(f), last = first + 1;
    for (uint32_t k = first; k < last; k++) {
        uint64_t base = fat_base(f, k);
        uint8_t b[4];
        int r;
        if (f->type == 32) {
            if ((r = fsx_cread(f->c, base + (uint64_t)clus * 4, b, 4))) return r;
            wr32(b, (rd32(b) & 0xF0000000u) | (val & 0x0FFFFFFF));
            r = fsx_cwrite(f->c, base + (uint64_t)clus * 4, b, 4);
        } else if (f->type == 16) {
            wr16(b, (uint16_t)val);
            r = fsx_cwrite(f->c, base + (uint64_t)clus * 2, b, 2);
        } else {
            uint64_t o = base + clus + clus / 2;
            if ((r = fsx_cread(f->c, o, b, 2))) return r;
            uint16_t v = rd16(b);
            v = clus & 1 ? (uint16_t)((v & 0x000F) | (val & 0xFFF) << 4) : (uint16_t)((v & 0xF000) | (val & 0xFFF));
            wr16(b, v);
            r = fsx_cwrite(f->c, o, b, 2);
        }
        if (r) return r;
    }
    return 0;
}

/* Count free clusters with large direct reads of the active FAT. */
static int count_free(fat* f) {
    uint32_t n = 0;
    uint64_t bytes = f->type == 32 ? (uint64_t)(f->nclus + 2) * 4
                     : f->type == 16 ? (uint64_t)(f->nclus + 2) * 2
                                     : (uint64_t)(f->nclus + 2) * 3 / 2 + 1;
    uint32_t chunk_units = 65536 / f->bps;
    uint8_t* buf = (uint8_t*)f->d->alloc((size_t)chunk_units * f->bps + 4);
    if (!buf) return -MOS_ENOMEM;
    uint64_t base_unit = fat_base(f, active_fat(f)) / f->bps;
    uint64_t total_units = (bytes + f->bps - 1) / f->bps;
    if (f->type == 12) { /* small: read it all through the cache */
        for (uint32_t c = 2; c < f->nclus + 2; c++) {
            uint32_t v;
            int r = fat_get(f, c, &v);
            if (r) {
                f->d->free(buf);
                return r;
            }
            n += v == 0;
        }
    } else {
        uint32_t clus = 0;
        for (uint64_t u = 0; u < total_units; u += chunk_units) {
            uint32_t cnt = (uint32_t)(total_units - u < chunk_units ? total_units - u : chunk_units);
            int r = fsx_cread_units(f->c, base_unit + u, cnt, buf);
            if (r) {
                f->d->free(buf);
                return r;
            }
            uint32_t per = f->type == 32 ? 4 : 2;
            for (uint32_t o = 0; o + per <= cnt * f->bps; o += per, clus++) {
                if (clus < 2 || clus >= f->nclus + 2) continue;
                uint32_t v = per == 4 ? rd32(buf + o) & 0x0FFFFFFF : rd16(buf + o);
                n += v == 0;
            }
        }
    }
    f->d->free(buf);
    f->free_count = n;
    return 0;
}

/* One free cluster, marked end-of-chain and linked after prev (if any). */
static int alloc_clus(fat* f, uint32_t prev, uint32_t* out) {
    if (f->free_count == 0) return -MOS_ENOSPC;
    uint32_t start = valid_clus(f, f->next_free) ? f->next_free : 2;
    uint32_t c = start;
    for (uint32_t i = 0; i < f->nclus; i++) {
        uint32_t v;
        int r = fat_get(f, c, &v);
        if (r) return r;
        if (v == 0) {
            if ((r = fat_set(f, c, eoc(f)))) return r;
            if (prev && (r = fat_set(f, prev, c))) return r;
            if (f->free_count != 0xFFFFFFFFu) f->free_count--;
            f->next_free = c + 1;
            f->fsinfo_dirty = 1;
            *out = c;
            return 0;
        }
        if (++c >= f->nclus + 2) c = 2;
    }
    f->free_count = 0;
    return -MOS_ENOSPC;
}

static int free_chain(fat* f, uint32_t c) {
    uint32_t guard = 0;
    while (valid_clus(f, c) && guard++ <= f->nclus) {
        uint32_t next;
        int r = fat_get(f, c, &next);
        if (r) return r;
        if ((r = fat_set(f, c, 0))) return r;
        if (f->free_count != 0xFFFFFFFFu) f->free_count++;
        if (c < f->next_free) f->next_free = c;
        f->fsinfo_dirty = 1;
        c = next;
    }
    return 0;
}

static uint64_t clus_byte(fat* f, uint32_t c) { return (f->data_sec + (uint64_t)(c - 2) * f->spc) * f->bps; }

/* ---------------------------------------------------------------- node table */
static fnode* node_by_ino(fat* f, uint64_t ino) {
    if (ino == ROOT_INO) return &f->root;
    for (fnode* n = f->by_ino[ino % NHASH]; n; n = n->hino)
        if (n->ino == ino) return n;
    return 0;
}

static void pos_unhash(fat* f, fnode* n) {
    if (!n->pos) return;
    fnode** pp = &f->by_pos[(n->pos / 32) % NHASH];
    while (*pp && *pp != n) pp = &(*pp)->hpos;
    if (*pp) *pp = n->hpos;
    n->pos = 0;
}

static void pos_hash(fat* f, fnode* n, uint64_t pos) {
    n->pos = pos;
    n->hpos = f->by_pos[(pos / 32) % NHASH];
    f->by_pos[(pos / 32) % NHASH] = n;
}

static fnode* node_for_pos(fat* f, uint64_t pos, uint64_t parent) {
    for (fnode* n = f->by_pos[(pos / 32) % NHASH]; n; n = n->hpos)
        if (n->pos == pos) return n;
    fnode* n = (fnode*)f->d->alloc(sizeof *n);
    if (!n) return 0;
    memset(n, 0, sizeof *n);
    n->ino = f->next_ino++;
    n->parent = parent;
    n->hino = f->by_ino[n->ino % NHASH];
    f->by_ino[n->ino % NHASH] = n;
    pos_hash(f, n, pos);
    return n;
}

static void node_drop(fat* f, fnode* n) {
    if (n == &f->root) return;
    pos_unhash(f, n);
    fnode** pp = &f->by_ino[n->ino % NHASH];
    while (*pp && *pp != n) pp = &(*pp)->hino;
    if (*pp) *pp = n->hino;
    f->d->free(n);
}

/* first cluster, size and attributes of a node (the root has no entry) */
static int node_meta(fat* f, fnode* n, uint32_t* first, uint32_t* size, uint8_t* attr, uint8_t* ent) {
    uint8_t e[32];
    if (n == &f->root) {
        *first = f->type == 32 ? f->root_clus : 0;
        *size = 0;
        if (attr) *attr = ATTR_DIR;
        if (ent) memset(ent, 0, 32);
        return 0;
    }
    if (n->orphan) {
        *first = n->o_first;
        *size = n->o_size;
        if (attr) *attr = 0;
        if (ent) memset(ent, 0, 32);
        return 0;
    }
    int r = fsx_cread(f->c, n->pos, e, 32);
    if (r) return r;
    *first = rd16(e + 26) | (f->type == 32 ? (uint32_t)rd16(e + 20) << 16 : 0);
    *size = rd32(e + 28);
    if (attr) *attr = e[11];
    if (ent) memcpy(ent, e, 32);
    return 0;
}

static void dos_time(uint64_t t, uint16_t* time, uint16_t* date) {
    int64_t days = (int64_t)(t / 86400);
    uint32_t s = (uint32_t)(t % 86400);
    int y;
    unsigned m, d;
    fsx_civil_from_days(days, &y, &m, &d);
    if (y < 1980) y = 1980, m = 1, d = 1, s = 0;
    if (y > 2107) y = 2107, m = 12, d = 31, s = 86399;
    *time = (uint16_t)((s / 3600) << 11 | ((s / 60) % 60) << 5 | (s % 60) / 2);
    *date = (uint16_t)((y - 1980) << 9 | m << 5 | d);
}

static uint64_t unix_time(uint16_t time, uint16_t date) {
    if (!date) return 0;
    int y = 1980 + (date >> 9);
    unsigned m = (date >> 5) & 15, d = date & 31;
    if (m < 1 || m > 12 || d < 1) return 0;
    return (uint64_t)fsx_days_from_civil(y, m, d) * 86400 + (time >> 11) * 3600 + ((time >> 5) & 63) * 60 +
           (time & 31) * 2;
}

static int node_set_meta(fat* f, fnode* n, uint32_t first, uint32_t size, int touch) {
    if (n == &f->root) return 0;
    if (n->orphan) {
        n->o_first = first;
        n->o_size = size;
        return 0;
    }
    uint8_t e[32];
    int r = fsx_cread(f->c, n->pos, e, 32);
    if (r) return r;
    wr16(e + 26, (uint16_t)first);
    if (f->type == 32) wr16(e + 20, (uint16_t)(first >> 16));
    if (!(e[11] & ATTR_DIR)) wr32(e + 28, size);
    if (touch) {
        uint16_t t, dt;
        dos_time(fsx_now(f->d), &t, &dt);
        wr16(e + 22, t);
        wr16(e + 24, dt);
        wr16(e + 18, dt);
        if (!(e[11] & ATTR_DIR)) e[11] |= ATTR_ARCHIVE;
    }
    return fsx_cwrite(f->c, n->pos, e, 32);
}

/* The cluster holding cluster index idx of n's chain (0 = beyond the end). */
static int chain_at(fat* f, fnode* n, uint32_t first, uint32_t idx, uint32_t* out) {
    uint32_t c = first, i = 0;
    if (n && n->hint_clus && n->hint_idx <= idx) c = n->hint_clus, i = n->hint_idx;
    while (i < idx) {
        if (!valid_clus(f, c)) {
            *out = 0;
            return 0;
        }
        uint32_t next;
        int r = fat_get(f, c, &next);
        if (r) return r;
        c = next;
        i++;
    }
    if (!valid_clus(f, c)) {
        *out = 0;
        return 0;
    }
    if (n) n->hint_idx = idx, n->hint_clus = c;
    *out = c;
    return 0;
}

/* ---------------------------------------------------------------- directories */
typedef struct dent {
    char name[FSX_NAME_MAX * 3 + 1];
    char sname[40];
    uint64_t pos;       /* short entry */
    uint32_t first_idx; /* first slot of the set (long-name entries) */
    uint32_t idx;       /* short entry slot */
    uint8_t e[32];
} dent;

/* Byte position of slot idx in a directory starting at cluster first (0: FAT12/16 root);
 * 0 when idx is past the end. *hc / *hi carry a chain position between calls. */
static int slot_pos(fat* f, uint32_t first, uint32_t idx, uint32_t* hc, uint32_t* hi, uint64_t* pos) {
    if (first == 0) {
        *pos = idx < f->root_ents ? f->root_sec * f->bps + (uint64_t)idx * 32 : 0;
        return 0;
    }
    uint32_t epc = f->csize / 32, ci = idx / epc;
    uint32_t c = first, i = 0;
    if (*hc && *hi <= ci) c = *hc, i = *hi;
    while (i < ci) {
        uint32_t next;
        int r = fat_get(f, c, &next);
        if (r) return r;
        if (!valid_clus(f, next)) {
            *pos = 0;
            return 0;
        }
        c = next;
        i++;
    }
    if (!valid_clus(f, c)) {
        *pos = 0;
        return 0;
    }
    *hc = c;
    *hi = ci;
    *pos = clus_byte(f, c) + (uint64_t)(idx % epc) * 32;
    return 0;
}

static uint8_t sfn_checksum(const uint8_t* n) {
    uint8_t s = 0;
    for (int i = 0; i < 11; i++) s = (uint8_t)(((s & 1) << 7) + (s >> 1) + n[i]);
    return s;
}

static int put_utf8(char* out, int o, int cap, uint32_t c) {
    uint16_t u = (uint16_t)c;
    char tmp[4];
    int n = fsx_utf16_to_utf8(&u, 1, tmp, sizeof tmp);
    if (n < 0 || o + n >= cap) return o;
    memcpy(out + o, tmp, (size_t)n);
    return o + n;
}

static void short_name(const uint8_t* e, char* out, int cap) {
    int o = 0;
    int lb = e[12] & 0x08, le = e[12] & 0x10;
    int bl = 8, el = 3;
    while (bl > 0 && e[bl - 1] == ' ') bl--;
    while (el > 0 && e[8 + el - 1] == ' ') el--;
    for (int i = 0; i < bl; i++) {
        uint8_t ch = (i == 0 && e[0] == 0x05) ? 0xE5 : e[i];
        uint32_t u = ch < 0x80 ? (lb && ch >= 'A' && ch <= 'Z' ? ch + 32u : ch) : cp437_hi[ch - 0x80];
        o = put_utf8(out, o, cap, u);
    }
    if (el) {
        o = put_utf8(out, o, cap, '.');
        for (int i = 0; i < el; i++) {
            uint8_t ch = e[8 + i];
            uint32_t u = ch < 0x80 ? (le && ch >= 'A' && ch <= 'Z' ? ch + 32u : ch) : cp437_hi[ch - 0x80];
            o = put_utf8(out, o, cap, u);
        }
    }
    out[o] = 0;
}

/* Next entry at or after *idx: 1 = found (and *idx moves past it), 0 = end, <0 error.
 * Volume labels, "." and ".." are skipped. */
typedef struct dhint {
    uint32_t hc, hi;
} dhint;

static int dir_next(fat* f, uint32_t first, uint32_t* idx, dent* out, dhint* h) {
    uint16_t lfn[20 * 13 + 1];
    int expect = 0, nslots = 0;
    uint8_t cks = 0;
    uint32_t lfn_start = 0;
    for (;; (*idx)++) {
        uint64_t pos;
        int r = slot_pos(f, first, *idx, &h->hc, &h->hi, &pos);
        if (r) return r;
        if (!pos) return 0;
        uint8_t e[32];
        if ((r = fsx_cread(f->c, pos, e, 32))) return r;
        if (e[0] == 0) return 0;
        if (e[0] == 0xE5) {
            expect = 0;
            continue;
        }
        if ((e[11] & 0x3F) == ATTR_LFN) {
            int ord = e[0] & 0x1F;
            if (e[0] & 0x40) {
                if (ord < 1 || ord > 20) {
                    expect = 0;
                    continue;
                }
                expect = ord;
                nslots = ord;
                cks = e[13];
                lfn_start = *idx;
                for (int i = 0; i < 20 * 13 + 1; i++) lfn[i] = 0;
            } else if (!expect || ord != expect - 1 || e[13] != cks) {
                expect = 0;
                continue;
            } else {
                expect = ord;
            }
            uint16_t* dst = lfn + (ord - 1) * 13;
            static const uint8_t offs[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
            for (int i = 0; i < 13; i++) dst[i] = rd16(e + offs[i]);
            continue;
        }
        if (e[11] & ATTR_VOLUME) {
            expect = 0;
            continue;
        }
        if (e[0] == '.' && (e[1] == ' ' || (e[1] == '.' && e[2] == ' '))) {
            expect = 0;
            continue;
        }
        short_name(e, out->sname, sizeof out->sname);
        int have_lfn = expect == 1 && cks == sfn_checksum(e);
        out->name[0] = 0;
        if (have_lfn) {
            int len = 0;
            while (len < nslots * 13 && lfn[len] && lfn[len] != 0xFFFF) len++;
            int n = fsx_utf16_to_utf8(lfn, (size_t)len, out->name, sizeof out->name - 1);
            if (n > 0) out->name[n] = 0;
            else have_lfn = 0;
        }
        if (!have_lfn) strcpy(out->name, out->sname);
        out->pos = pos;
        out->idx = *idx;
        out->first_idx = have_lfn ? lfn_start : *idx;
        memcpy(out->e, e, 32);
        (*idx)++;
        return 1;
    }
}

static int dir_first(fat* f, fnode* n, uint32_t* first) {
    uint32_t size;
    uint8_t attr;
    int r = node_meta(f, n, first, &size, &attr, 0);
    if (r) return r;
    if (!(attr & ATTR_DIR)) return -MOS_ENOTDIR;
    return (n != &f->root || f->type == 32) && !valid_clus(f, *first) ? -MOS_EIO : 0;
}

static int find(fat* f, fnode* dir, const char* name, size_t len, dent* out) {
    uint32_t first, idx = 0;
    dhint h = {0, 0};
    int r = dir_first(f, dir, &first);
    if (r) return r;
    for (;;) {
        r = dir_next(f, first, &idx, out, &h);
        if (r < 0) return r;
        if (r == 0) return -MOS_ENOENT;
        if (fsx_name_eq_nocase(out->name, strlen(out->name), name, len) ||
            fsx_name_eq_nocase(out->sname, strlen(out->sname), name, len))
            return 0;
    }
}

/* ---------------------------------------------------------------- short-name generation */
static int sfn_char_ok(uint8_t c) {
    if (c >= 'A' && c <= 'Z') return 1;
    if (c >= '0' && c <= '9') return 1;
    return c && strchr("!#$%&'()-@^_`{}~", c) != 0;
}

/* A name that is a valid 8.3 name by itself (each part all upper or all lower case):
 * returns 1 and fills sfn and the NT case byte. */
static int exact_83(const char* name, size_t len, uint8_t* sfn, uint8_t* nt) {
    size_t dot = len;
    for (size_t i = 0; i < len; i++)
        if (name[i] == '.') {
            if (dot != len) return 0;
            dot = i;
        }
    size_t bl = dot, el = dot == len ? 0 : len - dot - 1;
    if (bl < 1 || bl > 8 || el > 3 || (dot != len && el == 0)) return 0;
    memset(sfn, ' ', 11);
    *nt = 0;
    int lo[2] = {0, 0}, up[2] = {0, 0};
    for (size_t i = 0; i < len; i++) {
        if (i == dot) continue;
        int part = i > dot;
        uint8_t c = (uint8_t)name[i];
        if (c >= 'a' && c <= 'z') lo[part] = 1, c = (uint8_t)(c - 32);
        else if (c >= 'A' && c <= 'Z') up[part] = 1;
        if (!sfn_char_ok(c)) return 0;
        if (part) sfn[8 + (i - dot - 1)] = c;
        else sfn[i] = c;
    }
    if ((lo[0] && up[0]) || (lo[1] && up[1])) return 0;
    if (lo[0]) *nt |= 0x08;
    if (lo[1]) *nt |= 0x10;
    if (sfn[0] == 0xE5) sfn[0] = 0x05;
    return 1;
}

static int sfn_exists(fat* f, uint32_t first, const uint8_t* sfn) {
    uint32_t hc = 0, hi = 0;
    for (uint32_t idx = 0;; idx++) {
        uint64_t pos;
        uint8_t e[32];
        int r = slot_pos(f, first, idx, &hc, &hi, &pos);
        if (r) return r;
        if (!pos) return 0;
        if ((r = fsx_cread(f->c, pos, e, 32))) return r;
        if (e[0] == 0) return 0;
        if (e[0] == 0xE5 || (e[11] & 0x3F) == ATTR_LFN) continue;
        if (!memcmp(e, sfn, 11)) return 1;
    }
}

static int make_sfn(fat* f, uint32_t first, const char* name, size_t len, uint8_t* sfn) {
    char base[9], ext[4];
    size_t bl = 0, el = 0;
    size_t dot = len;
    for (size_t i = len; i > 0; i--)
        if (name[i - 1] == '.') {
            dot = i - 1;
            break;
        }
    if (dot == 0) dot = len; /* a leading dot is not an extension */
    for (size_t i = 0; i < dot && bl < 8; i++) {
        uint8_t c = (uint8_t)name[i];
        if (c == ' ' || c == '.') continue;
        if (c >= 'a' && c <= 'z') c = (uint8_t)(c - 32);
        if (c >= 0x80) {
            while (i + 1 < dot && ((uint8_t)name[i + 1] & 0xC0) == 0x80) i++; /* one '_' per character */
            c = '_';
        }
        base[bl++] = sfn_char_ok(c) ? (char)c : '_';
    }
    for (size_t i = dot + 1; i < len && el < 3; i++) {
        uint8_t c = (uint8_t)name[i];
        if (c == ' ' || c == '.') continue;
        if (c >= 'a' && c <= 'z') c = (uint8_t)(c - 32);
        if (c >= 0x80) {
            while (i + 1 < len && ((uint8_t)name[i + 1] & 0xC0) == 0x80) i++;
            c = '_';
        }
        ext[el++] = sfn_char_ok(c) ? (char)c : '_';
    }
    if (bl == 0) base[bl++] = '_';
    for (uint32_t n = 1; n < 1000000; n++) {
        char tail[8];
        int tl = 0;
        uint32_t x = n;
        char digits[8];
        int dl = 0;
        while (x) digits[dl++] = (char)('0' + x % 10), x /= 10;
        tail[tl++] = '~';
        while (dl) tail[tl++] = digits[--dl];
        size_t keep = bl < (size_t)(8 - tl) ? bl : (size_t)(8 - tl);
        memset(sfn, ' ', 11);
        memcpy(sfn, base, keep);
        memcpy(sfn + keep, tail, (size_t)tl);
        memcpy(sfn + 8, ext, el);
        if (sfn[0] == 0xE5) sfn[0] = 0x05;
        int r = sfn_exists(f, first, sfn);
        if (r < 0) return r;
        if (!r) return 0;
    }
    return -MOS_EEXIST;
}

/* ---------------------------------------------------------------- creating entries */
static int extend_dir(fat* f, fnode* dir, uint32_t* first, uint32_t last_clus) {
    uint32_t c;
    int r = alloc_clus(f, last_clus, &c);
    if (r) return r;
    if ((r = fsx_czero(f->c, clus_byte(f, c), f->csize))) return r;
    if (!*first) {
        *first = c;
        if ((r = node_set_meta(f, dir, c, 0, 0))) return r;
    }
    return 0;
}

/* Find need consecutive free slots in dir (growing it), return the first slot's index. */
static int find_free(fat* f, fnode* dir, uint32_t* first, uint32_t need, uint32_t* start) {
    uint32_t hc = 0, hi = 0, run = 0, run_start = 0, last_clus = 0;
    int ended = 0;
    for (uint32_t idx = 0;; idx++) {
        uint64_t pos;
        int r = slot_pos(f, *first, idx, &hc, &hi, &pos);
        if (r) return r;
        if (!pos) {
            if (*first == 0 && f->type != 32) return -MOS_ENOSPC; /* fixed root is full */
            if ((uint64_t)idx * 32 + f->csize > 0x200000u) return -MOS_ENOSPC; /* 65536 slots max */
            last_clus = hc;
            if (*first) { /* the chain's last cluster */
                uint32_t c = *first, n;
                for (;;) {
                    if ((r = fat_get(f, c, &n))) return r;
                    if (!valid_clus(f, n)) break;
                    c = n;
                }
                last_clus = c;
            }
            if ((r = extend_dir(f, dir, first, last_clus))) return r;
            hc = hi = 0;
            idx--;
            continue;
        }
        uint8_t b0;
        if (!ended) {
            if ((r = fsx_cread(f->c, pos, &b0, 1))) return r;
            if (b0 == 0) ended = 1;
        }
        if (ended || b0 == 0xE5) {
            if (!run) run_start = idx;
            if (++run == need) {
                *start = run_start;
                return 0;
            }
        } else {
            run = 0;
        }
    }
}

static int write_set(fat* f, uint32_t first, uint32_t start, const char* name, size_t len, const uint8_t* sfn_ent,
                     int with_lfn, uint64_t* short_pos) {
    uint16_t u[FSX_NAME_MAX + 1];
    int ul = 0, nl = 0;
    if (with_lfn) {
        ul = fsx_utf8_to_utf16(name, len, u, FSX_NAME_MAX);
        if (ul <= 0) return -MOS_ENAMETOOLONG;
        nl = (ul + 12) / 13;
    }
    uint8_t cks = sfn_checksum(sfn_ent);
    uint32_t hc = 0, hi = 0;
    static const uint8_t offs[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
    for (int k = 0; k <= nl; k++) {
        uint64_t pos;
        int r = slot_pos(f, first, start + (uint32_t)k, &hc, &hi, &pos);
        if (r) return r;
        if (!pos) return -MOS_EIO;
        uint8_t e[32];
        if (k == nl) {
            memcpy(e, sfn_ent, 32);
            *short_pos = pos;
        } else {
            int ord = nl - k;
            memset(e, 0, 32);
            e[0] = (uint8_t)(ord | (k == 0 ? 0x40 : 0));
            e[11] = ATTR_LFN;
            e[13] = cks;
            for (int i = 0; i < 13; i++) {
                int ci = (ord - 1) * 13 + i;
                uint16_t ch = ci < ul ? u[ci] : ci == ul ? 0 : 0xFFFF;
                wr16(e + offs[i], ch);
            }
        }
        if ((r = fsx_cwrite(f->c, pos, e, 32))) return r;
    }
    return 0;
}

/* Add an entry: e32 holds everything but the name (attributes, cluster, size, times). */
static int add_entry(fat* f, fnode* dir, const char* name, size_t len, uint8_t* e32, uint64_t* short_pos) {
    uint32_t first;
    int r = dir_first(f, dir, &first);
    if (r) return r;
    if (len == 0) return -MOS_EINVAL;
    for (size_t i = 0; i < len; i++) {
        uint8_t c = (uint8_t)name[i];
        if (c < 0x20 || strchr("\"*/:<>?\\|", c)) return -MOS_EINVAL;
    }
    while (len && (name[len - 1] == ' ' || name[len - 1] == '.')) len--; /* Windows strips these */
    if (!len) return -MOS_EINVAL;
    uint8_t nt = 0;
    int lfn = !exact_83(name, len, e32, &nt);
    if (lfn) {
        if ((r = make_sfn(f, first, name, len, e32))) return r;
        nt = 0;
    }
    e32[12] = nt;
    uint16_t ul[FSX_NAME_MAX + 1];
    int n16 = lfn ? fsx_utf8_to_utf16(name, len, ul, FSX_NAME_MAX) : 0;
    if (n16 < 0) return -MOS_ENAMETOOLONG;
    uint32_t need = (uint32_t)(lfn ? (n16 + 12) / 13 : 0) + 1, start;
    if ((r = find_free(f, dir, &first, need, &start))) return r;
    return write_set(f, first, start, name, len, e32, lfn, short_pos);
}

static int erase_set(fat* f, uint32_t first, uint32_t from, uint32_t to) {
    uint32_t hc = 0, hi = 0;
    for (uint32_t i = from; i <= to; i++) {
        uint64_t pos;
        int r = slot_pos(f, first, i, &hc, &hi, &pos);
        if (r) return r;
        if (!pos) return -MOS_EIO;
        uint8_t m = 0xE5;
        if ((r = fsx_cwrite(f->c, pos, &m, 1))) return r;
    }
    return 0;
}

/* ---------------------------------------------------------------- fsx_ops */
static int fat_probe(fsx_dev* d) {
    uint8_t* b = (uint8_t*)d->alloc(4096);
    if (!b) return 0;
    int ok = 0;
    if (d->sectors >= 8 && d->read(d->ctx, 0, 1, b) == 0) {
        uint16_t bps = rd16(b + 11);
        uint8_t spc = b[13];
        uint16_t rsvd = rd16(b + 14);
        uint32_t tot = rd16(b + 19) ? rd16(b + 19) : rd32(b + 32);
        uint32_t fatsz = rd16(b + 22) ? rd16(b + 22) : rd32(b + 36);
        ok = rd16(b + 510) == 0xAA55 && (b[0] == 0xEB || b[0] == 0xE9) && bps >= 512 && bps <= 4096 &&
             !(bps & (bps - 1)) && spc && !(spc & (spc - 1)) && rsvd && b[16] >= 1 && b[16] <= 4 && tot &&
             fatsz && memcmp(b + 3, "NTFS", 4) != 0 && memcmp(b + 3, "EXFAT", 5) != 0 &&
             (b[21] == 0xF0 || b[21] >= 0xF8);
    }
    d->free(b);
    return ok;
}

static int fat_mount(fsx_dev* d, int flags, void** out, uint64_t* root) {
    uint8_t b[512];
    int r = d->read(d->ctx, 0, 1, b);
    if (r) return r;
    fat* f = (fat*)d->alloc(sizeof *f);
    if (!f) return -MOS_ENOMEM;
    memset(f, 0, sizeof *f);
    f->d = d;
    f->ro = flags & FSX_RDONLY;
    f->bps = rd16(b + 11);
    f->spc = b[13];
    f->csize = f->bps * f->spc;
    f->rsvd = rd16(b + 14);
    f->nfats = b[16];
    f->root_ents = rd16(b + 17);
    uint32_t tot = rd16(b + 19) ? rd16(b + 19) : rd32(b + 32);
    /* FAT32 is told by its layout (no 16-bit FAT size), as Linux does, not by the cluster
       count: Android formats cards FAT32 with 32 KiB clusters, under 65525 of them on 2 GB */
    int fat32 = rd16(b + 22) == 0;
    f->fatsz = fat32 ? rd32(b + 36) : rd16(b + 22);
    if (f->bps < 512 || f->bps > 4096 || (f->bps & (f->bps - 1)) || !f->spc || (f->spc & (f->spc - 1)) ||
        !f->nfats || !f->fatsz || !f->rsvd) {
        d->free(f);
        return -MOS_EINVAL;
    }
    uint32_t root_secs = (f->root_ents * 32 + f->bps - 1) / f->bps;
    f->root_sec = f->rsvd + (uint64_t)f->nfats * f->fatsz;
    f->data_sec = f->root_sec + root_secs;
    if (f->data_sec >= tot || (uint64_t)tot * (f->bps / 512) > d->sectors + f->bps / 512) {
        d->free(f);
        return -MOS_EINVAL;
    }
    f->nclus = (uint32_t)((tot - f->data_sec) / f->spc);
    f->type = fat32 ? 32 : f->nclus < 4085 ? 12 : 16;
    /* never use clusters the FAT cannot describe */
    uint64_t fat_entries = f->type == 32 ? (uint64_t)f->fatsz * f->bps / 4
                           : f->type == 16 ? (uint64_t)f->fatsz * f->bps / 2
                                           : (uint64_t)f->fatsz * f->bps * 2 / 3;
    if (fat_entries < 3) {
        d->free(f);
        return -MOS_EINVAL;
    }
    if (f->nclus > fat_entries - 2) f->nclus = (uint32_t)(fat_entries - 2);
    const uint8_t* lab;
    if (f->type == 32) {
        f->ext_flags = rd16(b + 40);
        f->root_clus = rd32(b + 44);
        f->fsinfo = rd16(b + 48);
        lab = b + 71;
        if (rd16(b + 42) != 0 || !valid_clus(f, f->root_clus) || root_secs) {
            d->free(f);
            return -MOS_EINVAL;
        }
    } else {
        lab = b + 43;
        if (!f->root_ents) {
            d->free(f);
            return -MOS_EINVAL;
        }
    }
    if (b[f->type == 32 ? 66 : 38] == 0x29) {
        memcpy(f->label, lab, 11);
        for (int i = 10; i >= 0 && f->label[i] == ' '; i--) f->label[i] = 0;
    }
    f->c = fsx_cache_new(d, f->bps, 4096 * 64 / f->bps); /* 256 KiB */
    if (!f->c) {
        d->free(f);
        return -MOS_ENOMEM;
    }
    f->free_count = 0xFFFFFFFFu;
    f->next_free = 2;
    if (f->type == 32 && f->fsinfo && f->fsinfo < f->rsvd) {
        uint8_t fi[512];
        if (fsx_cread(f->c, (uint64_t)f->fsinfo * f->bps, fi, 512) == 0 && rd32(fi) == 0x41615252 &&
            rd32(fi + 484) == 0x61417272) {
            uint32_t fc = rd32(fi + 488), nf = rd32(fi + 492);
            if (fc <= f->nclus) f->free_count = fc;
            if (valid_clus(f, nf)) f->next_free = nf;
        }
    }
    if (!f->ro && (r = count_free(f))) { /* exact count: the FSInfo hint may be stale */
        fsx_cache_free(f->c);
        d->free(f);
        return r;
    }
    if (!f->ro && f->type == 32) f->fsinfo_dirty = 1;
    f->root.ino = ROOT_INO;
    f->root.parent = ROOT_INO;
    f->next_ino = 2;
    /* a volume-label entry in the root overrides the boot sector copy */
    {
        uint32_t first = f->type == 32 ? f->root_clus : 0, hc = 0, hi = 0;
        for (uint32_t idx = 0; idx < 65536; idx++) {
            uint64_t pos;
            uint8_t e[32];
            if (slot_pos(f, first, idx, &hc, &hi, &pos) || !pos || fsx_cread(f->c, pos, e, 32) || !e[0]) break;
            if (e[0] != 0xE5 && (e[11] & 0x3F) != ATTR_LFN && (e[11] & ATTR_VOLUME) && !(e[11] & ATTR_DIR)) {
                memcpy(f->label, e, 11);
                f->label[11] = 0;
                for (int i = 10; i >= 0 && f->label[i] == ' '; i--) f->label[i] = 0;
                break;
            }
        }
    }
    *out = f;
    *root = ROOT_INO;
    return 0;
}

static int fat_sync(void* fs) {
    fat* f = (fat*)fs;
    if (f->ro) return 0;
    if (f->type == 32 && f->fsinfo_dirty && f->fsinfo && f->fsinfo < f->rsvd) {
        uint8_t fi[512];
        uint64_t at = (uint64_t)f->fsinfo * f->bps;
        int r = fsx_cread(f->c, at, fi, 512);
        if (!r && rd32(fi) == 0x41615252 && rd32(fi + 484) == 0x61417272) {
            wr32(fi + 488, f->free_count);
            wr32(fi + 492, valid_clus(f, f->next_free) ? f->next_free : 0xFFFFFFFFu);
            fsx_cwrite(f->c, at, fi, 512);
        }
        f->fsinfo_dirty = 0;
    }
    return fsx_cache_flush(f->c);
}

static int fat_unmount(void* fs) {
    fat* f = (fat*)fs;
    int r = fat_sync(fs);
    for (int i = 0; i < NHASH; i++)
        for (fnode* n = f->by_ino[i]; n;) {
            fnode* next = n->hino;
            f->d->free(n);
            n = next;
        }
    fsx_cache_free(f->c);
    f->d->free(f);
    return r;
}

static int fat_lookup(void* fs, uint64_t dir, const char* name, size_t len, uint64_t* ino) {
    fat* f = (fat*)fs;
    fnode* dn = node_by_ino(f, dir);
    if (!dn) return -MOS_ENOENT;
    if (len == 1 && name[0] == '.') {
        *ino = dir;
        return 0;
    }
    if (len == 2 && name[0] == '.' && name[1] == '.') {
        *ino = dn->parent;
        return 0;
    }
    dent de;
    int r = find(f, dn, name, len, &de);
    if (r) return r;
    fnode* n = node_for_pos(f, de.pos, dir);
    if (!n) return -MOS_ENOMEM;
    *ino = n->ino;
    return 0;
}

static int fat_getattr(void* fs, uint64_t ino, fsx_stat* st) {
    fat* f = (fat*)fs;
    fnode* n = node_by_ino(f, ino);
    if (!n) return -MOS_ENOENT;
    uint8_t e[32];
    uint32_t first, size;
    uint8_t attr;
    int r = node_meta(f, n, &first, &size, &attr, e);
    if (r) return r;
    memset(st, 0, sizeof *st);
    st->ino = ino;
    st->links = 1;
    if (attr & ATTR_DIR) {
        st->mode = FSX_IFDIR | 0777;
        st->size = f->csize;
    } else {
        st->mode = FSX_IFREG | ((attr & ATTR_RO) ? 0555 : 0777);
        st->size = size;
    }
    st->blocks = ((uint64_t)st->size + f->csize - 1) / f->csize * (f->csize / 512);
    st->mtime = unix_time(rd16(e + 22), rd16(e + 24));
    st->ctime = unix_time(rd16(e + 14), rd16(e + 16));
    if (!st->ctime) st->ctime = st->mtime;
    st->atime = unix_time(0, rd16(e + 18));
    return 0;
}

static int fat_setattr(void* fs, uint64_t ino, const fsx_stat* st, unsigned mask) {
    fat* f = (fat*)fs;
    if (f->ro) return -MOS_EROFS;
    fnode* n = node_by_ino(f, ino);
    if (!n) return -MOS_ENOENT;
    if (n == &f->root || n->orphan) return 0;
    uint8_t e[32];
    int r = fsx_cread(f->c, n->pos, e, 32);
    if (r) return r;
    if (mask & FSX_SET_MODE) {
        if (st->mode & 0222) e[11] &= (uint8_t)~ATTR_RO;
        else e[11] |= ATTR_RO;
    }
    if (mask & FSX_SET_MTIME) {
        uint16_t t, dt;
        dos_time(st->mtime, &t, &dt);
        wr16(e + 22, t);
        wr16(e + 24, dt);
    }
    if (mask & FSX_SET_ATIME) {
        uint16_t t, dt;
        dos_time(st->atime, &t, &dt);
        wr16(e + 18, dt);
    }
    return fsx_cwrite(f->c, n->pos, e, 32);
}

/* data transfer within one cluster run: [byte, byte+n) on disk */
static int data_io(fat* f, uint64_t byte, uint8_t* buf, size_t n, int wr) {
    while (n) {
        uint32_t off = (uint32_t)(byte % f->bps);
        int r;
        if (off == 0 && n >= f->bps) {
            uint32_t units = (uint32_t)(n / f->bps);
            r = wr ? fsx_cwrite_units(f->c, byte / f->bps, units, buf) : fsx_cread_units(f->c, byte / f->bps, units, buf);
            if (r) return r;
            byte += (uint64_t)units * f->bps;
            buf += (size_t)units * f->bps;
            n -= (size_t)units * f->bps;
            continue;
        }
        size_t take = f->bps - off < n ? f->bps - off : n;
        r = wr ? fsx_cwrite(f->c, byte, buf, take) : fsx_cread(f->c, byte, buf, take);
        if (r) return r;
        byte += take;
        buf += take;
        n -= take;
    }
    return 0;
}

/* Transfer [off, off+n) of a file whose clusters already exist. */
static int file_io(fat* f, fnode* nd, uint32_t first, uint64_t off, uint8_t* buf, size_t n, int wr) {
    while (n) {
        uint32_t ci = (uint32_t)(off / f->csize), in = (uint32_t)(off % f->csize);
        uint32_t c;
        int r = chain_at(f, nd, first, ci, &c);
        if (r) return r;
        if (!c) return -MOS_EIO;
        /* extend over physically consecutive clusters */
        uint64_t run = f->csize - in;
        uint32_t cur = c;
        while (run < n) {
            uint32_t next;
            if ((r = fat_get(f, cur, &next))) return r;
            if (next != cur + 1) break;
            cur = next;
            run += f->csize;
        }
        size_t take = run < n ? (size_t)run : n;
        if ((r = data_io(f, clus_byte(f, c) + in, buf, take, wr))) return r;
        if (cur != c) nd->hint_idx = ci + (cur - c), nd->hint_clus = cur;
        off += take;
        buf += take;
        n -= take;
    }
    return 0;
}

static int64_t fat_read(void* fs, uint64_t ino, uint64_t off, void* buf, size_t n) {
    fat* f = (fat*)fs;
    fnode* nd = node_by_ino(f, ino);
    if (!nd) return -MOS_ENOENT;
    uint32_t first, size;
    uint8_t attr;
    int r = node_meta(f, nd, &first, &size, &attr, 0);
    if (r) return r;
    if (attr & ATTR_DIR) return -MOS_EISDIR;
    if (off >= size) return 0;
    if (n > size - off) n = (size_t)(size - off);
    r = file_io(f, nd, first, off, (uint8_t*)buf, n, 0);
    return r ? r : (int64_t)n;
}

/* Make the chain cover at least want clusters. */
static int grow_chain(fat* f, fnode* nd, uint32_t* first, uint32_t size, uint32_t want) {
    uint32_t have = 0, last = 0;
    int r;
    if (*first) {
        uint32_t c = *first;
        have = 1;
        last = c;
        /* walk from the hint when possible */
        if (nd->hint_clus) last = nd->hint_clus, have = nd->hint_idx + 1;
        for (;;) {
            uint32_t next;
            if ((r = fat_get(f, last, &next))) return r;
            if (!valid_clus(f, next)) break;
            last = next;
            have++;
        }
    }
    (void)size;
    while (have < want) {
        uint32_t c;
        if ((r = alloc_clus(f, last, &c))) return r;
        if (!*first) {
            *first = c;
            nd->hint_clus = 0;
        }
        last = c;
        have++;
    }
    return 0;
}

static int64_t fat_write(void* fs, uint64_t ino, uint64_t off, const void* buf, size_t n) {
    fat* f = (fat*)fs;
    if (f->ro) return -MOS_EROFS;
    fnode* nd = node_by_ino(f, ino);
    if (!nd) return -MOS_ENOENT;
    uint32_t first, size;
    uint8_t attr;
    int r = node_meta(f, nd, &first, &size, &attr, 0);
    if (r) return r;
    if (attr & ATTR_DIR) return -MOS_EISDIR;
    if (n == 0) return 0;
    if (off + n > 0xFFFFFFFFull) {
        if (off >= 0xFFFFFFFFull) return -MOS_EFBIG;
        n = (size_t)(0xFFFFFFFFull - off);
    }
    uint64_t end = off + n;
    uint32_t want = (uint32_t)((end + f->csize - 1) / f->csize);
    uint32_t old_first = first;
    r = grow_chain(f, nd, &first, size, want);
    if (r == -MOS_ENOSPC) { /* write what fits */
        uint64_t have = 0;
        if (first) {
            uint32_t c = first, k = 1, next;
            while (!fat_get(f, c, &next) && valid_clus(f, next)) c = next, k++;
            have = (uint64_t)k * f->csize;
        }
        if (have <= off) {
            if (first != old_first) node_set_meta(f, nd, first, size, 0);
            return -MOS_ENOSPC;
        }
        end = have;
        n = (size_t)(end - off);
    } else if (r) {
        return r;
    }
    if (off > size) { /* zero the gap between the old end and off */
        uint8_t z[512];
        memset(z, 0, sizeof z);
        for (uint64_t p = size; p < off;) {
            size_t take = off - p < sizeof z ? (size_t)(off - p) : sizeof z;
            if ((r = file_io(f, nd, first, p, z, take, 1))) return r;
            p += take;
        }
    }
    if ((r = file_io(f, nd, first, off, (uint8_t*)buf, n, 1))) return r;
    uint32_t nsize = end > size ? (uint32_t)end : size;
    if ((r = node_set_meta(f, nd, first, nsize, 1))) return r;
    return (int64_t)n;
}

static int fat_truncate(void* fs, uint64_t ino, uint64_t len) {
    fat* f = (fat*)fs;
    if (f->ro) return -MOS_EROFS;
    fnode* nd = node_by_ino(f, ino);
    if (!nd) return -MOS_ENOENT;
    uint32_t first, size;
    uint8_t attr;
    int r = node_meta(f, nd, &first, &size, &attr, 0);
    if (r) return r;
    if (attr & ATTR_DIR) return -MOS_EISDIR;
    if (len > 0xFFFFFFFFull) return -MOS_EFBIG;
    uint32_t keep = (uint32_t)((len + f->csize - 1) / f->csize);
    if (len < size) {
        nd->hint_clus = 0;
        if (keep == 0) {
            if ((r = free_chain(f, first))) return r;
            first = 0;
        } else {
            uint32_t c, next;
            if ((r = chain_at(f, nd, first, keep - 1, &c))) return r;
            if (c) {
                if ((r = fat_get(f, c, &next))) return r;
                if (valid_clus(f, next)) {
                    if ((r = fat_set(f, c, eoc(f)))) return r;
                    if ((r = free_chain(f, next))) return r;
                }
            }
            nd->hint_clus = 0;
        }
    } else if (len > size) {
        if ((r = grow_chain(f, nd, &first, size, keep))) return r;
        uint8_t z[512];
        memset(z, 0, sizeof z);
        for (uint64_t p = size; p < len;) {
            size_t take = len - p < sizeof z ? (size_t)(len - p) : sizeof z;
            if ((r = file_io(f, nd, first, p, z, take, 1))) return r;
            p += take;
        }
    }
    return node_set_meta(f, nd, first, (uint32_t)len, 1);
}

static int fat_readdir(void* fs, uint64_t dir, uint64_t* cookie, fsx_dirent* out) {
    fat* f = (fat*)fs;
    fnode* dn = node_by_ino(f, dir);
    if (!dn) return -MOS_ENOENT;
    uint32_t first;
    int r = dir_first(f, dn, &first);
    if (r) return r;
    if (*cookie > 0xFFFFFFFFu) return 0;
    uint32_t idx = (uint32_t)*cookie;
    dent de;
    dhint h = {0, 0};
    r = dir_next(f, first, &idx, &de, &h);
    if (r <= 0) return r;
    *cookie = idx;
    fnode* n = node_for_pos(f, de.pos, dir);
    if (!n) return -MOS_ENOMEM;
    out->ino = n->ino;
    out->mode = (de.e[11] & ATTR_DIR) ? FSX_IFDIR : FSX_IFREG;
    strlcpy(out->name, de.name, sizeof out->name);
    return 1;
}

static void fill_new_entry(fat* f, uint8_t* e, uint8_t attr, uint32_t first) {
    memset(e, 0, 32);
    e[11] = attr;
    uint16_t t, dt;
    dos_time(fsx_now(f->d), &t, &dt);
    wr16(e + 14, t);
    wr16(e + 16, dt);
    wr16(e + 18, dt);
    wr16(e + 22, t);
    wr16(e + 24, dt);
    wr16(e + 26, (uint16_t)first);
    if (f->type == 32) wr16(e + 20, (uint16_t)(first >> 16));
}

static int fat_create(void* fs, uint64_t dir, const char* name, size_t len, uint32_t mode, uint64_t* ino) {
    fat* f = (fat*)fs;
    if (f->ro) return -MOS_EROFS;
    fnode* dn = node_by_ino(f, dir);
    if (!dn) return -MOS_ENOENT;
    int is_dir = (mode & FSX_IFMT) == FSX_IFDIR;
    if ((mode & FSX_IFMT) && !is_dir && (mode & FSX_IFMT) != FSX_IFREG) return -MOS_EPERM;
    dent de;
    int r = find(f, dn, name, len, &de);
    if (r == 0) return -MOS_EEXIST;
    if (r != -MOS_ENOENT) return r;
    uint32_t clus = 0;
    if (is_dir) { /* the new directory's first cluster with "." and ".." */
        if ((r = alloc_clus(f, 0, &clus))) return r;
        if ((r = fsx_czero(f->c, clus_byte(f, clus), f->csize))) return r;
        uint32_t pfirst = 0, psize;
        if (dn != &f->root) node_meta(f, dn, &pfirst, &psize, 0, 0);
        uint8_t dot[64];
        fill_new_entry(f, dot, ATTR_DIR, clus);
        memset(dot, ' ', 11);
        dot[0] = '.';
        fill_new_entry(f, dot + 32, ATTR_DIR, pfirst);
        memset(dot + 32, ' ', 11);
        dot[32] = dot[33] = '.';
        if ((r = fsx_cwrite(f->c, clus_byte(f, clus), dot, 64))) return r;
    }
    uint8_t e[32];
    fill_new_entry(f, e, is_dir ? ATTR_DIR : ATTR_ARCHIVE, clus);
    if (!is_dir && !(mode & 0222)) e[11] |= ATTR_RO;
    uint64_t pos;
    if ((r = add_entry(f, dn, name, len, e, &pos))) {
        if (clus) free_chain(f, clus);
        return r;
    }
    fnode* n = node_for_pos(f, pos, dir);
    if (!n) return -MOS_ENOMEM;
    *ino = n->ino;
    return 0;
}

static int dir_empty(fat* f, uint32_t first) {
    uint32_t idx = 0;
    dent de;
    dhint h = {0, 0};
    int r = dir_next(f, first, &idx, &de, &h);
    return r < 0 ? r : r == 0;
}

/* Drop the entry set of de from directory dn; free or orphan the file it named. */
static int unlink_entry(fat* f, fnode* dn, dent* de) {
    uint32_t dfirst;
    int r = dir_first(f, dn, &dfirst);
    if (r) return r;
    uint32_t first = rd16(de->e + 26) | (f->type == 32 ? (uint32_t)rd16(de->e + 20) << 16 : 0);
    fnode* n = 0;
    for (fnode* x = f->by_pos[(de->pos / 32) % NHASH]; x; x = x->hpos)
        if (x->pos == de->pos) n = x;
    if ((r = erase_set(f, dfirst, de->first_idx, de->idx))) return r;
    if (n && f->d->in_use && f->d->in_use(f->d->ctx, n->ino)) {
        pos_unhash(f, n);
        n->orphan = 1;
        n->o_first = first;
        n->o_size = rd32(de->e + 28);
        return 0;
    }
    if (n) node_drop(f, n);
    return free_chain(f, first);
}

static int fat_remove(void* fs, uint64_t dir, const char* name, size_t len, int is_dir) {
    fat* f = (fat*)fs;
    if (f->ro) return -MOS_EROFS;
    fnode* dn = node_by_ino(f, dir);
    if (!dn) return -MOS_ENOENT;
    dent de;
    int r = find(f, dn, name, len, &de);
    if (r) return r;
    int d = (de.e[11] & ATTR_DIR) != 0;
    if (is_dir && !d) return -MOS_ENOTDIR;
    if (!is_dir && d) return -MOS_EISDIR;
    if (d) {
        uint32_t first = rd16(de.e + 26) | (f->type == 32 ? (uint32_t)rd16(de.e + 20) << 16 : 0);
        r = dir_empty(f, first);
        if (r < 0) return r;
        if (!r) return -MOS_ENOTEMPTY;
    }
    return unlink_entry(f, dn, &de);
}

static int fat_rename(void* fs, uint64_t sdir, const char* sname, size_t slen, uint64_t ddir, const char* dname,
                      size_t dlen) {
    fat* f = (fat*)fs;
    if (f->ro) return -MOS_EROFS;
    fnode* sd = node_by_ino(f, sdir);
    fnode* dd = node_by_ino(f, ddir);
    if (!sd || !dd) return -MOS_ENOENT;
    dent src, dst;
    int r = find(f, sd, sname, slen, &src);
    if (r) return r;
    int src_dir = (src.e[11] & ATTR_DIR) != 0;
    fnode* moving = node_for_pos(f, src.pos, sdir);
    if (!moving) return -MOS_ENOMEM;
    /* moving a directory under itself */
    if (src_dir)
        for (fnode* p = dd; p; p = node_by_ino(f, p->parent)) {
            if (p == moving) return -MOS_EINVAL;
            if (p == &f->root) break;
        }
    r = find(f, dd, dname, dlen, &dst);
    if (r == 0) {
        if (dst.pos == src.pos) { /* same file: only the case of the name changes */
            if (sd == dd && slen == dlen && !memcmp(sname, dname, slen)) return 0;
        } else {
            int dst_dir = (dst.e[11] & ATTR_DIR) != 0;
            if (src_dir && !dst_dir) return -MOS_ENOTDIR;
            if (!src_dir && dst_dir) return -MOS_EISDIR;
            if (dst_dir) {
                uint32_t df = rd16(dst.e + 26) | (f->type == 32 ? (uint32_t)rd16(dst.e + 20) << 16 : 0);
                r = dir_empty(f, df);
                if (r < 0) return r;
                if (!r) return -MOS_ENOTEMPTY;
            }
            if ((r = unlink_entry(f, dd, &dst))) return r;
        }
    } else if (r != -MOS_ENOENT) {
        return r;
    }
    uint8_t e[32];
    memcpy(e, src.e, 32);
    uint32_t sfirst;
    if ((r = dir_first(f, sd, &sfirst))) return r;
    /* remove the old set first so a same-directory rename can reuse its slots */
    if ((r = erase_set(f, sfirst, src.first_idx, src.idx))) return r;
    uint64_t pos;
    r = add_entry(f, dd, dname, dlen, e, &pos);
    if (r) { /* put the old name back */
        uint64_t back;
        add_entry(f, sd, sname, slen, src.e, &back);
        pos_unhash(f, moving);
        pos_hash(f, moving, back);
        return r;
    }
    pos_unhash(f, moving);
    pos_hash(f, moving, pos);
    moving->parent = ddir;
    if (src_dir && sd != dd) { /* fix ".." */
        uint32_t first = rd16(e + 26) | (f->type == 32 ? (uint32_t)rd16(e + 20) << 16 : 0);
        uint32_t pfirst = 0, psize;
        if (dd != &f->root) node_meta(f, dd, &pfirst, &psize, 0, 0);
        if (valid_clus(f, first)) {
            uint8_t dot[32];
            uint64_t at = clus_byte(f, first) + 32;
            if ((r = fsx_cread(f->c, at, dot, 32))) return r;
            if (dot[0] == '.' && dot[1] == '.') {
                wr16(dot + 26, (uint16_t)pfirst);
                if (f->type == 32) wr16(dot + 20, (uint16_t)(pfirst >> 16));
                if ((r = fsx_cwrite(f->c, at, dot, 32))) return r;
            }
        }
    }
    return 0;
}

static int fat_statfs(void* fs, fsx_statfs* out) {
    fat* f = (fat*)fs;
    memset(out, 0, sizeof *out);
    if (f->free_count == 0xFFFFFFFFu) count_free(f);
    out->block_size = f->csize;
    out->blocks = f->nclus;
    out->free_blocks = f->free_count == 0xFFFFFFFFu ? 0 : f->free_count;
    strlcpy(out->label, f->label, sizeof out->label);
    strlcpy(out->type, f->type == 32 ? "vfat (FAT32)" : f->type == 16 ? "vfat (FAT16)" : "vfat (FAT12)",
            sizeof out->type);
    return 0;
}

static int fat_release(void* fs, uint64_t ino) {
    fat* f = (fat*)fs;
    fnode* n = node_by_ino(f, ino);
    if (!n || !n->orphan) return 0;
    int r = f->ro ? 0 : free_chain(f, n->o_first);
    node_drop(f, n);
    return r;
}

const fsx_ops fsx_fat_ops = {
    "vfat",      fat_probe,   fat_mount,   fat_unmount, fat_sync,   fat_lookup, fat_getattr,
    fat_setattr, fat_read,    fat_write,   fat_truncate, fat_readdir, fat_create, fat_remove,
    fat_rename,  0,           fat_statfs,  fat_release, 0, 0,
};
