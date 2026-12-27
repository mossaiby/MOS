/* NTFS (3.0 / 3.1; 1.2 read-only), read and write.
 *
 * Written from the on-disk format: boot sector, MFT records with update-sequence fixups,
 * resident and non-resident attributes, runlists (mapping pairs), attribute lists,
 * $I30 directory indexes (B+trees ordered by the volume's $UpCase table), $Bitmap and the
 * MFT bitmap. Reading also handles sparse files, LZNT1-compressed files, symbolic links
 * and junctions (reparse points, WSL and Interix links).
 *
 * Writing is experimental and deliberately simple:
 *  - there is no journal: the driver refuses to write unless the volume is clean and its
 *    $LogFile has no pending transactions, empties $LogFile (as ntfs-3g does), and keeps
 *    the volume's dirty flag set while mounted, so Windows checks it after a crash;
 *  - new names go in the POSIX namespace (case-sensitive, no DOS 8.3 name);
 *  - files whose attributes spill into extension records (an attribute list), compressed
 *    and encrypted files are read-only; the driver never creates an attribute list, so a
 *    file too fragmented for one MFT record cannot grow (ENOSPC);
 *  - new files copy their security id from the parent directory.
 * Inode numbers are MFT record numbers; the root directory is record 5. System files
 * (records below 16) are hidden, and records below 24 are never modified as files. */
#include "fsx.h"
#include "mos_common.h"
#include <mos/syscall.h>
#ifdef MOS_HOST_TEST
#include <string.h>
#endif

#define AT_SI 0x10
#define AT_ALIST 0x20
#define AT_FN 0x30
#define AT_VOLNAME 0x60
#define AT_VOLINFO 0x70
#define AT_DATA 0x80
#define AT_IROOT 0x90
#define AT_IALLOC 0xA0
#define AT_BITMAP 0xB0
#define AT_REPARSE 0xC0
#define AT_END 0xFFFFFFFFu

#define AF_COMPRESSED 0x0001
#define AF_ENCRYPTED 0x4000
#define AF_SPARSE 0x8000

#define MFT_INUSE 1
#define MFT_DIR 2

#define FA_RO 0x0001
#define FA_SYSTEM 0x0004
#define FA_ARCHIVE 0x0020
#define FA_REPARSE 0x0400
#define FA_I30 0x10000000u

#define IE_SUB 1
#define IE_END 2

#define NS_POSIX 0
#define NS_WIN32 1
#define NS_DOS 2

#define TAG_MOUNT 0xA0000003u
#define TAG_SYMLINK 0xA000000Cu
#define TAG_LX 0xA000001Du

#define ROOT_REC 5
#define FIRST_USER 24
#define HIDDEN_BELOW 16
#define REF_MASK 0x0000FFFFFFFFFFFFull
#define IX_MAXD 10
#define NORPH 32

static const uint16_t I30[4] = {'$', 'I', '3', '0'};

static uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t* p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static void wr16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static void wr32(uint8_t* p, uint32_t v) {
    wr16(p, (uint16_t)v);
    wr16(p + 2, (uint16_t)(v >> 16));
}
static void wr64(uint8_t* p, uint64_t v) {
    wr32(p, (uint32_t)v);
    wr32(p + 4, (uint32_t)(v >> 32));
}
static uint32_t al8(uint32_t v) { return (v + 7) & ~7u; }

typedef struct run {
    uint64_t vcn;
    int64_t lcn; /* -1: hole */
    uint64_t len;
} run;

typedef struct rlist {
    run* r;
    uint32_t n, cap;
} rlist;

typedef struct ntfs {
    fsx_dev* d;
    fsx_cache* c;
    int ro;
    uint32_t cs, unit, rs, ibs;
    uint32_t cs_bits;
    uint64_t nclus;
    uint64_t nrecs;
    rlist mft, mirr, bmp, logf;
    uint64_t bmp_size, logf_size;
    uint32_t mirr_recs;
    uint16_t* upcase;
    uint32_t upcase_len;
    uint8_t major, minor;
    int dirty_set;
    uint64_t free_clus;
    int free_known;
    uint64_t alloc_hint, mft_hint;
    uint8_t* tmp; /* fixup scratch: max(record, index block) */
    uint32_t tmp_size;
    uint64_t orph[NORPH];
    uint32_t norph;
    char label[64];
} ntfs;

static void* nalloc(ntfs* f, size_t n) { return f->d->alloc(n); }
static void nfree(ntfs* f, void* p) {
    if (p) f->d->free(p);
}

/* ---------------------------------------------------------------- runlists */
static int rl_push(ntfs* f, rlist* l, uint64_t vcn, int64_t lcn, uint64_t len) {
    if (!len) return 0;
    if (l->n) {
        run* p = &l->r[l->n - 1];
        if (p->vcn + p->len == vcn &&
            ((p->lcn < 0 && lcn < 0) || (p->lcn >= 0 && lcn >= 0 && p->lcn + (int64_t)p->len == lcn))) {
            p->len += len;
            return 0;
        }
    }
    if (l->n == l->cap) {
        uint32_t nc = l->cap ? l->cap * 2 : 8;
        run* nr = (run*)nalloc(f, nc * sizeof *nr);
        if (!nr) return -MOS_ENOMEM;
        if (l->n) memcpy(nr, l->r, l->n * sizeof *nr);
        nfree(f, l->r);
        l->r = nr;
        l->cap = nc;
    }
    l->r[l->n].vcn = vcn;
    l->r[l->n].lcn = lcn < 0 ? -1 : lcn;
    l->r[l->n].len = len;
    l->n++;
    return 0;
}

static void rl_free(ntfs* f, rlist* l) {
    nfree(f, l->r);
    l->r = 0;
    l->n = l->cap = 0;
}

static int rl_copy(ntfs* f, rlist* dst, const rlist* src) {
    rlist t = {0, 0, 0};
    for (uint32_t i = 0; i < src->n; i++) {
        int r = rl_push(f, &t, src->r[i].vcn, src->r[i].lcn, src->r[i].len);
        if (r) {
            rl_free(f, &t);
            return r;
        }
    }
    rl_free(f, dst);
    *dst = t;
    return 0;
}

static uint64_t rl_total(const rlist* l) { return l->n ? l->r[l->n - 1].vcn + l->r[l->n - 1].len : 0; }

/* lcn of vcn (-1 in a hole) and how many clusters follow in the same run; -1: unmapped */
static int rl_map(const rlist* l, uint64_t vcn, int64_t* lcn, uint64_t* cnt) {
    uint32_t lo = 0, hi = l->n;
    while (lo < hi) {
        uint32_t m = (lo + hi) / 2;
        const run* r = &l->r[m];
        if (vcn < r->vcn) hi = m;
        else if (vcn >= r->vcn + r->len) lo = m + 1;
        else {
            *lcn = r->lcn < 0 ? -1 : r->lcn + (int64_t)(vcn - r->vcn);
            *cnt = r->vcn + r->len - vcn;
            return 0;
        }
    }
    *lcn = -1;
    *cnt = 0;
    return -1;
}

static int64_t rl_last_lcn(const rlist* l) {
    for (uint32_t i = l->n; i-- > 0;)
        if (l->r[i].lcn >= 0) return l->r[i].lcn + (int64_t)l->r[i].len;
    return -1;
}

/* map [vcn, vcn + len) to lcn.. (replacing what was there) */
static int rl_set(ntfs* f, rlist* l, uint64_t vcn, int64_t lcn, uint64_t len) {
    rlist t = {0, 0, 0};
    int r = 0;
    int done = 0;
    for (uint32_t i = 0; i < l->n && !r; i++) {
        run x = l->r[i];
        uint64_t xe = x.vcn + x.len;
        if (xe <= vcn || x.vcn >= vcn + len) {
            if (x.vcn >= vcn + len && !done) {
                r = rl_push(f, &t, vcn, lcn, len);
                done = 1;
            }
            if (!r) r = rl_push(f, &t, x.vcn, x.lcn, x.len);
            continue;
        }
        if (x.vcn < vcn) r = rl_push(f, &t, x.vcn, x.lcn, vcn - x.vcn);
        if (!r && !done) {
            r = rl_push(f, &t, vcn, lcn, len);
            done = 1;
        }
        if (!r && xe > vcn + len) {
            uint64_t skip = vcn + len - x.vcn;
            r = rl_push(f, &t, vcn + len, x.lcn < 0 ? -1 : x.lcn + (int64_t)skip, xe - (vcn + len));
        }
    }
    if (!r && !done) r = rl_push(f, &t, vcn, lcn, len);
    if (r) {
        rl_free(f, &t);
        return r;
    }
    rl_free(f, l);
    *l = t;
    return 0;
}

static void rl_truncate(rlist* l, uint64_t vcn) {
    while (l->n && l->r[l->n - 1].vcn >= vcn) l->n--;
    if (l->n) {
        run* x = &l->r[l->n - 1];
        if (x->vcn + x->len > vcn) x->len = vcn - x->vcn;
    }
}

/* ---------------------------------------------------------------- mapping pairs */
static int sbytes(int64_t v) {
    int n = 1;
    while (n < 8) {
        int64_t lim = (int64_t)1 << (8 * n - 1);
        if (v >= -lim && v < lim) break;
        n++;
    }
    return n;
}

static uint32_t mp_encode(const rlist* l, uint8_t* out) {
    int64_t prev = 0;
    uint32_t o = 0;
    for (uint32_t i = 0; i < l->n; i++) {
        const run* x = &l->r[i];
        int ls = sbytes((int64_t)x->len), os = 0;
        int64_t d = 0;
        if (x->lcn >= 0) {
            d = x->lcn - prev;
            os = sbytes(d);
            prev = x->lcn;
        }
        if (out) {
            out[o] = (uint8_t)(ls | os << 4);
            for (int k = 0; k < ls; k++) out[o + 1 + k] = (uint8_t)(x->len >> (8 * k));
            for (int k = 0; k < os; k++) out[o + 1 + ls + k] = (uint8_t)((uint64_t)d >> (8 * k));
        }
        o += 1 + (uint32_t)ls + (uint32_t)os;
    }
    if (out) out[o] = 0;
    return o + 1;
}

static int mp_decode(ntfs* f, const uint8_t* p, const uint8_t* end, uint64_t vcn, rlist* out) {
    int64_t lcn = 0;
    while (p < end && *p) {
        int ls = *p & 0xF, os = *p >> 4;
        p++;
        if (!ls || ls > 8 || os > 8 || p + ls + os > end) return -MOS_EIO;
        uint64_t len = 0;
        for (int k = 0; k < ls; k++) len |= (uint64_t)p[k] << (8 * k);
        p += ls;
        if ((int64_t)len <= 0) return -MOS_EIO;
        int r;
        if (os) {
            uint64_t d = 0;
            for (int k = 0; k < os; k++) d |= (uint64_t)p[k] << (8 * k);
            if (os < 8 && (p[os - 1] & 0x80)) d |= ~0ull << (8 * os);
            p += os;
            lcn += (int64_t)d;
            if (lcn < 0) return -MOS_EIO;
            r = rl_push(f, out, vcn, lcn, len);
        } else {
            r = rl_push(f, out, vcn, -1, len);
        }
        if (r) return r;
        vcn += len;
    }
    return 0;
}

/* ---------------------------------------------------------------- fixups */
static int fixup_read(uint8_t* b, uint32_t size, const char* magic) {
    if (memcmp(b, magic, 4)) return -MOS_EIO;
    uint32_t uo = rd16(b + 4), uc = rd16(b + 6);
    if (uc < 2 || (uc - 1) * 512 != size || uo + uc * 2 > size || (uo & 1)) return -MOS_EIO;
    uint16_t usn = rd16(b + uo);
    for (uint32_t i = 1; i < uc; i++) {
        uint8_t* p = b + i * 512 - 2;
        if (rd16(p) != usn) return -MOS_EIO;
        wr16(p, rd16(b + uo + i * 2));
    }
    return 0;
}

static void fixup_write(uint8_t* b, uint32_t size) {
    uint32_t uo = rd16(b + 4), uc = size / 512 + 1;
    uint16_t usn = (uint16_t)(rd16(b + uo) + 1);
    if (usn == 0 || usn == 0xFFFF) usn = 1;
    wr16(b + uo, usn);
    for (uint32_t i = 1; i < uc; i++) {
        uint8_t* p = b + i * 512 - 2;
        wr16(b + uo + i * 2, rd16(p));
        wr16(p, usn);
    }
}

/* ---------------------------------------------------------------- device IO */
static int dev_io(ntfs* f, uint64_t byte, uint8_t* buf, size_t n, int wr) {
    if (byte + n > f->nclus * f->cs) return -MOS_EIO;
    while (n) {
        uint32_t off = (uint32_t)(byte % f->unit);
        int r;
        if (off == 0 && n >= f->unit) {
            uint32_t units = (uint32_t)(n / f->unit);
            r = wr ? fsx_cwrite_units(f->c, byte / f->unit, units, buf)
                   : fsx_cread_units(f->c, byte / f->unit, units, buf);
            if (r) return r;
            byte += (uint64_t)units * f->unit;
            buf += (size_t)units * f->unit;
            n -= (size_t)units * f->unit;
            continue;
        }
        size_t take = f->unit - off < n ? f->unit - off : n;
        r = wr ? fsx_cwrite(f->c, byte, buf, take) : fsx_cread(f->c, byte, buf, take);
        if (r) return r;
        byte += take;
        buf += take;
        n -= take;
    }
    return 0;
}

/* bytes [off, off + n) of a stream: holes read as zeros, writing into one is an error */
static int rl_io(ntfs* f, const rlist* l, uint64_t off, uint8_t* buf, size_t n, int wr) {
    while (n) {
        uint64_t vcn = off >> f->cs_bits;
        uint32_t in = (uint32_t)(off & (f->cs - 1));
        int64_t lcn;
        uint64_t cnt;
        if (rl_map(l, vcn, &lcn, &cnt) < 0) return -MOS_EIO;
        uint64_t avail = (cnt << f->cs_bits) - in;
        size_t take = avail < n ? (size_t)avail : n;
        if (lcn < 0) {
            if (wr) return -MOS_EIO;
            memset(buf, 0, take);
        } else {
            int r = dev_io(f, ((uint64_t)lcn << f->cs_bits) + in, buf, take, wr);
            if (r) return r;
        }
        off += take;
        buf += take;
        n -= take;
    }
    return 0;
}

static int rl_zero(ntfs* f, const rlist* l, uint64_t off, uint64_t n) {
    while (n) {
        uint64_t vcn = off >> f->cs_bits;
        uint32_t in = (uint32_t)(off & (f->cs - 1));
        int64_t lcn;
        uint64_t cnt;
        if (rl_map(l, vcn, &lcn, &cnt) < 0) return -MOS_EIO;
        uint64_t avail = (cnt << f->cs_bits) - in, take = avail < n ? avail : n;
        if (lcn >= 0) {
            int r = fsx_czero(f->c, ((uint64_t)lcn << f->cs_bits) + in, take);
            if (r) return r;
        }
        off += take;
        n -= take;
    }
    return 0;
}

/* ---------------------------------------------------------------- MFT records */
static int rec_read(ntfs* f, uint64_t num, uint8_t* b) {
    if (num >= f->nrecs) return -MOS_EIO;
    int r = rl_io(f, &f->mft, num * f->rs, b, f->rs, 0);
    if (r) return r;
    if ((r = fixup_read(b, f->rs, "FILE"))) return r;
    uint32_t used = rd32(b + 0x18), fa = rd16(b + 0x14);
    if (used > f->rs || fa < 0x2A || fa + 8 > used) return -MOS_EIO;
    return 0;
}

static int rec_write(ntfs* f, uint64_t num, uint8_t* b) {
    if (f->ro) return -MOS_EROFS;
    uint8_t* t = f->tmp;
    memcpy(t, b, f->rs);
    fixup_write(t, f->rs);
    uint32_t uo = rd16(b + 4);
    wr16(b + uo, rd16(t + uo));
    int r = rl_io(f, &f->mft, num * f->rs, t, f->rs, 1);
    if (!r && num < f->mirr_recs) r = rl_io(f, &f->mirr, num * f->rs, t, f->rs, 1);
    return r;
}

static void rec_format(ntfs* f, uint8_t* b, uint64_t num) {
    memset(b, 0, f->rs);
    memcpy(b, "FILE", 4);
    uint32_t uo = (f->major > 3 || (f->major == 3 && f->minor >= 1)) ? 0x30 : 0x2A;
    uint32_t uc = f->rs / 512 + 1, first = al8(uo + uc * 2);
    wr16(b + 4, (uint16_t)uo);
    wr16(b + 6, (uint16_t)uc);
    wr16(b + uo, 1);
    wr16(b + 0x10, 1);
    wr16(b + 0x14, (uint16_t)first);
    wr32(b + 0x18, first + 8);
    wr32(b + 0x1C, f->rs);
    if (uo == 0x30) wr32(b + 0x2C, (uint32_t)num);
    wr32(b + first, AT_END);
}

static uint32_t rec_free(const uint8_t* r) { return rd32(r + 0x1C) - rd32(r + 0x18); }

/* ---------------------------------------------------------------- attributes in a record */
static uint8_t* a_next(ntfs* f, uint8_t* r, uint8_t* a) {
    uint32_t used = rd32(r + 0x18);
    uint8_t* p = a ? a + rd32(a + 4) : r + rd16(r + 0x14);
    uint32_t off = (uint32_t)(p - r);
    (void)f;
    if (off + 4 > used || rd32(p) == AT_END) return 0;
    uint32_t len = rd32(p + 4);
    if (len < 0x18 || (len & 7) || off + len > used) return 0;
    if (p[8]) {
        if (len < 0x40 || rd16(p + 0x20) > len) return 0;
    } else if (rd16(p + 0x14) + (uint64_t)rd32(p + 0x10) > len) {
        return 0;
    }
    if (p[9] && rd16(p + 0x0A) + p[9] * 2u > len) return 0;
    return p;
}

static int a_name_is(const uint8_t* a, const uint16_t* name, uint32_t nl) {
    if (a[9] != nl) return 0;
    const uint8_t* p = a + rd16(a + 0x0A);
    for (uint32_t i = 0; i < nl; i++)
        if (rd16(p + 2 * i) != name[i]) return 0;
    return 1;
}

static uint8_t* a_find(ntfs* f, uint8_t* r, uint32_t type, const uint16_t* name, uint32_t nl) {
    for (uint8_t* a = a_next(f, r, 0); a; a = a_next(f, r, a))
        if (rd32(a) == type && a_name_is(a, name, nl)) return a;
    return 0;
}

static uint8_t* a_val(uint8_t* a) { return a + rd16(a + 0x14); }
static uint32_t a_vlen(const uint8_t* a) { return rd32(a + 0x10); }

/* change an attribute's length in place, moving what follows */
static int a_resize(uint8_t* r, uint8_t* a, uint32_t nlen) {
    uint32_t used = rd32(r + 0x18), old = rd32(a + 4), off = (uint32_t)(a - r);
    if (used - old + nlen > rd32(r + 0x1C)) return -MOS_ENOSPC;
    memmove(a + nlen, a + old, used - off - old);
    if (nlen > old) memset(a + old, 0, nlen - old);
    wr32(a + 4, nlen);
    wr32(r + 0x18, used - old + nlen);
    return 0;
}

static void a_remove(uint8_t* r, uint8_t* a) {
    uint32_t used = rd32(r + 0x18), len = rd32(a + 4), off = (uint32_t)(a - r);
    memmove(a, a + len, used - off - len);
    wr32(r + 0x18, used - len);
}

/* insert a prepared attribute image (its id is assigned here); returns it */
static int a_insert(ntfs* f, uint8_t* r, uint8_t* img, uint32_t len, uint8_t** out) {
    uint32_t type = rd32(img);
    uint8_t* pos = r + rd16(r + 0x14);
    for (uint8_t* a = a_next(f, r, 0); a; a = a_next(f, r, a)) {
        if (rd32(a) > type) break;
        pos = a + rd32(a + 4);
    }
    uint32_t used = rd32(r + 0x18), off = (uint32_t)(pos - r);
    if (used + len > rd32(r + 0x1C)) return -MOS_ENOSPC;
    memmove(pos + len, pos, used - off);
    memcpy(pos, img, len);
    uint16_t id = rd16(r + 0x28);
    wr16(pos + 0x0E, id);
    wr16(r + 0x28, (uint16_t)(id + 1));
    wr32(r + 0x18, used + len);
    if (out) *out = pos;
    return 0;
}

static uint32_t build_res(uint8_t* out, uint32_t type, const uint16_t* name, uint32_t nl, const void* val,
                          uint32_t vlen, int indexed) {
    uint32_t voff = al8(0x18 + nl * 2), len = al8(voff + vlen);
    memset(out, 0, len);
    wr32(out, type);
    wr32(out + 4, len);
    out[9] = (uint8_t)nl;
    wr16(out + 0x0A, 0x18);
    wr32(out + 0x10, vlen);
    wr16(out + 0x14, (uint16_t)voff);
    out[0x16] = (uint8_t)(indexed ? 1 : 0);
    for (uint32_t i = 0; i < nl; i++) wr16(out + 0x18 + 2 * i, name[i]);
    if (vlen && val) memcpy(out + voff, val, vlen);
    return len;
}

static uint64_t rl_alloc_clusters(const rlist* l) {
    uint64_t n = 0;
    for (uint32_t i = 0; i < l->n; i++)
        if (l->r[i].lcn >= 0) n += l->r[i].len;
    return n;
}

static uint32_t nonres_len(const rlist* l, uint32_t nl, uint16_t aflags) {
    uint32_t hdr = (aflags & (AF_COMPRESSED | AF_SPARSE)) ? 0x48 : 0x40;
    return al8(al8(hdr + nl * 2) + mp_encode(l, 0));
}

static uint32_t build_nonres(ntfs* f, uint8_t* out, uint32_t type, const uint16_t* name, uint32_t nl,
                             uint16_t aflags, uint32_t cu, const rlist* l, uint64_t size, uint64_t init) {
    uint32_t hdr = (aflags & (AF_COMPRESSED | AF_SPARSE)) ? 0x48 : 0x40;
    uint32_t mpo = al8(hdr + nl * 2), len = nonres_len(l, nl, aflags);
    uint64_t total = rl_total(l);
    memset(out, 0, len);
    wr32(out, type);
    wr32(out + 4, len);
    out[8] = 1;
    out[9] = (uint8_t)nl;
    wr16(out + 0x0A, (uint16_t)hdr);
    wr16(out + 0x0C, aflags);
    wr64(out + 0x10, 0);
    wr64(out + 0x18, total ? total - 1 : ~0ull);
    wr16(out + 0x20, (uint16_t)mpo);
    wr16(out + 0x22, (uint16_t)cu);
    wr64(out + 0x28, total << f->cs_bits);
    wr64(out + 0x30, size);
    wr64(out + 0x38, init);
    if (hdr == 0x48) wr64(out + 0x40, rl_alloc_clusters(l) << f->cs_bits);
    for (uint32_t i = 0; i < nl; i++) wr16(out + hdr + 2 * i, name[i]);
    mp_encode(l, out + mpo);
    return len;
}

/* replace attribute a (keeping its id) with an image */
static int a_replace(uint8_t* r, uint8_t* a, const uint8_t* img, uint32_t len) {
    uint16_t id = rd16(a + 0x0E);
    int e = a_resize(r, a, len);
    if (e) return e;
    memcpy(a, img, len);
    wr16(a + 0x0E, id);
    return 0;
}

/* resize a resident value (new bytes are zero) */
static int res_resize(uint8_t* r, uint8_t* a, uint32_t vlen) {
    uint32_t voff = rd16(a + 0x14), old = a_vlen(a);
    int e = a_resize(r, a, al8(voff + vlen));
    if (e) return e;
    if (vlen > old) memset(a + voff + old, 0, vlen - old);
    wr32(a + 0x10, vlen);
    return 0;
}

/* ---------------------------------------------------------------- whole attributes */
typedef struct ainfo {
    int present, nonres, base_only;
    uint16_t flags;
    uint32_t cu;
    uint64_t size, alloc, init, csize;
    uint8_t* val; /* resident value (points into the base record, or into vbuf) */
    uint32_t vlen;
    uint8_t* vbuf;
    rlist rl;
} ainfo;

static void ai_free(ntfs* f, ainfo* a) {
    rl_free(f, &a->rl);
    nfree(f, a->vbuf);
    memset(a, 0, sizeof *a);
}

static int ai_parse_first(ainfo* ai, uint8_t* a) {
    ai->present = 1;
    ai->flags = rd16(a + 0x0C);
    if (!a[8]) {
        ai->nonres = 0;
        ai->val = a_val(a);
        ai->vlen = a_vlen(a);
        ai->size = ai->init = ai->vlen;
        return 0;
    }
    ai->nonres = 1;
    ai->cu = rd16(a + 0x22);
    ai->alloc = rd64(a + 0x28);
    ai->size = rd64(a + 0x30);
    ai->init = rd64(a + 0x38);
    ai->csize = (ai->flags & (AF_COMPRESSED | AF_SPARSE)) && rd16(a + 0x20) >= 0x48 ? rd64(a + 0x40) : ai->alloc;
    if (ai->init > ai->size) ai->init = ai->size;
    return 0;
}

static int ai_runs(ntfs* f, ainfo* ai, uint8_t* a) {
    return mp_decode(f, a + rd16(a + 0x20), a + rd32(a + 4), rd64(a + 0x10), &ai->rl);
}

static int ai_read(ntfs* f, ainfo* a, uint64_t off, uint8_t* buf, size_t n);

/* gather attribute (type, name) of base record num, following an attribute list */
static int attr_get(ntfs* f, uint64_t num, uint8_t* r, uint32_t type, const uint16_t* name, uint32_t nl,
                    ainfo* ai) {
    memset(ai, 0, sizeof *ai);
    uint8_t* al = a_find(f, r, AT_ALIST, 0, 0);
    if (!al || type == AT_ALIST) {
        uint8_t* a = a_find(f, r, type, name, nl);
        if (!a) return 0;
        ai->base_only = 1;
        ai_parse_first(ai, a);
        if (ai->nonres) {
            int e = ai_runs(f, ai, a);
            if (e) ai_free(f, ai);
            return e;
        }
        return 0;
    }
    ainfo la;
    int e = attr_get(f, num, r, AT_ALIST, 0, 0, &la);
    if (e) return e;
    if (la.size > (1u << 20)) {
        ai_free(f, &la);
        return -MOS_EIO;
    }
    uint32_t ln = (uint32_t)la.size;
    uint8_t* lb = (uint8_t*)nalloc(f, ln + 1);
    uint8_t* xb = (uint8_t*)nalloc(f, f->rs);
    uint64_t xnum = ~0ull;
    int pieces = 0, outside = 0;
    if (!lb || !xb) e = -MOS_ENOMEM;
    if (!e) e = ai_read(f, &la, 0, lb, ln);
    for (uint32_t o = 0; !e && o + 0x1A <= ln;) {
        uint8_t* le = lb + o;
        uint32_t elen = rd16(le + 4);
        if (elen < 0x1A || o + elen > ln) {
            e = -MOS_EIO;
            break;
        }
        o += elen;
        if (rd32(le) != type || le[6] != nl || le[7] + nl * 2u > elen) continue;
        int match = 1;
        for (uint32_t i = 0; i < nl && match; i++)
            if (rd16(le + le[7] + 2 * i) != name[i]) match = 0;
        if (!match) continue;
        uint64_t rec = rd64(le + 0x10) & REF_MASK;
        uint16_t id = rd16(le + 0x18);
        uint8_t* rb = r;
        if (rec != num) {
            outside = 1;
            if (rec != xnum) {
                if ((e = rec_read(f, rec, xb))) break;
                if ((rd64(xb + 0x20) & REF_MASK) != num) {
                    e = -MOS_EIO;
                    break;
                }
                xnum = rec;
            }
            rb = xb;
        }
        uint8_t* a = 0;
        for (uint8_t* p = a_next(f, rb, 0); p; p = a_next(f, rb, p))
            if (rd32(p) == type && rd16(p + 0x0E) == id && a_name_is(p, name, nl)) {
                a = p;
                break;
            }
        if (!a) {
            e = -MOS_EIO;
            break;
        }
        if (!pieces) {
            ai_parse_first(ai, a);
            if (!ai->nonres && rb != r) { /* resident value in an extension record: copy it */
                ai->vbuf = (uint8_t*)nalloc(f, ai->vlen + 1);
                if (!ai->vbuf) {
                    e = -MOS_ENOMEM;
                    break;
                }
                memcpy(ai->vbuf, ai->val, ai->vlen);
                ai->val = ai->vbuf;
            }
        }
        pieces++;
        if (ai->nonres && a[8] && (e = ai_runs(f, ai, a))) break;
    }
    ai->base_only = pieces == 1 && !outside;
    nfree(f, lb);
    nfree(f, xb);
    ai_free(f, &la);
    if (e) ai_free(f, ai);
    return e;
}

/* ---------------------------------------------------------------- LZNT1 */
int fsx_lznt1_decompress(const uint8_t* in, size_t inlen, uint8_t* out, size_t cap) {
    size_t ip = 0, op = 0;
    while (ip + 2 <= inlen && op < cap) {
        uint16_t h = rd16(in + ip);
        if (!h) break;
        size_t clen = (size_t)(h & 0xFFF) + 1, cstart = op;
        ip += 2;
        if (ip + clen > inlen) return -1;
        size_t cend = ip + clen;
        if (!(h & 0x8000)) {
            size_t k = clen < cap - op ? clen : cap - op;
            memcpy(out + op, in + ip, k);
            op += k;
        } else {
            while (ip < cend && op < cap) {
                uint8_t fl = in[ip++];
                for (int bit = 0; bit < 8 && ip < cend && op < cap; bit++) {
                    if (!(fl & (1 << bit))) {
                        out[op++] = in[ip++];
                        continue;
                    }
                    if (ip + 2 > cend) return -1;
                    uint16_t t = rd16(in + ip);
                    ip += 2;
                    size_t pos = op - cstart;
                    if (!pos) return -1;
                    int lbits = 12;
                    for (size_t q = pos - 1; q >= 0x10; q >>= 1) lbits--;
                    size_t back = (size_t)(t >> lbits) + 1, len = (size_t)(t & ((1u << lbits) - 1)) + 3;
                    if (back > pos || pos + len > 4096) return -1;
                    for (; len && op < cap; len--, op++) out[op] = out[op - back];
                }
            }
        }
        ip = cend;
        /* each chunk stands for 4 KiB; a short one is followed by zeros */
        size_t full = cstart + 4096 < cap ? cstart + 4096 : cap;
        if (op < full && ip + 2 <= inlen && rd16(in + ip)) {
            memset(out + op, 0, full - op);
            op = full;
        }
    }
    return (int)op;
}

static int comp_read(ntfs* f, ainfo* a, uint64_t off, uint8_t* buf, size_t n) {
    uint32_t cuc = 1u << a->cu;
    uint64_t cub = (uint64_t)cuc << f->cs_bits;
    if (a->cu > 8 || cub > (1u << 21)) return -MOS_EIO;
    uint8_t* cb = (uint8_t*)nalloc(f, (size_t)cub * 2);
    if (!cb) return -MOS_ENOMEM;
    uint8_t* db = cb + cub;
    int e = 0;
    uint64_t have = ~0ull; /* compression unit decoded in db */
    while (n && !e) {
        uint64_t k = off / cub;
        uint32_t in = (uint32_t)(off % cub);
        size_t take = cub - in < n ? (size_t)(cub - in) : n;
        uint64_t v0 = k * cuc;
        uint32_t real = 0;
        for (uint32_t i = 0; i < cuc;) {
            int64_t lcn;
            uint64_t cnt;
            if (rl_map(&a->rl, v0 + i, &lcn, &cnt) < 0) {
                lcn = -1;
                cnt = cuc - i;
            }
            uint32_t c = cnt < cuc - i ? (uint32_t)cnt : cuc - i;
            if (lcn >= 0) real += c;
            i += c;
        }
        if (real == cuc) {
            e = rl_io(f, &a->rl, off, buf, take, 0);
        } else if (!real) {
            memset(buf, 0, take);
        } else {
            if (have != k) {
                if ((e = rl_io(f, &a->rl, v0 << f->cs_bits, cb, (size_t)real << f->cs_bits, 0))) break;
                int got = fsx_lznt1_decompress(cb, (size_t)real << f->cs_bits, db, (size_t)cub);
                if (got < 0) {
                    e = -MOS_EIO;
                    break;
                }
                memset(db + got, 0, (size_t)cub - (size_t)got);
                have = k;
            }
            memcpy(buf, db + in, take);
        }
        off += take;
        buf += take;
        n -= take;
    }
    nfree(f, cb);
    return e;
}

/* read [off, off + n) of an attribute; the caller clips to its size */
static int ai_read(ntfs* f, ainfo* a, uint64_t off, uint8_t* buf, size_t n) {
    if (!a->nonres) {
        if (off > a->vlen || n > a->vlen - off) return -MOS_EIO;
        memcpy(buf, a->val + off, n);
        return 0;
    }
    if (a->flags & AF_ENCRYPTED) return -MOS_EACCES;
    size_t real = n;
    if (off >= a->init) real = 0;
    else if (n > a->init - off) real = (size_t)(a->init - off);
    if (real) {
        int e = (a->flags & AF_COMPRESSED) && a->cu ? comp_read(f, a, off, buf, real)
                                                    : rl_io(f, &a->rl, off, buf, real, 0);
        if (e) return e;
    }
    if (real < n) memset(buf + real, 0, n - real);
    return 0;
}

/* ---------------------------------------------------------------- cluster bitmap */
static int bits_set(ntfs* f, rlist* l, uint64_t first, uint64_t cnt, int val) {
    uint8_t buf[512];
    while (cnt) {
        uint64_t byte = first / 8;
        uint64_t chunk_bits = (uint64_t)sizeof buf * 8 - (first % (sizeof buf * 8));
        uint64_t take = cnt < chunk_bits ? cnt : chunk_bits;
        uint64_t b0 = byte & ~(uint64_t)(sizeof buf - 1);
        int r = rl_io(f, l, b0, buf, sizeof buf, 0);
        if (r) return r;
        for (uint64_t i = 0; i < take; i++) {
            uint64_t bit = first + i - b0 * 8;
            if (val) buf[bit / 8] |= (uint8_t)(1 << (bit % 8));
            else buf[bit / 8] &= (uint8_t) ~(1 << (bit % 8));
        }
        if ((r = rl_io(f, l, b0, buf, sizeof buf, 1))) return r;
        first += take;
        cnt -= take;
    }
    return 0;
}

/* the first free run at or after hint (wrapping), at most want clusters */
static int clus_alloc(ntfs* f, uint64_t want, uint64_t hint, uint64_t* lcn, uint64_t* got) {
    uint8_t buf[512];
    uint64_t cached = ~0ull;
    if (hint >= f->nclus) hint = 0;
    for (int pass = 0; pass < 2; pass++) {
        uint64_t i = pass ? 0 : hint, end = pass ? hint : f->nclus;
        while (i < end) {
            uint64_t blk = i / (sizeof buf * 8);
            if (blk != cached) {
                int r = rl_io(f, &f->bmp, blk * sizeof buf, buf, sizeof buf, 0);
                if (r) return r;
                cached = blk;
            }
            uint32_t bi = (uint32_t)(i % (sizeof buf * 8));
            if ((bi & 7) == 0 && buf[bi / 8] == 0xFF) {
                i += 8;
                continue;
            }
            if (buf[bi / 8] & (1 << (bi % 8))) {
                i++;
                continue;
            }
            /* free: measure the run */
            uint64_t s = i, n = 0;
            while (i < f->nclus && n < want) {
                uint64_t b2 = i / (sizeof buf * 8);
                if (b2 != cached) {
                    int r = rl_io(f, &f->bmp, b2 * sizeof buf, buf, sizeof buf, 0);
                    if (r) return r;
                    cached = b2;
                }
                uint32_t q = (uint32_t)(i % (sizeof buf * 8));
                if (buf[q / 8] & (1 << (q % 8))) break;
                n++;
                i++;
            }
            int r = bits_set(f, &f->bmp, s, n, 1);
            if (r) return r;
            if (f->free_known) f->free_clus -= n;
            *lcn = s;
            *got = n;
            f->alloc_hint = s + n;
            return 0;
        }
    }
    return -MOS_ENOSPC;
}

static int clus_free(ntfs* f, uint64_t lcn, uint64_t cnt) {
    if (!cnt) return 0;
    if (lcn + cnt > f->nclus) return -MOS_EIO;
    int r = bits_set(f, &f->bmp, lcn, cnt, 0);
    if (r) return r;
    if (f->free_known) f->free_clus += cnt;
    uint64_t u0 = (lcn << f->cs_bits) / f->unit, un = (cnt << f->cs_bits) / f->unit;
    while (un) { /* fsx_cache_forget takes 32-bit counts */
        uint32_t k = un > 0x40000000u ? 0x40000000u : (uint32_t)un;
        fsx_cache_forget(f->c, u0, k);
        u0 += k;
        un -= k;
    }
    return 0;
}

static int free_runs(ntfs* f, const rlist* l, uint64_t from_vcn) {
    int e = 0;
    for (uint32_t i = 0; i < l->n; i++) {
        const run* x = &l->r[i];
        if (x->lcn < 0 || x->vcn + x->len <= from_vcn) continue;
        uint64_t skip = x->vcn < from_vcn ? from_vcn - x->vcn : 0;
        int r = clus_free(f, (uint64_t)x->lcn + skip, x->len - skip);
        if (r && !e) e = r;
    }
    return e;
}

/* allocate want clusters as extents (vcn relative to 0), all or nothing */
static int clus_get(ntfs* f, uint64_t want, uint64_t hint, rlist* ext) {
    uint64_t v = 0;
    while (want) {
        uint64_t lcn, got;
        int r = clus_alloc(f, want, hint, &lcn, &got);
        if (!r) r = rl_push(f, ext, v, (int64_t)lcn, got);
        if (r) {
            free_runs(f, ext, 0);
            rl_free(f, ext);
            return r;
        }
        v += got;
        want -= got;
        hint = lcn + got;
    }
    return 0;
}

static int count_free(ntfs* f) {
    uint8_t buf[512];
    uint64_t used = 0;
    for (uint64_t i = 0; i < f->nclus; i += sizeof buf * 8) {
        int r = rl_io(f, &f->bmp, i / 8, buf, sizeof buf, 0);
        if (r) return r;
        for (uint32_t k = 0; k < sizeof buf * 8 && i + k < f->nclus; k++)
            if (buf[k / 8] & (1 << (k % 8))) used++;
    }
    f->free_clus = f->nclus - used;
    f->free_known = 1;
    return 0;
}

/* ---------------------------------------------------------------- MFT allocation */
static int mftbm_rw(ntfs* f, uint8_t* r0, ainfo* bm, uint64_t byte, uint8_t* buf, size_t n, int wr) {
    if (bm->nonres) {
        if (byte + n > bm->size) return -MOS_EIO;
        return rl_io(f, &bm->rl, byte, buf, n, wr);
    }
    uint8_t* a = a_find(f, r0, AT_BITMAP, 0, 0);
    if (!a || byte + n > a_vlen(a)) return -MOS_EIO;
    if (wr) memcpy(a_val(a) + byte, buf, n);
    else memcpy(buf, a_val(a) + byte, n);
    return 0;
}

static int mft_extend(ntfs* f, uint8_t* r0, ainfo* data, ainfo* bm) {
    uint32_t add = 16;
    if (add * f->rs < f->cs) add = f->cs / f->rs;
    uint64_t oldn = data->size / f->rs, nsize = data->size + (uint64_t)add * f->rs;
    uint64_t need = (nsize + f->cs - 1) >> f->cs_bits, have = rl_total(&data->rl);
    rlist ext = {0, 0, 0};
    uint8_t* img = (uint8_t*)nalloc(f, f->rs);
    uint8_t* rb = (uint8_t*)nalloc(f, f->rs);
    int e = img && rb ? 0 : -MOS_ENOMEM;
    if (!e && need > have) {
        int64_t h = rl_last_lcn(&data->rl);
        e = clus_get(f, need - have, h < 0 ? 0 : (uint64_t)h, &ext);
        for (uint32_t i = 0; !e && i < ext.n; i++) e = rl_push(f, &data->rl, have + ext.r[i].vcn, ext.r[i].lcn, ext.r[i].len);
    }
    uint8_t* da = e ? 0 : a_find(f, r0, AT_DATA, 0, 0);
    if (!e && !da) e = -MOS_EIO;
    if (!e) {
        uint32_t len = nonres_len(&data->rl, 0, data->flags);
        if (len > rd32(da + 4) && len - rd32(da + 4) + 16 > rec_free(r0)) e = -MOS_ENOSPC;
    }
    if (e) {
        free_runs(f, &ext, 0);
        rl_free(f, &ext);
        nfree(f, img);
        nfree(f, rb);
        return e;
    }
    rl_free(f, &ext);
    if ((e = rl_copy(f, &f->mft, &data->rl))) goto out;
    data->size = data->init = nsize;
    f->nrecs = nsize / f->rs;
    for (uint64_t k = oldn; k < f->nrecs && !e; k++) {
        rec_format(f, rb, k);
        e = rec_write(f, k, rb);
    }
    if (e) goto out;
    uint32_t len = build_nonres(f, img, AT_DATA, 0, 0, data->flags, data->cu, &data->rl, data->size, data->init);
    if ((e = a_replace(r0, da, img, len))) goto out;
    /* the bitmap covers the new records */
    uint64_t nbytes = ((f->nrecs + 63) / 64) * 8;
    if (!bm->nonres) {
        uint8_t* ba = a_find(f, r0, AT_BITMAP, 0, 0);
        if (!ba) e = -MOS_EIO;
        else if (a_vlen(ba) < nbytes) e = res_resize(r0, ba, (uint32_t)nbytes);
    } else if (bm->size < nbytes) {
        if (bm->alloc < nbytes) {
            rlist x = {0, 0, 0};
            int64_t h = rl_last_lcn(&bm->rl);
            uint64_t bt = rl_total(&bm->rl);
            uint64_t ncl = ((nbytes - bm->alloc) + f->cs - 1) >> f->cs_bits;
            if ((e = clus_get(f, ncl, h < 0 ? 0 : (uint64_t)h, &x))) goto out;
            for (uint32_t i = 0; !e && i < x.n; i++) e = rl_push(f, &bm->rl, bt + x.r[i].vcn, x.r[i].lcn, x.r[i].len);
            rl_free(f, &x);
            if (e) goto out;
            bm->alloc = rl_total(&bm->rl) << f->cs_bits;
        }
        if ((e = rl_zero(f, &bm->rl, bm->size, nbytes - bm->size))) goto out;
        bm->size = bm->init = nbytes;
        uint8_t* ba = a_find(f, r0, AT_BITMAP, 0, 0);
        len = build_nonres(f, img, AT_BITMAP, 0, 0, 0, 0, &bm->rl, bm->size, bm->init);
        if (!ba) e = -MOS_EIO;
        else e = a_replace(r0, ba, img, len);
    }
    if (!e) e = rec_write(f, 0, r0);
out:
    nfree(f, img);
    nfree(f, rb);
    return e;
}

/* allocate an MFT record; *b receives it, formatted and in use (not yet written) */
static int mft_alloc(ntfs* f, uint64_t* num, uint8_t* b, int dir) {
    uint8_t* r0 = (uint8_t*)nalloc(f, f->rs);
    if (!r0) return -MOS_ENOMEM;
    ainfo bm, data;
    memset(&bm, 0, sizeof bm);
    memset(&data, 0, sizeof data);
    int e = rec_read(f, 0, r0);
    if (!e) e = attr_get(f, 0, r0, AT_BITMAP, 0, 0, &bm);
    if (!e) e = attr_get(f, 0, r0, AT_DATA, 0, 0, &data);
    if (!e && (!bm.present || !data.present || !data.nonres)) e = -MOS_EIO;
    uint64_t found = ~0ull;
    for (int tries = 0; !e && tries < 3 && found == ~0ull; tries++) {
        uint64_t n = data.size / f->rs;
        uint64_t start = f->mft_hint < FIRST_USER ? FIRST_USER : f->mft_hint;
        for (int pass = 0; pass < 2 && found == ~0ull && !e; pass++) {
            uint64_t i = pass ? FIRST_USER : start, end = pass ? start : n;
            while (i < end) {
                uint8_t byte;
                if ((e = mftbm_rw(f, r0, &bm, i / 8, &byte, 1, 0))) break;
                if (byte == 0xFF && (i & 7) == 0) {
                    i += 8;
                    continue;
                }
                if (!(byte & (1 << (i % 8)))) {
                    found = i;
                    byte |= (uint8_t)(1 << (i % 8));
                    e = mftbm_rw(f, r0, &bm, i / 8, &byte, 1, 1);
                    break;
                }
                i++;
            }
        }
        if (found == ~0ull && !e) {
            if (!data.base_only || !bm.base_only) e = -MOS_ENOSPC;
            else e = mft_extend(f, r0, &data, &bm);
        }
    }
    if (!e && found == ~0ull) e = -MOS_ENOSPC;
    if (!e && !bm.nonres) e = rec_write(f, 0, r0);
    if (!e) {
        f->mft_hint = found + 1;
        uint16_t seq = 1;
        if (rec_read(f, found, b) == 0) {
            if (rd16(b + 0x16) & MFT_INUSE) e = -MOS_EIO; /* the bitmap and the record disagree */
            seq = rd16(b + 0x10);
            if (!seq) seq = 1;
        }
        if (!e) {
            rec_format(f, b, found);
            wr16(b + 0x10, seq);
            wr16(b + 0x12, 1);
            wr16(b + 0x16, (uint16_t)(MFT_INUSE | (dir ? MFT_DIR : 0)));
            *num = found;
        }
    }
    ai_free(f, &bm);
    ai_free(f, &data);
    nfree(f, r0);
    return e;
}

static int mft_free(ntfs* f, uint64_t num) {
    uint8_t* r0 = (uint8_t*)nalloc(f, f->rs);
    uint8_t* b = (uint8_t*)nalloc(f, f->rs);
    ainfo bm;
    memset(&bm, 0, sizeof bm);
    int e = r0 && b ? 0 : -MOS_ENOMEM;
    if (!e) e = rec_read(f, num, b);
    if (!e) {
        wr16(b + 0x16, 0);
        uint16_t seq = (uint16_t)(rd16(b + 0x10) + 1);
        wr16(b + 0x10, seq ? seq : 1);
        e = rec_write(f, num, b);
    }
    if (!e) e = rec_read(f, 0, r0);
    if (!e) e = attr_get(f, 0, r0, AT_BITMAP, 0, 0, &bm);
    if (!e) {
        uint8_t byte;
        e = mftbm_rw(f, r0, &bm, num / 8, &byte, 1, 0);
        byte &= (uint8_t) ~(1 << (num % 8));
        if (!e) e = mftbm_rw(f, r0, &bm, num / 8, &byte, 1, 1);
        if (!e && !bm.nonres) e = rec_write(f, 0, r0);
    }
    if (num < f->mft_hint) f->mft_hint = num;
    ai_free(f, &bm);
    nfree(f, r0);
    nfree(f, b);
    return e;
}

/* ---------------------------------------------------------------- names and times */
static uint16_t up(ntfs* f, uint16_t c) { return c < f->upcase_len ? f->upcase[c] : fsx_upcase16(c); }

/* $I30 order: upper-cased, then exact as the tie-break (unless ci) */
static int coll(ntfs* f, const uint16_t* a, uint32_t al, const uint8_t* b, uint32_t bl, int ci) {
    uint32_t m = al < bl ? al : bl;
    for (uint32_t i = 0; i < m; i++) {
        uint16_t x = up(f, a[i]), y = up(f, rd16(b + 2 * i));
        if (x != y) return x < y ? -1 : 1;
    }
    if (al != bl) return al < bl ? -1 : 1;
    if (ci) return 0;
    for (uint32_t i = 0; i < m; i++) {
        uint16_t x = a[i], y = rd16(b + 2 * i);
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}

static uint64_t nt_time(uint64_t ut) { return (ut + 11644473600ull) * 10000000ull; }
static uint64_t unix_time(uint64_t nt) {
    uint64_t s = nt / 10000000ull;
    return s > 11644473600ull ? s - 11644473600ull : 0;
}

static int to16(const char* name, size_t len, uint16_t* out) {
    if (!len) return -MOS_EINVAL;
    for (size_t i = 0; i < len; i++)
        if (name[i] == '/' || !name[i]) return -MOS_EINVAL;
    int n = fsx_utf8_to_utf16(name, len, out, 255);
    return n < 0 ? -MOS_ENAMETOOLONG : n;
}

/* ---------------------------------------------------------------- base records */
typedef struct node {
    uint64_t num;
    uint8_t* r;
} node;

static int node_get(ntfs* f, uint64_t num, node* n) {
    n->num = num;
    n->r = (uint8_t*)nalloc(f, f->rs);
    if (!n->r) return -MOS_ENOMEM;
    int e = rec_read(f, num, n->r);
    if (!e && (!(rd16(n->r + 0x16) & MFT_INUSE) || (rd64(n->r + 0x20) & REF_MASK))) e = -MOS_ENOENT;
    if (e) {
        nfree(f, n->r);
        n->r = 0;
    }
    return e;
}

static void node_put(ntfs* f, node* n) {
    nfree(f, n->r);
    n->r = 0;
}

static int writable(ntfs* f, uint64_t num) {
    if (f->ro) return -MOS_EROFS;
    return num < FIRST_USER && num != ROOT_REC ? -MOS_EPERM : 0;
}

/* ---------------------------------------------------------------- symbolic links */
/* target of a reparse-point or Interix link: >0 length, 0 not a link, <0 error */
static int link_target(ntfs* f, node* n, char* out, size_t cap) {
    uint8_t* si = a_find(f, n->r, AT_SI, 0, 0);
    uint32_t fa = si && a_vlen(si) >= 0x24 ? rd32(a_val(si) + 0x20) : 0;
    uint16_t u[1024];
    ainfo ai;
    int e;
    if (fa & FA_REPARSE) {
        if ((e = attr_get(f, n->num, n->r, AT_REPARSE, 0, 0, &ai))) return e;
        if (!ai.present || ai.size < 8 || ai.size > 16384) {
            ai_free(f, &ai);
            return 0;
        }
        uint32_t sz = (uint32_t)ai.size;
        uint8_t* b = (uint8_t*)nalloc(f, sz);
        if (!b) {
            ai_free(f, &ai);
            return -MOS_ENOMEM;
        }
        e = ai_read(f, &ai, 0, b, sz);
        ai_free(f, &ai);
        uint32_t tag = e ? 0 : rd32(b);
        int len = 0;
        if (tag == TAG_LX && sz >= 12) {
            uint32_t tl = sz - 12;
            if (tl > cap) tl = (uint32_t)cap;
            memcpy(out, b + 12, tl);
            len = (int)tl;
        } else if ((tag == TAG_SYMLINK || tag == TAG_MOUNT) && sz >= 16) {
            uint32_t base = tag == TAG_SYMLINK ? 20 : 16;
            uint32_t so = rd16(b + 8), sl = rd16(b + 10), po = rd16(b + 12), pl = rd16(b + 14);
            uint32_t flags = tag == TAG_SYMLINK && sz >= 20 ? rd32(b + 16) : 0;
            uint32_t o = pl ? po : so, l = pl ? pl : sl;
            if (base + o + l > sz || l / 2 > 1024) {
                nfree(f, b);
                return -MOS_EIO;
            }
            uint32_t cnt = l / 2;
            for (uint32_t i = 0; i < cnt; i++) u[i] = rd16(b + base + o + 2 * i);
            uint32_t s = 0;
            if (!(flags & 1)) { /* absolute: drop \??\ and the drive, keep a volume-absolute path */
                if (cnt >= 4 && u[0] == '\\' && u[1] == '?' && u[2] == '?' && u[3] == '\\') s = 4;
                if (cnt >= s + 2 && u[s + 1] == ':') s += 2;
            }
            for (uint32_t i = s; i < cnt; i++)
                if (u[i] == '\\') u[i] = '/';
            len = fsx_utf16_to_utf8(u + s, cnt - s, out, cap);
            if (len < 0) len = -MOS_ENAMETOOLONG;
        }
        nfree(f, b);
        return e ? e : len;
    }
    if (!(fa & FA_SYSTEM) || (rd16(n->r + 0x16) & MFT_DIR)) return 0;
    if ((e = attr_get(f, n->num, n->r, AT_DATA, 0, 0, &ai))) return e;
    int len = 0;
    if (ai.present && ai.size >= 10 && ai.size <= 8 + 2048) {
        uint8_t b[8 + 2048];
        uint32_t sz = (uint32_t)ai.size;
        if (!(e = ai_read(f, &ai, 0, b, sz)) && !memcmp(b, "IntxLNK\1", 8)) {
            uint32_t cnt = (sz - 8) / 2;
            for (uint32_t i = 0; i < cnt; i++) u[i] = rd16(b + 8 + 2 * i);
            len = fsx_utf16_to_utf8(u, cnt, out, cap);
            if (len < 0) len = -MOS_ENAMETOOLONG;
        }
    }
    ai_free(f, &ai);
    return e ? e : len;
}

/* ---------------------------------------------------------------- directory indexes */
typedef struct dirx {
    uint64_t num;
    uint8_t* r;
    uint32_t ibs, vbits;
    ainfo ia, bm;
} dirx;

static void dir_close(ntfs* f, dirx* x) {
    ai_free(f, &x->ia);
    ai_free(f, &x->bm);
    nfree(f, x->r);
    x->r = 0;
}

static int dir_reload(ntfs* f, dirx* x) {
    ai_free(f, &x->ia);
    ai_free(f, &x->bm);
    int e = attr_get(f, x->num, x->r, AT_IALLOC, I30, 4, &x->ia);
    if (!e) e = attr_get(f, x->num, x->r, AT_BITMAP, I30, 4, &x->bm);
    return e;
}

static int dir_open(ntfs* f, uint64_t num, dirx* x, int wr) {
    memset(x, 0, sizeof *x);
    node n;
    int e = node_get(f, num, &n);
    if (e) return e;
    x->num = num;
    x->r = n.r;
    if (!(rd16(x->r + 0x16) & MFT_DIR)) {
        dir_close(f, x);
        return -MOS_ENOTDIR;
    }
    uint8_t* ra = a_find(f, x->r, AT_IROOT, I30, 4);
    if (!ra || ra[8] || a_vlen(ra) < 0x20) e = ra ? -MOS_EIO : (a_find(f, x->r, AT_ALIST, 0, 0) ? -MOS_EROFS : -MOS_EIO);
    if (!e) {
        x->ibs = rd32(a_val(ra) + 8);
        if (x->ibs < 512 || x->ibs > 65536 || (x->ibs & (x->ibs - 1)) || x->ibs + f->rs > f->tmp_size) e = -MOS_EIO;
        x->vbits = x->ibs >= f->cs ? f->cs_bits : 9;
    }
    if (!e) e = dir_reload(f, x);
    if (!e && wr && ((x->ia.present && !x->ia.base_only) || (x->bm.present && !x->bm.base_only) ||
                     a_find(f, x->r, AT_ALIST, 0, 0)))
        e = -MOS_EROFS;
    if (e) dir_close(f, x);
    return e;
}

#define NH_EOFF(b, h) rd32((b) + (h))
#define NH_LEN(b, h) rd32((b) + (h) + 4)
#define NH_ALLOC(b, h) rd32((b) + (h) + 8)
#define NH_INTERNAL(b, h) ((b)[(h) + 12] & 1)

static uint32_t e_len(const uint8_t* e) { return rd16(e + 8); }
static uint16_t e_flags(const uint8_t* e) { return rd16(e + 12); }
static int64_t e_sub(const uint8_t* e) { return (int64_t)rd64(e + e_len(e) - 8); }
static const uint8_t* e_name(const uint8_t* e) { return e + 0x10 + 0x42; }
static uint32_t e_nlen(const uint8_t* e) { return e[0x10 + 0x40]; }

/* entries of a node are well formed and end with the END entry */
static int node_check(const uint8_t* b, uint32_t h, uint32_t cap) {
    uint32_t eo = NH_EOFF(b, h), len = NH_LEN(b, h);
    if (eo < 0x10 || (eo & 7) || len < eo + 0x10 || h + len > cap) return -MOS_EIO;
    int internal = NH_INTERNAL(b, h);
    for (uint32_t o = h + eo; o < h + len;) {
        const uint8_t* e = b + o;
        uint32_t el = e_len(e), kl = rd16(e + 10), fl = e_flags(e);
        if (el < 0x10 || (el & 7) || o + el > h + len) return -MOS_EIO;
        if (!!(fl & IE_SUB) != internal) return -MOS_EIO;
        if (internal && el < 0x18) return -MOS_EIO;
        if (fl & IE_END) return o + el == h + len ? 0 : -MOS_EIO;
        if (kl < 0x42 || 0x10 + kl + (internal ? 8u : 0u) > el || 0x42 + e[0x10 + 0x40] * 2u > kl) return -MOS_EIO;
        o += el;
    }
    return -MOS_EIO;
}

static int ix_read(ntfs* f, dirx* x, int64_t vcn, uint8_t* b) {
    uint64_t off = (uint64_t)vcn << x->vbits;
    if (vcn < 0 || !x->ia.present || !x->ia.nonres || off + x->ibs > x->ia.size) return -MOS_EIO;
    int e = rl_io(f, &x->ia.rl, off, b, x->ibs, 0);
    if (!e) e = fixup_read(b, x->ibs, "INDX");
    if (!e && (int64_t)rd64(b + 0x10) != vcn) e = -MOS_EIO;
    if (!e && NH_ALLOC(b, 0x18) > x->ibs - 0x18) e = -MOS_EIO;
    if (!e) e = node_check(b, 0x18, x->ibs);
    return e;
}

static int ix_write(ntfs* f, dirx* x, int64_t vcn, uint8_t* b) {
    uint8_t* t = f->tmp;
    memcpy(t, b, x->ibs);
    fixup_write(t, x->ibs);
    uint32_t uo = rd16(b + 4);
    wr16(b + uo, rd16(t + uo));
    return rl_io(f, &x->ia.rl, (uint64_t)vcn << x->vbits, t, x->ibs, 1);
}

static void blk_init(dirx* x, uint8_t* b, int64_t vcn, int internal) {
    memset(b, 0, x->ibs);
    memcpy(b, "INDX", 4);
    uint32_t uc = x->ibs / 512 + 1;
    wr16(b + 4, 0x28);
    wr16(b + 6, (uint16_t)uc);
    wr16(b + 0x28, 1);
    wr64(b + 0x10, (uint64_t)vcn);
    uint32_t eo = al8(0x28 + uc * 2) - 0x18;
    wr32(b + 0x18, eo);
    wr32(b + 0x1C, eo);
    wr32(b + 0x20, x->ibs - 0x18);
    b[0x18 + 12] = (uint8_t)(internal ? 1 : 0);
}

static void n_append(uint8_t* b, uint32_t h, const uint8_t* e, uint32_t len) {
    if (!len) return;
    memcpy(b + h + NH_LEN(b, h), e, len);
    wr32(b + h + 4, NH_LEN(b, h) + len);
}

static void n_insert(uint8_t* b, uint32_t h, uint32_t pos, const uint8_t* e, uint32_t len) {
    uint32_t end = h + NH_LEN(b, h);
    memmove(b + pos + len, b + pos, end - pos);
    memcpy(b + pos, e, len);
    wr32(b + h + 4, NH_LEN(b, h) + len);
}

static void n_delete(uint8_t* b, uint32_t h, uint32_t pos) {
    uint32_t end = h + NH_LEN(b, h), len = e_len(b + pos);
    memmove(b + pos, b + pos + len, end - pos - len);
    wr32(b + h + 4, NH_LEN(b, h) - len);
}

/* copy of entry e with (vcn >= 0) or without (vcn < 0) a sub-node pointer */
static uint32_t e_with_sub(const uint8_t* e, int64_t vcn, uint8_t* out) {
    uint32_t len = e_len(e);
    uint16_t fl = e_flags(e);
    uint32_t base = (fl & IE_SUB) ? len - 8 : len;
    memcpy(out, e, base);
    if (vcn < 0) {
        wr16(out + 8, (uint16_t)base);
        wr16(out + 12, (uint16_t)(fl & ~IE_SUB));
        return base;
    }
    wr64(out + base, (uint64_t)vcn);
    wr16(out + 8, (uint16_t)(base + 8));
    wr16(out + 12, (uint16_t)(fl | IE_SUB));
    return base + 8;
}

typedef struct ixlv {
    int64_t vcn; /* -1: the root */
    uint8_t* b;
    uint32_t h, pos;
} ixlv;

typedef struct ixpath {
    ixlv lv[IX_MAXD + 1];
    int n;
} ixpath;

static void path_free(ntfs* f, ixpath* p) {
    for (int i = 0; i < p->n; i++) nfree(f, p->lv[i].b);
    p->n = 0;
}

static int root_load(ntfs* f, dirx* x, ixlv* L) {
    uint8_t* ra = a_find(f, x->r, AT_IROOT, I30, 4);
    if (!ra || ra[8]) return -MOS_EIO;
    uint32_t vl = a_vlen(ra);
    L->b = (uint8_t*)nalloc(f, f->rs);
    if (!L->b) return -MOS_ENOMEM;
    if (vl > f->rs) return -MOS_EIO;
    memcpy(L->b, a_val(ra), vl);
    L->vcn = -1;
    L->h = 0x10;
    L->pos = 0;
    if (0x10 + NH_LEN(L->b, 0x10) > vl) return -MOS_EIO;
    return node_check(L->b, 0x10, vl);
}

/* write a node of the path back: the root into the record (the caller writes the record) */
static int node_store(ntfs* f, dirx* x, ixlv* L) {
    if (L->vcn >= 0) return ix_write(f, x, L->vcn, L->b);
    uint8_t* ra = a_find(f, x->r, AT_IROOT, I30, 4);
    if (!ra) return -MOS_EIO;
    uint32_t len = NH_LEN(L->b, 0x10);
    wr32(L->b + 0x18, len);
    uint32_t vl = 0x10 + len;
    int e = res_resize(x->r, ra, vl);
    if (e) return e;
    memcpy(a_val(ra), L->b, vl);
    return 0;
}

/* 1: found at lv[n-1].pos; 0: not found, lv[n-1].pos is where it would go (a leaf) */
static int ix_search(ntfs* f, dirx* x, const uint16_t* nm, uint32_t len, int ci, ixpath* p) {
    p->n = 1;
    int e = root_load(f, x, &p->lv[0]);
    if (e) return e;
    for (;;) {
        ixlv* L = &p->lv[p->n - 1];
        uint32_t o = L->h + NH_EOFF(L->b, L->h);
        for (;;) {
            uint8_t* en = L->b + o;
            if (e_flags(en) & IE_END) break;
            int c = coll(f, nm, len, e_name(en), e_nlen(en), ci);
            if (!c) {
                L->pos = o;
                return 1;
            }
            if (c < 0) break;
            o += e_len(en);
        }
        L->pos = o;
        uint8_t* en = L->b + o;
        if (!(e_flags(en) & IE_SUB)) return 0;
        if (p->n > IX_MAXD) return -MOS_EIO;
        ixlv* N = &p->lv[p->n];
        N->b = (uint8_t*)nalloc(f, x->ibs);
        if (!N->b) return -MOS_ENOMEM;
        p->n++;
        N->vcn = e_sub(en);
        N->h = 0x18;
        N->pos = 0;
        if ((e = ix_read(f, x, N->vcn, N->b))) return e;
    }
}

/* find a name: exact, else case-insensitively among Win32/DOS names. Fills the path. */
static int ix_find(ntfs* f, dirx* x, const uint16_t* nm, uint32_t len, ixpath* p) {
    int r = ix_search(f, x, nm, len, 0, p);
    if (r) return r;
    path_free(f, p);
    r = ix_search(f, x, nm, len, 1, p);
    if (r == 1) {
        uint8_t* en = p->lv[p->n - 1].b + p->lv[p->n - 1].pos;
        if (en[0x10 + 0x41] == NS_POSIX) r = 0;
    }
    return r;
}

/* ---- index blocks: the $I30 bitmap and allocation */
static int ixbm_rw(ntfs* f, dirx* x, uint64_t byte, uint8_t* v, int wr) {
    if (!x->bm.present) return -MOS_EIO;
    if (x->bm.nonres) {
        if (byte >= x->bm.size) return -MOS_EIO;
        return rl_io(f, &x->bm.rl, byte, v, 1, wr);
    }
    uint8_t* a = a_find(f, x->r, AT_BITMAP, I30, 4);
    if (!a || byte >= a_vlen(a)) return -MOS_EIO;
    if (wr) a_val(a)[byte] = *v;
    else *v = a_val(a)[byte];
    return 0;
}

static int ixbm_get(ntfs* f, dirx* x, uint64_t bit) {
    uint8_t v;
    int e = ixbm_rw(f, x, bit / 8, &v, 0);
    return e ? e : (v >> (bit % 8)) & 1;
}

static int ixbm_put(ntfs* f, dirx* x, uint64_t bit, int on) {
    uint8_t v;
    int e = ixbm_rw(f, x, bit / 8, &v, 0);
    if (e) return e;
    if (on) v |= (uint8_t)(1 << (bit % 8));
    else v &= (uint8_t) ~(1 << (bit % 8));
    return ixbm_rw(f, x, bit / 8, &v, 1);
}

static uint64_t ix_blocks(dirx* x) { return x->ia.present ? x->ia.size / x->ibs : 0; }

static int ix_alloc_block(ntfs* f, dirx* x, int64_t* vcn) {
    uint8_t img[0x100];
    int e;
    uint64_t ncl = x->ibs >= f->cs ? x->ibs >> f->cs_bits : 1;
    if (!x->ia.present) {
        rlist ext = {0, 0, 0};
        if ((e = clus_get(f, ncl, f->alloc_hint, &ext))) return e;
        if (nonres_len(&ext, 4, 0) > sizeof img) e = -MOS_ENOSPC;
        uint32_t len = e ? 0 : build_nonres(f, img, AT_IALLOC, I30, 4, 0, 0, &ext, ncl << f->cs_bits, ncl << f->cs_bits);
        if (!e) e = a_insert(f, x->r, img, len, 0);
        if (e) {
            free_runs(f, &ext, 0);
            rl_free(f, &ext);
            return e;
        }
        rl_free(f, &ext);
        if (!a_find(f, x->r, AT_BITMAP, I30, 4)) {
            uint8_t zero[8] = {0};
            len = build_res(img, AT_BITMAP, I30, 4, zero, 8, 0);
            if ((e = a_insert(f, x->r, img, len, 0))) return e;
        }
        if ((e = dir_reload(f, x))) return e;
    }
    uint64_t nb = ix_blocks(x);
    for (uint64_t b = 0; b < nb; b++) {
        int v = ixbm_get(f, x, b);
        if (v < 0) return v;
        if (!v) {
            if ((e = ixbm_put(f, x, b, 1))) return e;
            *vcn = (int64_t)((b * x->ibs) >> x->vbits);
            return 0;
        }
    }
    /* grow the allocation by one block */
    rlist ext = {0, 0, 0};
    int64_t h = rl_last_lcn(&x->ia.rl);
    if ((e = clus_get(f, ncl, h < 0 ? f->alloc_hint : (uint64_t)h, &ext))) return e;
    uint64_t base = rl_total(&x->ia.rl);
    for (uint32_t i = 0; !e && i < ext.n; i++) e = rl_push(f, &x->ia.rl, base + ext.r[i].vcn, ext.r[i].lcn, ext.r[i].len);
    uint8_t* a = a_find(f, x->r, AT_IALLOC, I30, 4);
    if (!e && !a) e = -MOS_EIO;
    if (!e) {
        uint32_t len = nonres_len(&x->ia.rl, 4, x->ia.flags);
        if (len > sizeof img || (len > rd32(a + 4) && len - rd32(a + 4) > rec_free(x->r))) e = -MOS_ENOSPC;
    }
    if (e) {
        free_runs(f, &ext, 0);
        rl_free(f, &ext);
        dir_reload(f, x);
        return e;
    }
    rl_free(f, &ext);
    uint64_t nsize = rl_total(&x->ia.rl) << f->cs_bits;
    uint32_t len = build_nonres(f, img, AT_IALLOC, I30, 4, x->ia.flags, 0, &x->ia.rl, nsize, nsize);
    if ((e = a_replace(x->r, a, img, len))) return e;
    uint64_t nblocks = nsize / x->ibs, nbytes = ((nblocks + 63) / 64) * 8;
    if (!x->bm.nonres) {
        uint8_t* ba = a_find(f, x->r, AT_BITMAP, I30, 4);
        if (!ba) return -MOS_EIO;
        if (a_vlen(ba) < nbytes && (e = res_resize(x->r, ba, (uint32_t)nbytes))) return e;
    } else if (x->bm.size < nbytes) {
        if (x->bm.alloc < nbytes) return -MOS_ENOSPC;
        uint8_t* ba = a_find(f, x->r, AT_BITMAP, I30, 4);
        if (!ba) return -MOS_EIO;
        if ((e = rl_zero(f, &x->bm.rl, x->bm.size, nbytes - x->bm.size))) return e;
        len = build_nonres(f, img, AT_BITMAP, I30, 4, x->bm.flags, 0, &x->bm.rl, nbytes, nbytes);
        if ((e = a_replace(x->r, ba, img, len))) return e;
    }
    if ((e = dir_reload(f, x))) return e;
    if ((e = ixbm_put(f, x, nb, 1))) return e;
    *vcn = (int64_t)((nb * x->ibs) >> x->vbits);
    return 0;
}

/* ---- insertion: leaf insert, node splits, and pushing a full root down a level */
static int ix_insert_path(ntfs* f, dirx* x, ixpath* p, const uint8_t* ent0, uint32_t elen0) {
    uint8_t* ent = (uint8_t*)nalloc(f, 3 * x->ibs + 1024);
    if (!ent) return -MOS_ENOMEM;
    uint8_t* tmp = ent + 1024;
    memcpy(ent, ent0, elen0);
    uint32_t elen = elen0;
    int e = 0;
    for (int lv = p->n - 1; lv >= 0; lv--) {
        ixlv* L = &p->lv[lv];
        int internal = NH_INTERNAL(L->b, L->h);
        if (L->vcn >= 0 ? NH_LEN(L->b, L->h) + elen <= NH_ALLOC(L->b, L->h) : elen <= rec_free(x->r)) {
            n_insert(L->b, L->h, L->pos, ent, elen);
            e = node_store(f, x, L);
            goto out;
        }
        if (L->vcn < 0) {
            /* the root is full: everything moves into a new block below it */
            uint32_t rlen = NH_LEN(L->b, 0x10), eo = NH_EOFF(L->b, 0x10);
            uint8_t* old = tmp + x->ibs;
            memcpy(old, L->b, 0x10 + rlen);
            n_insert(old, 0x10, L->pos, ent, elen); /* old has room: it is a separate buffer */
            /* shrink the root to a single END entry first, to make room in the record */
            uint8_t endent[0x18];
            memset(endent, 0, sizeof endent);
            wr16(endent + 8, 0x18);
            wr16(endent + 12, IE_SUB | IE_END);
            wr32(L->b + 0x14, eo);
            L->b[0x10 + 12] = 1;
            n_append(L->b, 0x10, endent, 0x18);
            if ((e = node_store(f, x, L))) goto out;
            int64_t vcn;
            if ((e = ix_alloc_block(f, x, &vcn))) goto out;
            blk_init(x, tmp, vcn, internal);
            uint32_t used = NH_LEN(old, 0x10) - NH_EOFF(old, 0x10);
            if (NH_EOFF(tmp, 0x18) + used > NH_ALLOC(tmp, 0x18)) {
                e = -MOS_ENOSPC;
                goto out;
            }
            n_append(tmp, 0x18, old + 0x10 + NH_EOFF(old, 0x10), used);
            if ((e = ix_write(f, x, vcn, tmp))) goto out;
            uint8_t* re = L->b + 0x10 + NH_EOFF(L->b, 0x10);
            wr64(re + 0x10, (uint64_t)vcn);
            e = node_store(f, x, L);
            goto out;
        }
        /* split the block: entries + the new one, around the median */
        uint32_t start = L->h + NH_EOFF(L->b, L->h), end = L->h + NH_LEN(L->b, L->h);
        uint32_t tl = end - start;
        uint8_t* all = tmp + x->ibs;
        memcpy(all, L->b + start, L->pos - start);
        memcpy(all + (L->pos - start), ent, elen);
        memcpy(all + (L->pos - start) + elen, L->b + L->pos, end - L->pos);
        tl += elen;
        uint32_t mo = 0, acc = 0;
        for (;;) {
            uint32_t ml = e_len(all + mo);
            if ((e_flags(all + mo) & IE_END) || (acc + ml > tl / 2 && mo > 0)) break;
            acc += ml;
            mo += ml;
        }
        if (e_flags(all + mo) & IE_END) { /* cannot happen with two or more entries */
            e = -MOS_EIO;
            goto out;
        }
        uint32_t ml = e_len(all + mo);
        int64_t lvcn;
        if ((e = ix_alloc_block(f, x, &lvcn))) goto out;
        /* left: [0, mo) + END (pointing at the median's old child) */
        blk_init(x, tmp, lvcn, internal);
        n_append(tmp, 0x18, all, mo);
        uint8_t endent[0x18];
        memset(endent, 0, sizeof endent);
        if (internal) {
            wr16(endent + 8, 0x18);
            wr16(endent + 12, IE_SUB | IE_END);
            wr64(endent + 0x10, (uint64_t)e_sub(all + mo));
            n_append(tmp, 0x18, endent, 0x18);
        } else {
            wr16(endent + 8, 0x10);
            wr16(endent + 12, IE_END);
            n_append(tmp, 0x18, endent, 0x10);
        }
        if ((e = ix_write(f, x, lvcn, tmp))) goto out;
        /* right: the rest, in the old block */
        wr32(L->b + L->h + 4, NH_EOFF(L->b, L->h));
        n_append(L->b, L->h, all + mo + ml, tl - mo - ml);
        if ((e = ix_write(f, x, L->vcn, L->b))) goto out;
        /* the median moves up, pointing at the left block */
        elen = e_with_sub(all + mo, lvcn, ent);
    }
    e = -MOS_EIO;
out:
    nfree(f, ent);
    return e;
}

static int fn_entry(const uint8_t* fn, uint32_t fnlen, uint64_t ref, uint8_t* out) {
    uint32_t len = al8(0x10 + fnlen);
    memset(out, 0, len);
    wr64(out, ref);
    wr16(out + 8, (uint16_t)len);
    wr16(out + 10, (uint16_t)fnlen);
    memcpy(out + 0x10, fn, fnlen);
    return (int)len;
}

static int ix_add(ntfs* f, uint64_t dirnum, const uint8_t* fn, uint32_t fnlen, uint64_t ref) {
    dirx x;
    int e = dir_open(f, dirnum, &x, 1);
    if (e) return e;
    uint16_t nm[255];
    uint32_t nl = fn[0x40];
    for (uint32_t i = 0; i < nl; i++) nm[i] = rd16(fn + 0x42 + 2 * i);
    ixpath p;
    memset(&p, 0, sizeof p);
    e = ix_search(f, &x, nm, nl, 0, &p);
    if (e == 1) e = -MOS_EEXIST;
    if (!e) {
        uint8_t ent[0x10 + 0x42 + 512 + 8];
        int el = fn_entry(fn, fnlen, ref, ent);
        e = ix_insert_path(f, &x, &p, ent, (uint32_t)el);
    }
    if (!e) e = rec_write(f, x.num, x.r);
    path_free(f, &p);
    dir_close(f, &x);
    return e;
}

/* ---- rebuilding an index from scratch (after deletions that would leave a block empty) */
typedef struct ebuf {
    uint8_t* b;
    uint32_t len, cap;
    uint32_t* off;
    uint32_t n, ocap;
} ebuf;

static int eb_add(ntfs* f, ebuf* eb, const uint8_t* e) {
    uint8_t t[0x10 + 0x42 + 512 + 8];
    uint32_t l = e_with_sub(e, -1, t);
    if (eb->len + l > eb->cap) {
        uint32_t nc = eb->cap ? eb->cap * 2 : 16384;
        while (nc < eb->len + l) nc *= 2;
        uint8_t* nb = (uint8_t*)nalloc(f, nc);
        if (!nb) return -MOS_ENOMEM;
        if (eb->len) memcpy(nb, eb->b, eb->len);
        nfree(f, eb->b);
        eb->b = nb;
        eb->cap = nc;
    }
    if (eb->n == eb->ocap) {
        uint32_t nc = eb->ocap ? eb->ocap * 2 : 256;
        uint32_t* no = (uint32_t*)nalloc(f, nc * sizeof *no);
        if (!no) return -MOS_ENOMEM;
        if (eb->n) memcpy(no, eb->off, eb->n * sizeof *no);
        nfree(f, eb->off);
        eb->off = no;
        eb->ocap = nc;
    }
    memcpy(eb->b + eb->len, t, l);
    eb->off[eb->n++] = eb->len;
    eb->len += l;
    return 0;
}

/* in-order walk: the entries come out sorted */
static int ix_collect(ntfs* f, dirx* x, uint8_t* b, uint32_t h, int depth, ebuf* eb, const uint16_t* skip,
                      uint32_t skl) {
    if (depth > IX_MAXD) return -MOS_EIO;
    uint8_t* cb = 0;
    int e = 0;
    for (uint32_t o = h + NH_EOFF(b, h); !e;) {
        uint8_t* en = b + o;
        if (e_flags(en) & IE_SUB) {
            if (!cb && !(cb = (uint8_t*)nalloc(f, x->ibs))) return -MOS_ENOMEM;
            if (!(e = ix_read(f, x, e_sub(en), cb))) e = ix_collect(f, x, cb, 0x18, depth + 1, eb, skip, skl);
        }
        if (e || (e_flags(en) & IE_END)) break;
        if (!skip || coll(f, skip, skl, e_name(en), e_nlen(en), 0)) e = eb_add(f, eb, en);
        o += e_len(en);
    }
    nfree(f, cb);
    return e;
}

typedef struct item {
    uint32_t off;
    int64_t child;
} item;

static int ix_rebuild(ntfs* f, dirx* x, const uint16_t* skip, uint32_t skl) {
    ebuf eb;
    memset(&eb, 0, sizeof eb);
    ixlv root;
    memset(&root, 0, sizeof root);
    item *items = 0, *next = 0;
    uint8_t* blk = (uint8_t*)nalloc(f, x->ibs);
    int e = blk ? root_load(f, x, &root) : -MOS_ENOMEM;
    if (!e) e = ix_collect(f, x, root.b, 0x10, 0, &eb, skip, skl);
    if (e) goto out;
    /* every block becomes free */
    for (uint64_t b = 0; b < ix_blocks(x) && !e; b++) e = ixbm_put(f, x, b, 0);
    if (e) goto out;
    uint32_t eo = NH_EOFF(root.b, 0x10);
    uint32_t room = rec_free(x->r) + NH_LEN(root.b, 0x10) - eo; /* bytes the root's entries may use */
    uint8_t endent[0x18];
    memset(endent, 0, sizeof endent);
    if (eb.len + 0x10 <= room) {
        wr32(root.b + 0x14, eo);
        root.b[0x10 + 12] = 0;
        n_append(root.b, 0x10, eb.b, eb.len);
        wr16(endent + 8, 0x10);
        wr16(endent + 12, IE_END);
        n_append(root.b, 0x10, endent, 0x10);
        e = node_store(f, x, &root);
        goto out;
    }
    items = (item*)nalloc(f, (eb.n + 1) * sizeof *items);
    next = (item*)nalloc(f, (eb.n + 1) * sizeof *next);
    if (!items || !next) {
        e = -MOS_ENOMEM;
        goto out;
    }
    uint32_t m = eb.n;
    for (uint32_t i = 0; i < m; i++) {
        items[i].off = eb.off[i];
        items[i].child = -1;
    }
    int64_t tail = -1;
    for (int level = 0;; level++) {
        int internal = level > 0;
        uint32_t esz = internal ? 0x18 : 0x10, extra = internal ? 8 : 0;
        uint32_t nn = 0, i = 0;
        uint8_t ebuf2[0x10 + 0x42 + 512 + 8];
        while (i < m) {
            int64_t vcn;
            if ((e = ix_alloc_block(f, x, &vcn))) goto out;
            blk_init(x, blk, vcn, internal);
            uint32_t cap = NH_ALLOC(blk, 0x18) - NH_EOFF(blk, 0x18), target = cap * 3 / 4, used = 0;
            int64_t endchild = tail;
            int closed = 0;
            while (i < m) {
                uint8_t* en = eb.b + items[i].off;
                uint32_t sz = e_len(en) + extra;
                if (used && used + sz + esz > target && i < m - 1) {
                    endchild = items[i].child;
                    next[nn].off = items[i].off;
                    next[nn].child = vcn;
                    nn++;
                    i++;
                    closed = 1;
                    break;
                }
                uint32_t l = e_with_sub(en, internal ? items[i].child : -1, ebuf2);
                n_append(blk, 0x18, ebuf2, l);
                used += l;
                i++;
            }
            memset(endent, 0, sizeof endent);
            wr16(endent + 8, (uint16_t)esz);
            wr16(endent + 12, (uint16_t)(IE_END | (internal ? IE_SUB : 0)));
            if (internal) wr64(endent + 0x10, (uint64_t)(closed ? endchild : tail));
            n_append(blk, 0x18, endent, esz);
            if ((e = ix_write(f, x, vcn, blk))) goto out;
            if (!closed) tail = vcn;
        }
        /* does the next level fit in the root? */
        uint32_t need = 0x18;
        for (uint32_t k = 0; k < nn; k++) need += e_len(eb.b + next[k].off) + 8;
        if (need <= room) {
            wr32(root.b + 0x14, eo);
            root.b[0x10 + 12] = 1;
            for (uint32_t k = 0; k < nn; k++) {
                uint32_t l = e_with_sub(eb.b + next[k].off, next[k].child, ebuf2);
                n_append(root.b, 0x10, ebuf2, l);
            }
            memset(endent, 0, sizeof endent);
            wr16(endent + 8, 0x18);
            wr16(endent + 12, IE_END | IE_SUB);
            wr64(endent + 0x10, (uint64_t)tail);
            n_append(root.b, 0x10, endent, 0x18);
            e = node_store(f, x, &root);
            goto out;
        }
        if (level >= IX_MAXD) {
            e = -MOS_ENOSPC;
            goto out;
        }
        item* t = items;
        items = next;
        next = t;
        m = nn;
    }
out:
    nfree(f, eb.b);
    nfree(f, eb.off);
    nfree(f, root.b);
    nfree(f, items);
    nfree(f, next);
    nfree(f, blk);
    return e;
}

static int node_empty(ixlv* L) { return (e_flags(L->b + L->h + NH_EOFF(L->b, L->h)) & IE_END) != 0; }

/* remove the entry with exactly this name */
static int ix_del(ntfs* f, uint64_t dirnum, const uint16_t* nm, uint32_t nl) {
    dirx x;
    int e = dir_open(f, dirnum, &x, 1);
    if (e) return e;
    ixpath p;
    memset(&p, 0, sizeof p);
    int found = ix_search(f, &x, nm, nl, 0, &p);
    int rebuild = 0;
    if (found < 0) e = found;
    else if (!found) e = -MOS_ENOENT;
    if (e) goto out;
    {
        int k = p.n - 1;
        ixlv* L = &p.lv[k];
        uint8_t* en = L->b + L->pos;
        if (!(e_flags(en) & IE_SUB)) {
            n_delete(L->b, L->h, L->pos);
            if (L->vcn >= 0 && node_empty(L)) rebuild = 1;
            else e = node_store(f, &x, L);
        } else {
            /* replace it with its predecessor, the last entry of the left subtree */
            int64_t vcn = e_sub(en);
            for (;;) {
                if (p.n > IX_MAXD) {
                    e = -MOS_EIO;
                    goto out;
                }
                ixlv* N = &p.lv[p.n];
                if (!(N->b = (uint8_t*)nalloc(f, x.ibs))) {
                    e = -MOS_ENOMEM;
                    goto out;
                }
                p.n++;
                N->vcn = vcn;
                N->h = 0x18;
                if ((e = ix_read(f, &x, vcn, N->b))) goto out;
                uint32_t o = 0x18 + NH_EOFF(N->b, 0x18), last = 0;
                while (!(e_flags(N->b + o) & IE_END)) {
                    last = o;
                    o += e_len(N->b + o);
                }
                if (!NH_INTERNAL(N->b, 0x18)) {
                    N->pos = last;
                    if (!last) rebuild = 1;
                    break;
                }
                vcn = e_sub(N->b + o);
            }
            ixlv* P = &p.lv[p.n - 1];
            if (!rebuild) {
                uint8_t pe[0x10 + 0x42 + 512 + 8];
                uint32_t pl = e_with_sub(P->b + P->pos, e_sub(en), pe);
                uint32_t ol = e_len(en);
                int fits = L->vcn >= 0 ? NH_LEN(L->b, L->h) - ol + pl <= NH_ALLOC(L->b, L->h)
                                       : pl <= ol || pl - ol <= rec_free(x.r);
                n_delete(P->b, P->h, P->pos);
                if (!fits || node_empty(P)) {
                    rebuild = 1;
                } else {
                    n_delete(L->b, L->h, L->pos);
                    n_insert(L->b, L->h, L->pos, pe, pl);
                    e = ix_write(f, &x, P->vcn, P->b);
                    if (!e) e = node_store(f, &x, L);
                }
            }
        }
    }
    if (!e && rebuild) {
        path_free(f, &p);
        e = ix_rebuild(f, &x, nm, nl);
    }
    if (!e) e = rec_write(f, x.num, x.r);
out:
    path_free(f, &p);
    dir_close(f, &x);
    return e;
}

static int dir_is_empty(ntfs* f, dirx* x) {
    ixlv root;
    memset(&root, 0, sizeof root);
    int e = root_load(f, x, &root);
    int empty = e ? e : node_empty(&root);
    nfree(f, root.b);
    if (empty != 1 || !x->ia.present) return empty;
    uint8_t* b = (uint8_t*)nalloc(f, x->ibs);
    if (!b) return -MOS_ENOMEM;
    for (uint64_t k = 0; k < ix_blocks(x) && empty == 1; k++) {
        int v = ixbm_get(f, x, k);
        if (v <= 0) {
            if (v < 0) empty = v;
            continue;
        }
        if ((e = ix_read(f, x, (int64_t)((k * x->ibs) >> x->vbits), b))) empty = e;
        else if (!(e_flags(b + 0x18 + NH_EOFF(b, 0x18)) & IE_END)) empty = 0;
    }
    nfree(f, b);
    return empty;
}

/* ---------------------------------------------------------------- $FILE_NAME upkeep */
static uint8_t* fn_attr(ntfs* f, uint8_t* r, uint8_t* after) {
    for (uint8_t* a = a_next(f, r, after); a; a = a_next(f, r, a))
        if (rd32(a) == AT_FN && !a[8] && a_vlen(a) >= 0x42 && 0x42 + a_val(a)[0x40] * 2u <= a_vlen(a)) return a;
    return 0;
}

static uint32_t count_links(ntfs* f, uint8_t* r) {
    uint32_t n = 0;
    for (uint8_t* a = fn_attr(f, r, 0); a; a = fn_attr(f, r, a))
        if (a_val(a)[0x41] != NS_DOS) n++;
    return n;
}

/* copy times and sizes into the record's names and the directory entries */
static void fn_fill(ntfs* f, uint8_t* r, uint8_t* fn) {
    uint8_t* si = a_find(f, r, AT_SI, 0, 0);
    if (si && a_vlen(si) >= 0x20) memcpy(fn + 8, a_val(si), 0x20);
    if (!(rd16(r + 0x16) & MFT_DIR)) {
        uint8_t* d = a_find(f, r, AT_DATA, 0, 0);
        uint64_t size = 0, alloc = 0;
        if (d && d[8]) {
            size = rd64(d + 0x30);
            alloc = rd64(d + 0x28);
        } else if (d) {
            size = alloc = a_vlen(d);
        }
        wr64(fn + 0x28, alloc);
        wr64(fn + 0x30, size);
    }
}

static int fn_sync(ntfs* f, uint64_t num, uint8_t* r) {
    int e = 0;
    for (uint8_t* a = fn_attr(f, r, 0); a && !e; a = fn_attr(f, r, a)) {
        uint8_t* fn = a_val(a);
        fn_fill(f, r, fn);
        uint64_t dir = rd64(fn) & REF_MASK;
        if (dir == num) continue;
        dirx x;
        if (dir_open(f, dir, &x, 1)) continue; /* best effort: the entry is informational */
        uint16_t nm[255];
        uint32_t nl = fn[0x40];
        for (uint32_t i = 0; i < nl; i++) nm[i] = rd16(fn + 0x42 + 2 * i);
        ixpath p;
        memset(&p, 0, sizeof p);
        if (ix_search(f, &x, nm, nl, 0, &p) == 1) {
            ixlv* L = &p.lv[p.n - 1];
            uint8_t* en = L->b + L->pos;
            if ((rd64(en) & REF_MASK) == num) {
                memcpy(en + 0x10 + 8, fn + 8, 0x30);
                e = node_store(f, &x, L);
                if (!e && L->vcn < 0) e = rec_write(f, x.num, x.r);
            }
        }
        path_free(f, &p);
        dir_close(f, &x);
    }
    return e;
}

static void si_touch(ntfs* f, uint8_t* r, int data) {
    uint8_t* si = a_find(f, r, AT_SI, 0, 0);
    if (!si || a_vlen(si) < 0x20) return;
    uint64_t t = nt_time(fsx_now(f->d));
    if (data) wr64(a_val(si) + 8, t);
    wr64(a_val(si) + 0x10, t);
}

/* ---------------------------------------------------------------- freeing files */
static int free_attr_clusters(ntfs* f, uint8_t* r) {
    int e = 0;
    for (uint8_t* a = a_next(f, r, 0); a && !e; a = a_next(f, r, a)) {
        if (!a[8]) continue;
        rlist l = {0, 0, 0};
        e = mp_decode(f, a + rd16(a + 0x20), a + rd32(a + 4), rd64(a + 0x10), &l);
        if (!e) e = free_runs(f, &l, 0);
        rl_free(f, &l);
    }
    return e;
}

static int file_destroy(ntfs* f, uint64_t num, uint8_t* r) {
    int e = 0;
    uint8_t* al = a_find(f, r, AT_ALIST, 0, 0);
    if (al) {
        ainfo la;
        if ((e = attr_get(f, num, r, AT_ALIST, 0, 0, &la))) return e;
        uint32_t ln = la.size > (1u << 20) ? 0 : (uint32_t)la.size;
        uint8_t* lb = (uint8_t*)nalloc(f, ln + 1);
        uint8_t* xb = (uint8_t*)nalloc(f, f->rs);
        if (!lb || !xb) e = -MOS_ENOMEM;
        if (!e) e = ai_read(f, &la, 0, lb, ln);
        uint64_t done[64];
        uint32_t nd = 0;
        for (uint32_t o = 0; !e && o + 0x1A <= ln;) {
            uint32_t elen = rd16(lb + o + 4);
            if (elen < 0x1A) break;
            uint64_t rec = rd64(lb + o + 0x10) & REF_MASK;
            o += elen;
            if (rec == num) continue;
            uint32_t k = 0;
            while (k < nd && done[k] != rec) k++;
            if (k < nd || nd == 64) continue;
            done[nd++] = rec;
            if (rec_read(f, rec, xb) || (rd64(xb + 0x20) & REF_MASK) != num) continue;
            e = free_attr_clusters(f, xb);
            if (!e) e = mft_free(f, rec);
        }
        nfree(f, lb);
        nfree(f, xb);
        ai_free(f, &la);
        if (e) return e;
    }
    if ((e = free_attr_clusters(f, r))) return e;
    return mft_free(f, num);
}

static int orphan_add(ntfs* f, uint64_t num) {
    if (f->norph == NORPH) return -MOS_ENOSPC;
    f->orph[f->norph++] = num;
    return 0;
}

/* ---------------------------------------------------------------- fsx_ops */
static int ntfs_probe(fsx_dev* d) {
    uint8_t b[512];
    if (d->sectors < 16 || d->read(d->ctx, 0, 1, b)) return 0;
    if (memcmp(b + 3, "NTFS    ", 8) || rd16(b + 510) != 0xAA55) return 0;
    uint32_t bps = rd16(b + 11);
    return bps >= 256 && bps <= 4096 && !(bps & (bps - 1));
}

static uint32_t size_code(int8_t v, uint32_t cs) {
    if (v > 0) return (uint32_t)v * cs;
    if (v < -31 || v > -9) return 0;
    return 1u << -v;
}

static int log2u(uint32_t v) {
    int n = 0;
    while ((1u << n) < v) n++;
    return n;
}

static int vol_flags(ntfs* f, uint16_t set, uint16_t clear) {
    node n;
    int e = node_get(f, 3, &n);
    if (e) return e;
    uint8_t* a = a_find(f, n.r, AT_VOLINFO, 0, 0);
    if (!a || a_vlen(a) < 12) e = -MOS_EIO;
    else {
        uint8_t* v = a_val(a);
        wr16(v + 10, (uint16_t)((rd16(v + 10) | set) & ~clear));
        e = rec_write(f, 3, n.r);
    }
    node_put(f, &n);
    return e;
}

/* $LogFile: clean (nothing to replay) and whether it is already empty */
static int log_state(ntfs* f, int* clean, int* empty) {
    uint8_t* b = f->tmp;
    *clean = *empty = 0;
    if (f->logf_size < 8192) return -MOS_EIO;
    int e = rl_io(f, &f->logf, 0, b, 4096, 0);
    if (e) return e;
    uint32_t i = 0;
    while (i < 4096 && b[i] == 0xFF) i++;
    if (i == 4096) {
        *clean = *empty = 1;
        return 0;
    }
    if (memcmp(b, "RSTR", 4) && memcmp(b, "CHKD", 4)) return 0;
    uint32_t ps = rd32(b + 0x10);
    if (ps < 512 || ps > 4096 || (ps & (ps - 1))) return 0;
    if (fixup_read(b, ps, b[0] == 'R' ? "RSTR" : "CHKD")) return 0;
    uint32_t ro = rd16(b + 0x18);
    if (ro + 0x10 > ps) return 0;
    uint8_t* ra = b + ro;
    *clean = rd16(ra + 0x0C) == 0xFFFF || (rd16(ra + 0x0E) & 2);
    return 0;
}

static int log_empty(ntfs* f) {
    uint8_t* b = (uint8_t*)nalloc(f, 65536);
    if (!b) return -MOS_ENOMEM;
    memset(b, 0xFF, 65536);
    int e = 0;
    for (uint64_t o = 0; o < f->logf_size && !e; o += 65536) {
        uint64_t n = f->logf_size - o < 65536 ? f->logf_size - o : 65536;
        e = rl_io(f, &f->logf, o, b, (size_t)n, 1);
    }
    nfree(f, b);
    return e;
}

static int sys_runs(ntfs* f, uint64_t num, rlist* out, uint64_t* size) {
    node n;
    int e = node_get(f, num, &n);
    if (e) return e;
    ainfo ai;
    e = attr_get(f, num, n.r, AT_DATA, 0, 0, &ai);
    if (!e && (!ai.present || !ai.nonres)) e = -MOS_EIO;
    if (!e) {
        *out = ai.rl;
        ai.rl.r = 0;
        ai.rl.n = ai.rl.cap = 0;
        *size = ai.size;
    }
    ai_free(f, &ai);
    node_put(f, &n);
    return e;
}

static void ntfs_free(ntfs* f) {
    rl_free(f, &f->mft);
    rl_free(f, &f->mirr);
    rl_free(f, &f->bmp);
    rl_free(f, &f->logf);
    nfree(f, f->upcase);
    nfree(f, f->tmp);
    if (f->c) fsx_cache_free(f->c);
    f->d->free(f);
}

static int ntfs_mount(fsx_dev* d, int flags, void** out, uint64_t* root) {
    uint8_t b[512];
    if (d->read(d->ctx, 0, 1, b)) return -MOS_EIO;
    uint32_t bps = rd16(b + 11), spc = b[13];
    if (spc > 0x80) spc = spc >= 0xE0 && spc <= 0xF8 ? 1u << (256 - spc) : 0;
    uint64_t cs = (uint64_t)bps * spc;
    if (!cs || cs > (2u << 20) || (cs & (cs - 1)) || cs < 512) return -MOS_EINVAL;
    uint64_t total = rd64(b + 0x28) * bps / 512;
    if (total > d->sectors) total = d->sectors;
    ntfs* f = (ntfs*)d->alloc(sizeof *f);
    if (!f) return -MOS_ENOMEM;
    memset(f, 0, sizeof *f);
    f->d = d;
    f->cs = (uint32_t)cs;
    f->cs_bits = (uint32_t)log2u(f->cs);
    f->unit = f->cs < 4096 ? f->cs : 4096;
    f->nclus = total * 512 / cs;
    f->rs = size_code((int8_t)b[0x40], f->cs);
    f->ibs = size_code((int8_t)b[0x44], f->cs);
    f->ro = (flags & FSX_RDONLY) != 0;
    uint64_t mft_lcn = rd64(b + 0x30);
    int e = 0;
    if (f->rs < 512 || f->rs > 4096 || (f->rs & (f->rs - 1)) || mft_lcn >= f->nclus) e = -MOS_EINVAL;
    if (!f->ibs || f->ibs > 65536 || (f->ibs & (f->ibs - 1))) f->ibs = 4096;
    if (!e) {
        f->tmp_size = 65536 + f->rs;
        f->tmp = (uint8_t*)d->alloc(f->tmp_size);
        f->c = fsx_cache_new(d, f->unit, (4u << 20) / f->unit);
        if (!f->tmp || !f->c) e = -MOS_ENOMEM;
    }
    /* bootstrap: record 0 sits at the start of the MFT */
    uint8_t* r = 0;
    if (!e) {
        r = (uint8_t*)d->alloc(f->rs);
        if (!r) e = -MOS_ENOMEM;
    }
    if (!e) e = dev_io(f, mft_lcn << f->cs_bits, r, f->rs, 0);
    if (!e) e = fixup_read(r, f->rs, "FILE");
    if (!e) {
        uint8_t* a = a_find(f, r, AT_DATA, 0, 0);
        if (!a || !a[8]) e = -MOS_EIO;
        else {
            e = mp_decode(f, a + rd16(a + 0x20), a + rd32(a + 4), rd64(a + 0x10), &f->mft);
            f->nrecs = rd64(a + 0x30) / f->rs;
            if (rl_total(&f->mft) * f->cs / f->rs < f->nrecs) f->nrecs = rl_total(&f->mft) * f->cs / f->rs;
        }
    }
    if (!e && a_find(f, r, AT_ALIST, 0, 0)) { /* the MFT's runs continue in extension records */
        ainfo ai;
        if (!(e = attr_get(f, 0, r, AT_DATA, 0, 0, &ai))) {
            rl_free(f, &f->mft);
            f->mft = ai.rl;
            ai.rl.r = 0;
            ai.rl.n = ai.rl.cap = 0;
            f->nrecs = ai.size / f->rs;
            ai_free(f, &ai);
        }
    }
    if (r) d->free(r);
    uint64_t sz;
    if (!e) e = sys_runs(f, 1, &f->mirr, &sz);
    if (!e) {
        /* as Windows and ntfs-3g: four records, or one cluster's worth if that is more */
        uint32_t want = f->cs > 4 * f->rs ? f->cs / f->rs : 4;
        f->mirr_recs = (uint32_t)(sz / f->rs);
        if (f->mirr_recs > want) f->mirr_recs = want;
    }
    if (!e) e = sys_runs(f, 6, &f->bmp, &f->bmp_size);
    if (!e && f->bmp_size * 8 < f->nclus) e = -MOS_EIO;
    if (!e) e = sys_runs(f, 2, &f->logf, &f->logf_size);
    if (!e) { /* $UpCase */
        rlist ul = {0, 0, 0};
        uint64_t usz;
        if (sys_runs(f, 10, &ul, &usz) == 0 && usz >= 256 && usz <= 131072) {
            uint8_t* ub = (uint8_t*)d->alloc((size_t)usz);
            f->upcase = (uint16_t*)d->alloc((size_t)usz);
            if (ub && f->upcase && rl_io(f, &ul, 0, ub, (size_t)usz, 0) == 0) {
                f->upcase_len = (uint32_t)(usz / 2);
                for (uint32_t i = 0; i < f->upcase_len; i++) f->upcase[i] = rd16(ub + 2 * i);
            }
            if (ub) d->free(ub);
        }
        rl_free(f, &ul);
    }
    uint16_t vflags = 0;
    if (!e) { /* $Volume: version, state, label */
        node n;
        if (!(e = node_get(f, 3, &n))) {
            uint8_t* a = a_find(f, n.r, AT_VOLINFO, 0, 0);
            if (!a || a_vlen(a) < 12) e = -MOS_EIO;
            else {
                f->major = a_val(a)[8];
                f->minor = a_val(a)[9];
                vflags = rd16(a_val(a) + 10);
            }
            a = a_find(f, n.r, AT_VOLNAME, 0, 0);
            if (a) {
                uint16_t u[64];
                uint32_t cnt = a_vlen(a) / 2 > 64 ? 64 : a_vlen(a) / 2;
                for (uint32_t i = 0; i < cnt; i++) u[i] = rd16(a_val(a) + 2 * i);
                int l = fsx_utf16_to_utf8(u, cnt, f->label, sizeof f->label - 1);
                f->label[l < 0 ? 0 : l] = 0;
            }
            node_put(f, &n);
        }
    }
    if (!e && f->major < 3) f->ro = 1;
    if (!e && (vflags & 1)) f->ro = 1; /* dirty: Windows (chkdsk) should look at it first */
    if (!e && !f->ro) {
        int clean, empty;
        if (log_state(f, &clean, &empty) || !clean) f->ro = 1;
        else {
            if (!empty) e = log_empty(f);
            if (!e) e = vol_flags(f, 1, 0);
            if (!e) {
                f->dirty_set = 1;
                e = fsx_cache_flush(f->c);
            }
        }
    }
    if (e) {
        ntfs_free(f);
        return e;
    }
    f->alloc_hint = mft_lcn + f->nclus / 8 < f->nclus ? mft_lcn + f->nclus / 8 : 0;
    f->mft_hint = FIRST_USER;
    *out = f;
    *root = ROOT_REC;
    return 0;
}

static int ntfs_sync(void* fs) {
    ntfs* f = (ntfs*)fs;
    return fsx_cache_flush(f->c);
}

static int ntfs_unmount(void* fs) {
    ntfs* f = (ntfs*)fs;
    int e = 0;
    for (uint32_t i = 0; i < f->norph && !f->ro; i++) {
        node n;
        if (node_get(f, f->orph[i], &n) == 0) {
            if (!count_links(f, n.r)) {
                int r = file_destroy(f, n.num, n.r);
                if (r && !e) e = r;
            }
            node_put(f, &n);
        }
    }
    f->norph = 0;
    if (f->dirty_set) {
        int r = fsx_cache_flush(f->c);
        if (!r) r = vol_flags(f, 0, 1);
        if (r && !e) e = r;
    }
    int r = fsx_cache_flush(f->c);
    if (r && !e) e = r;
    ntfs_free(f);
    return e;
}

static uint64_t parent_of(ntfs* f, uint8_t* r) {
    uint8_t* a = fn_attr(f, r, 0);
    for (uint8_t* p = a; p; p = fn_attr(f, r, p))
        if (a_val(p)[0x41] != NS_DOS) return rd64(a_val(p)) & REF_MASK;
    return a ? rd64(a_val(a)) & REF_MASK : ROOT_REC;
}

static int ntfs_lookup(void* fs, uint64_t dir, const char* name, size_t len, uint64_t* ino) {
    ntfs* f = (ntfs*)fs;
    if (len == 2 && name[0] == '.' && name[1] == '.') {
        if (dir == ROOT_REC) {
            *ino = ROOT_REC;
            return 0;
        }
        node n;
        int e = node_get(f, dir, &n);
        if (e) return e;
        *ino = parent_of(f, n.r);
        node_put(f, &n);
        return 0;
    }
    uint16_t nm[255];
    int nl = to16(name, len, nm);
    if (nl < 0) return nl == -MOS_EINVAL ? -MOS_ENOENT : nl;
    dirx x;
    int e = dir_open(f, dir, &x, 0);
    if (e) return e;
    ixpath p;
    memset(&p, 0, sizeof p);
    int found = ix_find(f, &x, nm, (uint32_t)nl, &p);
    if (found == 1) {
        uint64_t rec = rd64(p.lv[p.n - 1].b + p.lv[p.n - 1].pos) & REF_MASK;
        if (rec < HIDDEN_BELOW && rec != ROOT_REC) e = -MOS_ENOENT;
        else *ino = rec;
    } else {
        e = found < 0 ? found : -MOS_ENOENT;
    }
    path_free(f, &p);
    dir_close(f, &x);
    return e;
}

static int ntfs_getattr(void* fs, uint64_t ino, fsx_stat* st) {
    ntfs* f = (ntfs*)fs;
    node n;
    int e = node_get(f, ino, &n);
    if (e) return e;
    memset(st, 0, sizeof *st);
    st->ino = ino;
    uint8_t* si = a_find(f, n.r, AT_SI, 0, 0);
    uint32_t fa = 0;
    if (si && a_vlen(si) >= 0x24) {
        uint8_t* v = a_val(si);
        st->ctime = unix_time(rd64(v + 0x10));
        st->mtime = unix_time(rd64(v + 8));
        st->atime = unix_time(rd64(v + 0x18));
        fa = rd32(v + 0x20);
    }
    st->links = count_links(f, n.r);
    if (!st->links) st->links = (ino == ROOT_REC) ? 1 : 0;
    char tgt[1024];
    int ll = link_target(f, &n, tgt, sizeof tgt);
    if (ll > 0) {
        st->mode = FSX_IFLNK | 0777;
        st->size = (uint64_t)ll;
    } else if (rd16(n.r + 0x16) & MFT_DIR) {
        st->mode = FSX_IFDIR | 0755;
        ainfo ia;
        if (attr_get(f, ino, n.r, AT_IALLOC, I30, 4, &ia) == 0) {
            st->size = ia.present ? ia.size : 0;
            st->blocks = ia.present ? ia.alloc / 512 : 0;
            ai_free(f, &ia);
        }
    } else {
        st->mode = FSX_IFREG | 0644;
        ainfo d;
        if ((e = attr_get(f, ino, n.r, AT_DATA, 0, 0, &d)) == 0) {
            st->size = d.size;
            st->blocks = d.nonres ? d.csize / 512 : 0;
            ai_free(f, &d);
        }
    }
    if (fa & FA_RO) st->mode &= ~0222u;
    node_put(f, &n);
    return e;
}

static int ntfs_setattr(void* fs, uint64_t ino, const fsx_stat* st, unsigned mask) {
    ntfs* f = (ntfs*)fs;
    int e = writable(f, ino);
    if (e) return e;
    if (!(mask & (FSX_SET_MODE | FSX_SET_MTIME | FSX_SET_ATIME))) return 0;
    node n;
    if ((e = node_get(f, ino, &n))) return e;
    uint8_t* si = a_find(f, n.r, AT_SI, 0, 0);
    if (!si || a_vlen(si) < 0x24) e = -MOS_EIO;
    else {
        uint8_t* v = a_val(si);
        if (mask & FSX_SET_MODE) {
            uint32_t fa = rd32(v + 0x20);
            wr32(v + 0x20, (st->mode & 0200) ? fa & ~(uint32_t)FA_RO : fa | FA_RO);
        }
        if (mask & FSX_SET_MTIME) wr64(v + 8, nt_time(st->mtime));
        if (mask & FSX_SET_ATIME) wr64(v + 0x18, nt_time(st->atime));
        wr64(v + 0x10, nt_time(fsx_now(f->d)));
        e = rec_write(f, ino, n.r);
    }
    node_put(f, &n);
    return e;
}

static int64_t ntfs_read(void* fs, uint64_t ino, uint64_t off, void* buf, size_t len) {
    ntfs* f = (ntfs*)fs;
    node n;
    int e = node_get(f, ino, &n);
    if (e) return e;
    int64_t got = 0;
    if (rd16(n.r + 0x16) & MFT_DIR) {
        int ll;
        char tgt[1024];
        if ((ll = link_target(f, &n, tgt, sizeof tgt)) <= 0) {
            node_put(f, &n);
            return -MOS_EISDIR;
        }
        if (off < (uint64_t)ll) {
            got = (int64_t)((uint64_t)ll - off < len ? (uint64_t)ll - off : len);
            memcpy(buf, tgt + off, (size_t)got);
        }
        node_put(f, &n);
        return got;
    }
    ainfo d;
    if ((e = attr_get(f, ino, n.r, AT_DATA, 0, 0, &d))) {
        node_put(f, &n);
        return e;
    }
    char tgt[1024];
    int ll = link_target(f, &n, tgt, sizeof tgt);
    if (ll > 0) { /* a link reads as its target, like ext */
        if (off < (uint64_t)ll) {
            got = (int64_t)((uint64_t)ll - off < len ? (uint64_t)ll - off : len);
            memcpy(buf, tgt + off, (size_t)got);
        }
    } else if (d.present && off < d.size) {
        size_t k = d.size - off < len ? (size_t)(d.size - off) : len;
        e = ai_read(f, &d, off, (uint8_t*)buf, k);
        got = e ? e : (int64_t)k;
    }
    ai_free(f, &d);
    node_put(f, &n);
    return got;
}

/* the unnamed $DATA of a file, writable: base record only, not compressed or encrypted.
 * Creates an empty resident one if missing. Returns the attribute in n.r. */
static int data_attr(ntfs* f, node* n, ainfo* d, uint8_t** a) {
    if (a_find(f, n->r, AT_ALIST, 0, 0)) return -MOS_EROFS;
    if (rd16(n->r + 0x16) & MFT_DIR) return -MOS_EISDIR;
    *a = a_find(f, n->r, AT_DATA, 0, 0);
    if (!*a) {
        uint8_t img[0x20];
        uint32_t len = build_res(img, AT_DATA, 0, 0, 0, 0, 0);
        int e = a_insert(f, n->r, img, len, a);
        if (e) return e;
    }
    int e = attr_get(f, n->num, n->r, AT_DATA, 0, 0, d);
    if (e) return e;
    if (d->flags & (AF_COMPRESSED | AF_ENCRYPTED)) {
        ai_free(f, d);
        return -MOS_EROFS;
    }
    return 0;
}

/* clusters behind [v0, v1): fills holes and extends; new extents are recorded in got */
static int ensure_alloc(ntfs* f, ainfo* d, uint64_t v0, uint64_t v1, rlist* got) {
    uint64_t total = rl_total(&d->rl);
    int e = 0;
    for (uint64_t v = v0; v < v1 && v < total && !e;) {
        int64_t lcn;
        uint64_t cnt;
        if (rl_map(&d->rl, v, &lcn, &cnt) < 0) return -MOS_EIO;
        uint64_t take = cnt < v1 - v ? cnt : v1 - v;
        if (lcn < 0) {
            rlist ext = {0, 0, 0};
            if ((e = clus_get(f, take, f->alloc_hint, &ext))) break;
            for (uint32_t i = 0; !e && i < ext.n; i++) {
                e = rl_set(f, &d->rl, v + ext.r[i].vcn, ext.r[i].lcn, ext.r[i].len);
                if (!e) e = rl_push(f, got, v + ext.r[i].vcn, ext.r[i].lcn, ext.r[i].len);
                /* a filled hole below the valid length must read as zeros */
                if (!e) e = fsx_czero(f->c, (uint64_t)ext.r[i].lcn << f->cs_bits, ext.r[i].len << f->cs_bits);
            }
            if (e) free_runs(f, &ext, 0);
            rl_free(f, &ext);
        }
        v += take;
    }
    if (!e && v1 > total) {
        rlist ext = {0, 0, 0};
        int64_t h = rl_last_lcn(&d->rl);
        if (!(e = clus_get(f, v1 - total, h < 0 ? f->alloc_hint : (uint64_t)h, &ext))) {
            for (uint32_t i = 0; !e && i < ext.n; i++) {
                e = rl_push(f, &d->rl, total + ext.r[i].vcn, ext.r[i].lcn, ext.r[i].len);
                if (!e) e = rl_push(f, got, total + ext.r[i].vcn, ext.r[i].lcn, ext.r[i].len);
            }
            if (e) free_runs(f, &ext, 0);
        }
        rl_free(f, &ext);
    }
    return e;
}

/* does the attribute, rebuilt with d's runs, still fit in the record? */
static int nonres_fits(uint8_t* r, uint8_t* a, ainfo* d) {
    uint32_t len = nonres_len(&d->rl, a[9], d->flags), old = rd32(a + 4);
    return len <= old || len - old <= rec_free(r);
}

static int nonres_store(ntfs* f, uint8_t* r, uint8_t* a, ainfo* d) {
    uint8_t img[1024];
    uint16_t nm[255];
    uint32_t nl = a[9];
    if (nonres_len(&d->rl, nl, d->flags) > sizeof img) return -MOS_ENOSPC;
    for (uint32_t i = 0; i < nl; i++) nm[i] = rd16(a + rd16(a + 0x0A) + 2 * i);
    uint32_t len = build_nonres(f, img, rd32(a), nm, nl, d->flags, d->cu, &d->rl, d->size, d->init);
    return a_replace(r, a, img, len);
}

/* resident -> non-resident with at least need bytes allocated */
static int make_nonres(ntfs* f, node* n, uint8_t* a, uint64_t need) {
    uint32_t vl = a_vlen(a);
    uint64_t bytes = need > vl ? need : vl;
    uint64_t ncl = (bytes + f->cs - 1) >> f->cs_bits;
    if (!ncl) ncl = 1;
    rlist ext = {0, 0, 0};
    int e = clus_get(f, ncl, f->alloc_hint, &ext);
    if (e) return e;
    if (vl) e = rl_io(f, &ext, 0, a_val(a), vl, 1);
    uint8_t img[1024];
    if (!e && nonres_len(&ext, 0, 0) > sizeof img) e = -MOS_ENOSPC;
    if (!e) {
        uint32_t len = build_nonres(f, img, AT_DATA, 0, 0, 0, 0, &ext, vl, vl);
        e = a_replace(n->r, a, img, len);
    }
    if (e) free_runs(f, &ext, 0);
    rl_free(f, &ext);
    return e;
}

static int64_t ntfs_write(void* fs, uint64_t ino, uint64_t off, const void* buf, size_t len) {
    ntfs* f = (ntfs*)fs;
    int e = writable(f, ino);
    if (e) return e;
    if (!len) return 0;
    uint64_t end = off + len;
    if (end < off || end > (1ull << 44)) return -MOS_EFBIG;
    node n;
    if ((e = node_get(f, ino, &n))) return e;
    ainfo d;
    memset(&d, 0, sizeof d);
    uint8_t* a;
    rlist got = {0, 0, 0};
    uint64_t old_size = 0;
    if ((e = data_attr(f, &n, &d, &a))) goto out;
    old_size = d.size;
    if (!d.nonres) {
        if (end <= d.vlen) {
            memcpy(a_val(a) + off, buf, len);
            goto done;
        }
        if (end + 0x100 <= f->rs && res_resize(n.r, a, (uint32_t)end) == 0) {
            memcpy(a_val(a) + off, buf, len);
            goto done;
        }
        if ((e = make_nonres(f, &n, a, end))) goto out;
        ai_free(f, &d);
        a = a_find(f, n.r, AT_DATA, 0, 0);
        if ((e = attr_get(f, n.num, n.r, AT_DATA, 0, 0, &d))) goto out;
    }
    {
        uint64_t v0 = off >> f->cs_bits, v1 = (end + f->cs - 1) >> f->cs_bits;
        if ((e = ensure_alloc(f, &d, v0, v1, &got))) goto out;
        if (!nonres_fits(n.r, a, &d)) {
            e = -MOS_ENOSPC;
            free_runs(f, &got, 0);
            goto out;
        }
        if (off > d.init && (e = rl_zero(f, &d.rl, d.init, off - d.init))) goto out;
        if ((e = rl_io(f, &d.rl, off, (uint8_t*)buf, len, 1))) goto out;
        if (end > d.init) d.init = end;
        if (end > d.size) d.size = end;
        if ((e = nonres_store(f, n.r, a, &d))) goto out;
    }
done:
    si_touch(f, n.r, 1);
    if (d.size != old_size || !d.nonres) fn_sync(f, ino, n.r); /* also refreshes the record's names */
    e = rec_write(f, ino, n.r);
out:
    rl_free(f, &got);
    ai_free(f, &d);
    node_put(f, &n);
    return e ? e : (int64_t)len;
}

static int ntfs_truncate(void* fs, uint64_t ino, uint64_t size) {
    ntfs* f = (ntfs*)fs;
    int e = writable(f, ino);
    if (e) return e;
    if (size > (1ull << 44)) return -MOS_EFBIG;
    node n;
    if ((e = node_get(f, ino, &n))) return e;
    ainfo d;
    memset(&d, 0, sizeof d);
    uint8_t* a;
    rlist got = {0, 0, 0}, cut = {0, 0, 0};
    if ((e = data_attr(f, &n, &d, &a))) goto out;
    if (!d.nonres) {
        if (size <= d.vlen || (size + 0x100 <= f->rs && res_resize(n.r, a, (uint32_t)size) == 0)) {
            if (size <= d.vlen) e = res_resize(n.r, a, (uint32_t)size);
            goto done;
        }
        if ((e = make_nonres(f, &n, a, size))) goto out;
        ai_free(f, &d);
        a = a_find(f, n.r, AT_DATA, 0, 0);
        if ((e = attr_get(f, n.num, n.r, AT_DATA, 0, 0, &d))) goto out;
    }
    if (!size) { /* back to an empty resident attribute */
        uint8_t img[0x20];
        uint32_t len = build_res(img, AT_DATA, 0, 0, 0, 0, 0);
        if ((e = a_replace(n.r, a, img, len))) goto out;
        if ((e = rec_write(f, ino, n.r))) goto out;
        e = free_runs(f, &d.rl, 0);
        ai_free(f, &d);
        if (!e && !(e = rec_read(f, ino, n.r))) goto done;
        goto out;
    }
    {
        uint64_t ncl = (size + f->cs - 1) >> f->cs_bits, total = rl_total(&d.rl);
        if (ncl < total) {
            if ((e = rl_copy(f, &cut, &d.rl))) goto out;
            rl_truncate(&d.rl, ncl);
        } else if (ncl > total) {
            if ((e = ensure_alloc(f, &d, total, ncl, &got))) goto out;
        }
        if (!nonres_fits(n.r, a, &d)) {
            free_runs(f, &got, 0);
            e = -MOS_ENOSPC;
            goto out;
        }
        d.size = size;
        if (d.init > size) d.init = size;
        if ((e = nonres_store(f, n.r, a, &d))) goto out;
    }
done:
    si_touch(f, n.r, 1);
    fn_sync(f, ino, n.r);
    e = rec_write(f, ino, n.r);
    if (!e && cut.n) e = free_runs(f, &cut, (size + f->cs - 1) >> f->cs_bits);
out:
    rl_free(f, &got);
    rl_free(f, &cut);
    ai_free(f, &d);
    node_put(f, &n);
    return e;
}

static int ntfs_readdir(void* fs, uint64_t dir, uint64_t* cookie, fsx_dirent* out) {
    ntfs* f = (ntfs*)fs;
    dirx x;
    int e = dir_open(f, dir, &x, 0);
    if (e) return e;
    uint64_t k = *cookie >> 20;
    uint32_t idx = (uint32_t)(*cookie & 0xFFFFF);
    uint8_t* b = (uint8_t*)nalloc(f, x.ibs > f->rs ? x.ibs : f->rs);
    int res = 0;
    if (!b) e = -MOS_ENOMEM;
    while (!e) {
        uint32_t h;
        if (k == 0) {
            ixlv L;
            memset(&L, 0, sizeof L);
            e = root_load(f, &x, &L);
            if (!e) memcpy(b, L.b, 0x10 + NH_LEN(L.b, 0x10));
            nfree(f, L.b);
            h = 0x10;
        } else {
            if (k - 1 >= ix_blocks(&x)) break;
            int v = ixbm_get(f, &x, k - 1);
            if (v < 0) e = v;
            if (v <= 0) {
                k++;
                idx = 0;
                continue;
            }
            e = ix_read(f, &x, (int64_t)(((k - 1) * x.ibs) >> x.vbits), b);
            h = 0x18;
        }
        if (e) break;
        uint32_t o = h + NH_EOFF(b, h), i = 0;
        for (; !(e_flags(b + o) & IE_END); o += e_len(b + o), i++) {
            if (i < idx) continue;
            uint8_t* en = b + o;
            uint64_t rec = rd64(en) & REF_MASK;
            const uint8_t* fn = en + 0x10;
            if (fn[0x41] == NS_DOS || rec < HIDDEN_BELOW) continue;
            uint16_t u[255];
            uint32_t nl = fn[0x40];
            for (uint32_t c = 0; c < nl; c++) u[c] = rd16(fn + 0x42 + 2 * c);
            int l = fsx_utf16_to_utf8(u, nl, out->name, sizeof out->name - 1);
            if (l < 0) continue;
            out->name[l] = 0;
            out->ino = rec;
            uint32_t fa = rd32(fn + 0x38), tag = rd32(fn + 0x3C);
            if ((fa & FA_REPARSE) && (tag == TAG_SYMLINK || tag == TAG_MOUNT || tag == TAG_LX)) out->mode = FSX_IFLNK;
            else out->mode = (fa & FA_I30) ? FSX_IFDIR : FSX_IFREG;
            *cookie = (k << 20) | (i + 1);
            res = 1;
            break;
        }
        if (res) break;
        k++;
        idx = 0;
    }
    nfree(f, b);
    dir_close(f, &x);
    return e ? e : res;
}

/* a $FILE_NAME value for (parent, name) */
static uint32_t fn_build(uint8_t* fn, uint64_t pref, const uint16_t* nm, uint32_t nl, uint32_t fa, uint64_t t) {
    memset(fn, 0, 0x42);
    wr64(fn, pref);
    for (int i = 0; i < 4; i++) wr64(fn + 8 + 8 * i, t);
    wr32(fn + 0x38, fa);
    fn[0x40] = (uint8_t)nl;
    fn[0x41] = NS_POSIX;
    for (uint32_t i = 0; i < nl; i++) wr16(fn + 0x42 + 2 * i, nm[i]);
    return 0x42 + nl * 2;
}

static int ntfs_create(void* fs, uint64_t dir, const char* name, size_t len, uint32_t mode, uint64_t* ino) {
    ntfs* f = (ntfs*)fs;
    if (f->ro) return -MOS_EROFS;
    uint32_t type = mode & FSX_IFMT;
    if (type != FSX_IFREG && type != FSX_IFDIR) return -MOS_EPERM;
    uint16_t nm[255];
    int nl = to16(name, len, nm);
    if (nl < 0) return nl;
    uint64_t exist;
    if (ntfs_lookup(fs, dir, name, len, &exist) == 0) return -MOS_EEXIST;
    node pn;
    int e = node_get(f, dir, &pn);
    if (e) return e;
    if (!(rd16(pn.r + 0x16) & MFT_DIR)) {
        node_put(f, &pn);
        return -MOS_ENOTDIR;
    }
    uint64_t pref = dir | (uint64_t)rd16(pn.r + 0x10) << 48;
    uint8_t psi[72];
    memset(psi, 0, sizeof psi);
    uint32_t psil = 48;
    uint8_t* sa = a_find(f, pn.r, AT_SI, 0, 0);
    if (sa && a_vlen(sa) >= 72) {
        memcpy(psi, a_val(sa), 72);
        psil = 72;
    }
    node_put(f, &pn);
    uint8_t* r = (uint8_t*)nalloc(f, f->rs);
    if (!r) return -MOS_ENOMEM;
    uint64_t num = 0;
    int isdir = type == FSX_IFDIR;
    if ((e = mft_alloc(f, &num, r, isdir))) {
        nfree(f, r);
        return e;
    }
    uint64_t t = nt_time(fsx_now(f->d));
    uint8_t img[0x200], val[0x42 + 512];
    /* $STANDARD_INFORMATION: times, attributes, the parent's owner and security ids */
    uint8_t si[72];
    memset(si, 0, sizeof si);
    for (int i = 0; i < 4; i++) wr64(si + 8 * i, t);
    wr32(si + 0x20, isdir ? 0 : FA_ARCHIVE);
    if (psil == 72) {
        wr32(si + 0x30, rd32(psi + 0x30));
        wr32(si + 0x34, rd32(psi + 0x34));
    }
    uint32_t l = build_res(img, AT_SI, 0, 0, si, psil, 0);
    e = a_insert(f, r, img, l, 0);
    uint32_t fl = fn_build(val, pref, nm, (uint32_t)nl, isdir ? FA_I30 : FA_ARCHIVE, t);
    if (!e) {
        l = build_res(img, AT_FN, 0, 0, val, fl, 1);
        e = a_insert(f, r, img, l, 0);
    }
    if (!e && !isdir) {
        l = build_res(img, AT_DATA, 0, 0, 0, 0, 0);
        e = a_insert(f, r, img, l, 0);
    }
    if (!e && isdir) {
        uint8_t rv[0x30];
        memset(rv, 0, sizeof rv);
        wr32(rv, AT_FN);
        wr32(rv + 4, 1); /* collation: file names */
        wr32(rv + 8, f->ibs);
        rv[12] = (uint8_t)(f->ibs >= f->cs ? f->ibs >> f->cs_bits : f->ibs / 512);
        wr32(rv + 0x10, 0x10);
        wr32(rv + 0x14, 0x20);
        wr32(rv + 0x18, 0x20);
        wr16(rv + 0x20 + 8, 0x10);
        wr16(rv + 0x20 + 12, IE_END);
        l = build_res(img, AT_IROOT, I30, 4, rv, sizeof rv, 0);
        e = a_insert(f, r, img, l, 0);
    }
    if (!e) e = rec_write(f, num, r);
    if (!e) e = ix_add(f, dir, val, fl, num | (uint64_t)rd16(r + 0x10) << 48);
    if (e) mft_free(f, num);
    else *ino = num;
    nfree(f, r);
    return e;
}

/* the names of n under dir that go with (nm): itself and its DOS / Win32 twin */
typedef struct nref {
    uint16_t nm[255];
    uint32_t nl;
} nref;

static int names_for(ntfs* f, uint8_t* r, uint64_t dir, const uint16_t* nm, uint32_t nl, nref* out) {
    int cnt = 0, ns = -1;
    for (uint8_t* a = fn_attr(f, r, 0); a; a = fn_attr(f, r, a)) {
        uint8_t* fn = a_val(a);
        if ((rd64(fn) & REF_MASK) != dir || fn[0x40] != nl) continue;
        if (!coll(f, nm, nl, fn + 0x42, nl, 0)) ns = fn[0x41];
    }
    if (ns < 0) return 0;
    for (uint8_t* a = fn_attr(f, r, 0); a && cnt < 2; a = fn_attr(f, r, a)) {
        uint8_t* fn = a_val(a);
        if ((rd64(fn) & REF_MASK) != dir) continue;
        int same = fn[0x40] == nl && !coll(f, nm, nl, fn + 0x42, nl, 0);
        int twin = (ns == NS_WIN32 && fn[0x41] == NS_DOS) || (ns == NS_DOS && fn[0x41] == NS_WIN32);
        if (same || twin) {
            out[cnt].nl = fn[0x40];
            for (uint32_t i = 0; i < out[cnt].nl; i++) out[cnt].nm[i] = rd16(fn + 0x42 + 2 * i);
            cnt++;
        }
    }
    return cnt;
}

static void drop_fn(ntfs* f, uint8_t* r, uint64_t dir, const nref* nr) {
    for (uint8_t* a = fn_attr(f, r, 0); a; a = fn_attr(f, r, a)) {
        uint8_t* fn = a_val(a);
        if ((rd64(fn) & REF_MASK) == dir && fn[0x40] == nr->nl && !coll(f, nr->nm, nr->nl, fn + 0x42, nr->nl, 0)) {
            a_remove(r, a);
            return;
        }
    }
}

/* find a name in dir: its record number and stored spelling */
static int dir_find(ntfs* f, uint64_t dir, const char* name, size_t len, uint64_t* rec, nref* stored) {
    uint16_t nm[255];
    int nl = to16(name, len, nm);
    if (nl < 0) return nl == -MOS_EINVAL ? -MOS_ENOENT : nl;
    dirx x;
    int e = dir_open(f, dir, &x, 0);
    if (e) return e;
    ixpath p;
    memset(&p, 0, sizeof p);
    int found = ix_find(f, &x, nm, (uint32_t)nl, &p);
    if (found == 1) {
        uint8_t* en = p.lv[p.n - 1].b + p.lv[p.n - 1].pos;
        *rec = rd64(en) & REF_MASK;
        stored->nl = e_nlen(en);
        for (uint32_t i = 0; i < stored->nl; i++) stored->nm[i] = rd16(e_name(en) + 2 * i);
        if (*rec < HIDDEN_BELOW && *rec != ROOT_REC) e = -MOS_ENOENT;
    } else {
        e = found < 0 ? found : -MOS_ENOENT;
    }
    path_free(f, &p);
    dir_close(f, &x);
    return e;
}

/* remove one name (and its twin); frees the file when no name is left */
static int unlink_name(ntfs* f, uint64_t dir, uint64_t num, const nref* stored, int keep_open_check) {
    node n;
    int e = node_get(f, num, &n);
    if (e) return e;
    nref names[2];
    int cnt = names_for(f, n.r, dir, stored->nm, stored->nl, names);
    if (!cnt) { /* the index points here but the record does not know the name */
        names[0] = *stored;
        cnt = 1;
    }
    for (int i = 0; i < cnt && !e; i++) {
        e = ix_del(f, dir, names[i].nm, names[i].nl);
        if (e == -MOS_ENOENT && i > 0) e = 0;
    }
    if (e) {
        node_put(f, &n);
        return e;
    }
    for (int i = 0; i < cnt; i++) drop_fn(f, n.r, dir, &names[i]);
    uint32_t links = 0;
    for (uint8_t* a = fn_attr(f, n.r, 0); a; a = fn_attr(f, n.r, a)) links++;
    wr16(n.r + 0x12, (uint16_t)links);
    si_touch(f, n.r, 0);
    if (!count_links(f, n.r)) {
        if (keep_open_check && f->d->in_use && f->d->in_use(f->d->ctx, num)) {
            e = rec_write(f, num, n.r);
            if (!e) e = orphan_add(f, num);
        } else {
            e = file_destroy(f, num, n.r);
        }
    } else {
        e = rec_write(f, num, n.r);
    }
    node_put(f, &n);
    return e;
}

static int ntfs_remove(void* fs, uint64_t dir, const char* name, size_t len, int is_dir) {
    ntfs* f = (ntfs*)fs;
    if (f->ro) return -MOS_EROFS;
    uint64_t num;
    nref stored;
    int e = dir_find(f, dir, name, len, &num, &stored);
    if (e) return e;
    if ((e = writable(f, num))) return e;
    if (num == ROOT_REC) return -MOS_EBUSY;
    node n;
    if ((e = node_get(f, num, &n))) return e;
    int d = (rd16(n.r + 0x16) & MFT_DIR) != 0;
    char tgt[8];
    if (d && link_target(f, &n, tgt, sizeof tgt) > 0) d = 0; /* a junction goes like a link */
    node_put(f, &n);
    if (is_dir && !d) return -MOS_ENOTDIR;
    if (!is_dir && d) return -MOS_EISDIR;
    if (d) {
        dirx x;
        if ((e = dir_open(f, num, &x, 0))) return e;
        int em = dir_is_empty(f, &x);
        dir_close(f, &x);
        if (em < 0) return em;
        if (!em) return -MOS_ENOTEMPTY;
    }
    return unlink_name(f, dir, num, &stored, 1);
}

static int ntfs_rename(void* fs, uint64_t sdir, const char* sname, size_t slen, uint64_t ddir, const char* dname,
                       size_t dlen) {
    ntfs* f = (ntfs*)fs;
    if (f->ro) return -MOS_EROFS;
    uint16_t dn[255];
    int dl = to16(dname, dlen, dn);
    if (dl < 0) return dl;
    uint64_t num, dnum;
    nref sst, dst;
    int e = dir_find(f, sdir, sname, slen, &num, &sst);
    if (e) return e;
    if ((e = writable(f, num))) return e;
    node n;
    if ((e = node_get(f, num, &n))) return e;
    int isdir = (rd16(n.r + 0x16) & MFT_DIR) != 0;
    node_put(f, &n);
    int de = dir_find(f, ddir, dname, dlen, &dnum, &dst);
    if (de && de != -MOS_ENOENT) return de;
    if (!de) {
        if (dnum == num) {
            /* same file under another spelling: fall through, the old name goes away */
            int same = sdir == ddir && sst.nl == (uint32_t)dl;
            for (int i = 0; same && i < dl; i++)
                if (sst.nm[i] != dn[i]) same = 0;
            if (same) return 0;
        } else {
            if ((e = writable(f, dnum))) return e;
            node dnode;
            if ((e = node_get(f, dnum, &dnode))) return e;
            int ddir_is = (rd16(dnode.r + 0x16) & MFT_DIR) != 0;
            node_put(f, &dnode);
            if (ddir_is && !isdir) return -MOS_EISDIR;
            if (!ddir_is && isdir) return -MOS_ENOTDIR;
            if ((e = ntfs_remove(fs, ddir, dname, dlen, ddir_is))) return e;
        }
    }
    if (isdir && sdir != ddir) { /* not into its own subtree */
        uint64_t cur = ddir;
        for (int depth = 0; cur != ROOT_REC; depth++) {
            if (cur == num || depth > 4096) return -MOS_EINVAL;
            node c;
            if ((e = node_get(f, cur, &c))) return e;
            cur = parent_of(f, c.r);
            node_put(f, &c);
        }
    }
    node pn;
    if ((e = node_get(f, ddir, &pn))) return e;
    uint64_t pref = ddir | (uint64_t)rd16(pn.r + 0x10) << 48;
    node_put(f, &pn);
    if ((e = node_get(f, num, &n))) return e;
    nref names[2];
    int cnt = names_for(f, n.r, sdir, sst.nm, sst.nl, names);
    uint8_t val[0x42 + 512], img[0x260];
    uint8_t* old = 0;
    for (uint8_t* a = fn_attr(f, n.r, 0); a; a = fn_attr(f, n.r, a))
        if ((rd64(a_val(a)) & REF_MASK) == sdir && a_val(a)[0x41] != NS_DOS) old = a;
    uint32_t fa = old ? rd32(a_val(old) + 0x38) : (isdir ? FA_I30 : FA_ARCHIVE);
    uint32_t fl = fn_build(val, pref, dn, (uint32_t)dl, fa, nt_time(fsx_now(f->d)));
    if (old) memcpy(val + 8, a_val(old) + 8, 0x30);
    for (int i = 0; i < cnt; i++) drop_fn(f, n.r, sdir, &names[i]);
    uint32_t l = build_res(img, AT_FN, 0, 0, val, fl, 1);
    e = a_insert(f, n.r, img, l, 0);
    if (!e) e = ix_add(f, ddir, val, fl, num | (uint64_t)rd16(n.r + 0x10) << 48);
    if (!e) {
        if (!cnt) {
            names[0] = sst;
            cnt = 1;
        }
        for (int i = 0; i < cnt && !e; i++) {
            e = ix_del(f, sdir, names[i].nm, names[i].nl);
            if (e == -MOS_ENOENT && i > 0) e = 0;
        }
    }
    if (!e) {
        uint32_t links = 0;
        for (uint8_t* a = fn_attr(f, n.r, 0); a; a = fn_attr(f, n.r, a)) links++;
        wr16(n.r + 0x12, (uint16_t)links);
        si_touch(f, n.r, 0);
        e = rec_write(f, num, n.r);
    }
    node_put(f, &n);
    return e;
}

static int ntfs_readlink(void* fs, uint64_t ino, char* buf, size_t len) {
    ntfs* f = (ntfs*)fs;
    node n;
    int e = node_get(f, ino, &n);
    if (e) return e;
    char tgt[1024];
    int l = link_target(f, &n, tgt, sizeof tgt);
    node_put(f, &n);
    if (l <= 0) return l < 0 ? l : -MOS_EINVAL;
    if ((size_t)l > len) l = (int)len;
    memcpy(buf, tgt, (size_t)l);
    return l;
}

static int ntfs_statfs(void* fs, fsx_statfs* out) {
    ntfs* f = (ntfs*)fs;
    if (!f->free_known) {
        int e = count_free(f);
        if (e) return e;
    }
    memset(out, 0, sizeof *out);
    out->blocks = f->nclus;
    out->free_blocks = f->free_clus;
    out->block_size = f->cs;
    out->files = f->nrecs;
    out->free_files = f->free_clus * (f->cs / f->rs ? f->cs / f->rs : 1);
    memcpy(out->label, f->label, sizeof out->label);
    memcpy(out->type, f->ro ? "ntfs (ro)" : "ntfs", f->ro ? 10 : 5);
    return 0;
}

static int ntfs_release(void* fs, uint64_t ino) {
    ntfs* f = (ntfs*)fs;
    for (uint32_t i = 0; i < f->norph; i++) {
        if (f->orph[i] != ino) continue;
        f->orph[i] = f->orph[--f->norph];
        node n;
        int e = node_get(f, ino, &n);
        if (e) return e;
        if (!count_links(f, n.r) && !f->ro) e = file_destroy(f, ino, n.r);
        node_put(f, &n);
        return e;
    }
    return 0;
}

const fsx_ops fsx_ntfs_ops = {
    "ntfs",        ntfs_probe, ntfs_mount, ntfs_unmount,  ntfs_sync,    ntfs_lookup,  ntfs_getattr,
    ntfs_setattr,  ntfs_read,  ntfs_write, ntfs_truncate, ntfs_readdir, ntfs_create,  ntfs_remove,
    ntfs_rename,   ntfs_readlink, ntfs_statfs, ntfs_release, 0, 0,
};
