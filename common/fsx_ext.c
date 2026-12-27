/* ext2 / ext3 / ext4, read and write.
 *
 * Written from the on-disk format (superblock, group descriptors, bitmaps, inode tables,
 * extent trees and indirect block maps, linear and hashed (htree) directories, the
 * metadata_csum and gdt_csum checksums). Not derived from Linux source code.
 *
 * Writes go straight to the file system without using the journal, so a volume is only
 * mounted read-write when its journal is clean, and it is marked "not clean" while
 * mounted so that a crash is caught by e2fsck. Features the driver cannot keep
 * consistent (quota, bigalloc, inline data, encryption, casefolding, multi-mount
 * protection, a journal that needs recovery) make the mount read-only. */
#include "fsx.h"
#include "mos_common.h"
#include <mos/syscall.h>
#ifdef MOS_HOST_TEST
#include <string.h>
#endif

/* feature flags */
#define COMPAT_HAS_JOURNAL 0x4
#define COMPAT_SPARSE_SUPER2 0x200
#define INCOMPAT_COMPRESSION 0x1
#define INCOMPAT_FILETYPE 0x2
#define INCOMPAT_RECOVER 0x4
#define INCOMPAT_JOURNAL_DEV 0x8
#define INCOMPAT_META_BG 0x10
#define INCOMPAT_EXTENTS 0x40
#define INCOMPAT_64BIT 0x80
#define INCOMPAT_MMP 0x100
#define INCOMPAT_FLEX_BG 0x200
#define INCOMPAT_EA_INODE 0x400
#define INCOMPAT_DIRDATA 0x1000
#define INCOMPAT_CSUM_SEED 0x2000
#define INCOMPAT_LARGEDIR 0x4000
#define INCOMPAT_INLINE_DATA 0x8000
#define INCOMPAT_ENCRYPT 0x10000
#define INCOMPAT_CASEFOLD 0x20000
#define RO_SPARSE_SUPER 0x1
#define RO_LARGE_FILE 0x2
#define RO_BTREE_DIR 0x4
#define RO_HUGE_FILE 0x8
#define RO_GDT_CSUM 0x10
#define RO_DIR_NLINK 0x20
#define RO_EXTRA_ISIZE 0x40
#define RO_METADATA_CSUM 0x400

#define INCOMPAT_KNOWN                                                                                      \
    (INCOMPAT_FILETYPE | INCOMPAT_RECOVER | INCOMPAT_META_BG | INCOMPAT_EXTENTS | INCOMPAT_64BIT |          \
     INCOMPAT_MMP | INCOMPAT_FLEX_BG | INCOMPAT_EA_INODE | INCOMPAT_CSUM_SEED | INCOMPAT_LARGEDIR |         \
     INCOMPAT_INLINE_DATA | INCOMPAT_ENCRYPT | INCOMPAT_CASEFOLD)
#define INCOMPAT_RO (INCOMPAT_RECOVER | INCOMPAT_MMP | INCOMPAT_EA_INODE | INCOMPAT_INLINE_DATA | INCOMPAT_ENCRYPT | INCOMPAT_CASEFOLD)
#define RO_WRITABLE                                                                                         \
    (RO_SPARSE_SUPER | RO_LARGE_FILE | RO_BTREE_DIR | RO_HUGE_FILE | RO_GDT_CSUM | RO_DIR_NLINK |           \
     RO_EXTRA_ISIZE | RO_METADATA_CSUM)

/* inode flags */
#define IF_INDEX 0x1000
#define IF_HUGE_FILE 0x40000
#define IF_EXTENTS 0x80000
#define IF_INLINE 0x10000000

/* group descriptor flags */
#define BG_INODE_UNINIT 1
#define BG_BLOCK_UNINIT 2

#define ROOT_INO 2
#define EXT_MAGIC 0xF30A

typedef struct xent {
    uint32_t lblk, len;
    uint64_t pblk;
    uint8_t uninit;
} xent;

typedef struct inode {
    uint32_t ino;
    int dirty;
    uint8_t r[1024];
    /* extent list, loaded on demand */
    int xload, xdirty;
    xent* xa;
    uint32_t xn, xcap;
    uint64_t* tb; /* blocks of the extent tree (below the inode) */
    uint32_t tbn, tbcap;
} inode;

typedef struct ext {
    fsx_dev* d;
    fsx_cache* c;
    uint8_t sb[1024];
    uint32_t bs, per; /* block size, block numbers per indirect block */
    uint64_t nblocks;
    uint32_t first_data, bpg, ipg, ninodes, isize, first_ino;
    uint32_t ngroups, desc_size, dpb, itb; /* itb: inode table blocks per group */
    uint32_t compat, incompat, rocompat;
    int ro, csum, gdtcsum, filetype, hash_unsigned;
    uint32_t seed;
    uint8_t* gd;
    uint8_t* tmp; /* bitmap buffer */
    uint64_t free_blocks, free_inodes;
    uint32_t gen;
    uint32_t* orph;
    uint32_t norph, corph;
    char label[17];
} ext;

static uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void wr16(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static void wr32(uint8_t* p, uint32_t v) {
    wr16(p, v & 0xFFFF);
    wr16(p + 2, v >> 16);
}

/* ---------------------------------------------------------------- checksums */
static uint32_t crc32c_tab[256];
static uint16_t crc16_tab[256];
static int crc_ready;

static void crc_setup(void) {
    if (crc_ready) return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        uint16_t h = (uint16_t)i;
        for (int k = 0; k < 8; k++) {
            c = c & 1 ? (c >> 1) ^ 0x82F63B78u : c >> 1;
            h = (uint16_t)(h & 1 ? (h >> 1) ^ 0xA001 : h >> 1);
        }
        crc32c_tab[i] = c;
        crc16_tab[i] = h;
    }
    crc_ready = 1;
}

/* raw CRC32C update (no pre/post inversion), as the checksums use it */
static uint32_t crc32c(uint32_t crc, const void* p, size_t n) {
    const uint8_t* b = (const uint8_t*)p;
    while (n--) crc = crc32c_tab[(crc ^ *b++) & 0xFF] ^ (crc >> 8);
    return crc;
}

static uint16_t crc16(uint16_t crc, const void* p, size_t n) {
    const uint8_t* b = (const uint8_t*)p;
    while (n--) crc = (uint16_t)((crc >> 8) ^ crc16_tab[(crc ^ *b++) & 0xFF]);
    return crc;
}

static uint32_t inode_seed(ext* f, inode* ip) {
    uint8_t b[4];
    wr32(b, ip->ino);
    uint32_t c = crc32c(f->seed, b, 4);
    wr32(b, rd32(ip->r + 100));
    return crc32c(c, b, 4);
}

/* ---------------------------------------------------------------- group descriptors */
static uint8_t* gdp(ext* f, uint32_t g) { return f->gd + (size_t)g * f->desc_size; }
static uint64_t gd64(ext* f, uint32_t g, int lo, int hi) {
    uint8_t* p = gdp(f, g);
    uint64_t v = rd32(p + lo);
    if (f->desc_size >= 64) v |= (uint64_t)rd32(p + hi) << 32;
    return v;
}
static uint32_t gd32(ext* f, uint32_t g, int lo, int hi) {
    uint8_t* p = gdp(f, g);
    uint32_t v = rd16(p + lo);
    if (f->desc_size >= 64) v |= (uint32_t)rd16(p + hi) << 16;
    return v;
}
static void gd32_set(ext* f, uint32_t g, int lo, int hi, uint32_t v) {
    uint8_t* p = gdp(f, g);
    wr16(p + lo, v & 0xFFFF);
    if (f->desc_size >= 64) wr16(p + hi, v >> 16);
}
#define GD_BBITMAP(f, g) gd64(f, g, 0, 32)
#define GD_IBITMAP(f, g) gd64(f, g, 4, 36)
#define GD_ITABLE(f, g) gd64(f, g, 8, 40)
#define GD_FREE_BLOCKS 12, 44
#define GD_FREE_INODES 14, 46
#define GD_USED_DIRS 16, 48
#define GD_ITABLE_UNUSED 28, 50
static uint16_t gd_flags(ext* f, uint32_t g) { return rd16(gdp(f, g) + 18); }
static void gd_set_flags(ext* f, uint32_t g, uint16_t v) { wr16(gdp(f, g) + 18, v); }

static uint64_t group_first(ext* f, uint32_t g) { return f->first_data + (uint64_t)g * f->bpg; }
static uint32_t group_blocks(ext* f, uint32_t g) {
    uint64_t s = group_first(f, g);
    return f->nblocks - s < f->bpg ? (uint32_t)(f->nblocks - s) : f->bpg;
}

static int is_pow(uint32_t g, uint32_t b) {
    while (g > 1 && g % b == 0) g /= b;
    return g == 1;
}
static int has_super(ext* f, uint32_t g) {
    if (g == 0) return 1;
    if (f->compat & COMPAT_SPARSE_SUPER2) return g == rd32(f->sb + 0x24C) || g == rd32(f->sb + 0x250);
    if (!(f->rocompat & RO_SPARSE_SUPER)) return 1;
    return g == 1 || is_pow(g, 3) || is_pow(g, 5) || is_pow(g, 7);
}

static uint32_t first_meta_bg(ext* f) { return rd32(f->sb + 260); }
static uint64_t gd_block(ext* f, uint32_t g) {
    uint32_t m = g / f->dpb;
    if (!(f->incompat & INCOMPAT_META_BG) || m < first_meta_bg(f)) return f->first_data + 1 + m;
    uint32_t mg = m * f->dpb;
    return group_first(f, mg) + (uint64_t)has_super(f, mg);
}

static uint16_t gd_csum(ext* f, uint32_t g) {
    uint8_t* p = gdp(f, g);
    uint8_t gb[4];
    wr32(gb, g);
    if (f->csum) {
        uint16_t save = rd16(p + 30);
        wr16(p + 30, 0);
        uint32_t c = crc32c(f->seed, gb, 4);
        c = crc32c(c, p, f->desc_size);
        wr16(p + 30, save);
        return (uint16_t)c;
    }
    uint16_t c = crc16(0xFFFF, f->sb + 104, 16);
    c = crc16(c, gb, 4);
    c = crc16(c, p, 30);
    if (f->desc_size > 32) c = crc16(c, p + 32, f->desc_size - 32);
    return c;
}

static int gd_write(ext* f, uint32_t g) {
    if (f->csum || f->gdtcsum) wr16(gdp(f, g) + 30, gd_csum(f, g));
    return fsx_cwrite(f->c, gd_block(f, g) * f->bs + (uint64_t)(g % f->dpb) * f->desc_size, gdp(f, g), f->desc_size);
}

/* ---------------------------------------------------------------- bitmaps */
static void bset(uint8_t* b, uint32_t i) { b[i >> 3] |= (uint8_t)(1u << (i & 7)); }
static void bclr(uint8_t* b, uint32_t i) { b[i >> 3] &= (uint8_t)~(1u << (i & 7)); }
static int btst(const uint8_t* b, uint32_t i) { return (b[i >> 3] >> (i & 7)) & 1; }

static void mark_in_group(ext* f, uint8_t* b, uint32_t g, uint64_t blk, uint64_t n) {
    uint64_t s = group_first(f, g);
    for (uint64_t k = 0; k < n; k++)
        if (blk + k >= s && blk + k < s + f->bpg) bset(b, (uint32_t)(blk + k - s));
}

/* The block bitmap of a BLOCK_UNINIT group: only metadata is in use. */
static void block_bitmap_uninit(ext* f, uint32_t g, uint8_t* b) {
    memset(b, 0, f->bs);
    for (uint32_t i = f->bpg; i < f->bs * 8; i++) bset(b, i);
    for (uint32_t i = group_blocks(f, g); i < f->bpg; i++) bset(b, i);
    uint64_t s = group_first(f, g);
    int sup = has_super(f, g);
    uint32_t m = g / f->dpb;
    if (!(f->incompat & INCOMPAT_META_BG) || m < first_meta_bg(f)) {
        if (sup) {
            uint32_t old = (f->incompat & INCOMPAT_META_BG) ? first_meta_bg(f)
                                                            : (f->ngroups + f->dpb - 1) / f->dpb + rd16(f->sb + 206);
            mark_in_group(f, b, g, s, 1 + (uint64_t)old);
        }
    } else {
        if (sup) mark_in_group(f, b, g, s, 1);
        uint32_t r = g % f->dpb;
        if (r == 0 || r == 1 || r == f->dpb - 1) mark_in_group(f, b, g, s + (uint64_t)sup, 1);
    }
    for (uint32_t k = 0; k < f->ngroups; k++) {
        mark_in_group(f, b, g, GD_BBITMAP(f, k), 1);
        mark_in_group(f, b, g, GD_IBITMAP(f, k), 1);
        mark_in_group(f, b, g, GD_ITABLE(f, k), f->itb);
    }
}

static int bitmap_load(ext* f, uint32_t g, int inodes, uint8_t* b) {
    uint16_t fl = gd_flags(f, g);
    if (inodes && (fl & BG_INODE_UNINIT) && (f->csum || f->gdtcsum)) {
        memset(b, 0, f->bs);
        for (uint32_t i = f->ipg; i < f->bs * 8; i++) bset(b, i);
        return 0;
    }
    if (!inodes && (fl & BG_BLOCK_UNINIT) && (f->csum || f->gdtcsum)) {
        block_bitmap_uninit(f, g, b);
        return 0;
    }
    uint64_t blk = inodes ? GD_IBITMAP(f, g) : GD_BBITMAP(f, g);
    if (!blk || blk >= f->nblocks) return -MOS_EIO;
    return fsx_cread(f->c, blk * f->bs, b, f->bs);
}

static int bitmap_store(ext* f, uint32_t g, int inodes, uint8_t* b) {
    uint64_t blk = inodes ? GD_IBITMAP(f, g) : GD_BBITMAP(f, g);
    int r = fsx_cwrite(f->c, blk * f->bs, b, f->bs);
    if (r) return r;
    uint8_t* p = gdp(f, g);
    if (f->csum) {
        uint32_t c = crc32c(f->seed, b, (inodes ? f->ipg : f->bpg) / 8);
        wr16(p + (inodes ? 26 : 24), c & 0xFFFF);
        if (f->desc_size >= 64) wr16(p + (inodes ? 58 : 56), c >> 16);
    }
    gd_set_flags(f, g, (uint16_t)(gd_flags(f, g) & ~(inodes ? BG_INODE_UNINIT : BG_BLOCK_UNINIT)));
    return 0;
}

/* ---------------------------------------------------------------- block allocation */
typedef struct fbatch {
    uint64_t start;
    uint32_t n;
} fbatch;

static int alloc_blocks(ext* f, uint64_t goal, uint32_t want, uint64_t* start, uint32_t* got) {
    if (f->free_blocks == 0 || want == 0) return -MOS_ENOSPC;
    if (goal < f->first_data || goal >= f->nblocks) goal = f->first_data;
    uint32_t g0 = (uint32_t)((goal - f->first_data) / f->bpg);
    for (uint32_t k = 0; k <= f->ngroups; k++) {
        uint32_t g = (g0 + k) % f->ngroups;
        if (gd32(f, g, GD_FREE_BLOCKS) == 0) continue;
        int r = bitmap_load(f, g, 0, f->tmp);
        if (r) return r;
        uint32_t nb = group_blocks(f, g);
        uint32_t from = (k == 0) ? (uint32_t)(goal - group_first(f, g)) : 0;
        uint32_t i = from;
        while (i < nb && btst(f->tmp, i)) i++;
        if (i >= nb && from) {
            i = 0;
            while (i < from && btst(f->tmp, i)) i++;
            if (i >= from) continue;
        }
        if (i >= nb) continue;
        uint32_t n = 0;
        while (i + n < nb && n < want && !btst(f->tmp, i + n)) bset(f->tmp, i + n), n++;
        if ((r = bitmap_store(f, g, 0, f->tmp))) return r;
        gd32_set(f, g, GD_FREE_BLOCKS, gd32(f, g, GD_FREE_BLOCKS) - n);
        if ((r = gd_write(f, g))) return r;
        f->free_blocks -= n;
        *start = group_first(f, g) + i;
        *got = n;
        return 0;
    }
    return -MOS_ENOSPC;
}

static int free_run(ext* f, uint64_t start, uint32_t n) {
    while (n) {
        if (start < f->first_data || start >= f->nblocks) return -MOS_EIO;
        uint32_t g = (uint32_t)((start - f->first_data) / f->bpg);
        uint32_t i = (uint32_t)(start - group_first(f, g));
        uint32_t take = f->bpg - i < n ? f->bpg - i : n;
        int r = bitmap_load(f, g, 0, f->tmp);
        if (r) return r;
        uint32_t freed = 0;
        for (uint32_t k = 0; k < take; k++)
            if (btst(f->tmp, i + k)) bclr(f->tmp, i + k), freed++;
        if ((r = bitmap_store(f, g, 0, f->tmp))) return r;
        gd32_set(f, g, GD_FREE_BLOCKS, gd32(f, g, GD_FREE_BLOCKS) + freed);
        if ((r = gd_write(f, g))) return r;
        f->free_blocks += freed;
        fsx_cache_forget(f->c, start, take);
        start += take;
        n -= take;
    }
    return 0;
}

static int fb_add(ext* f, fbatch* b, uint64_t blk, uint32_t n) {
    if (b->n && b->start + b->n == blk && b->n + n < 65536) {
        b->n += n;
        return 0;
    }
    int r = b->n ? free_run(f, b->start, b->n) : 0;
    b->start = blk;
    b->n = n;
    return r;
}
static int fb_flush(ext* f, fbatch* b) {
    int r = b->n ? free_run(f, b->start, b->n) : 0;
    b->n = 0;
    return r;
}

/* ---------------------------------------------------------------- inodes */
static uint32_t i_flags(inode* ip) { return rd32(ip->r + 32); }
static uint32_t i_mode(inode* ip) { return rd16(ip->r); }
static uint64_t i_size(inode* ip) { return rd32(ip->r + 4) | (uint64_t)rd32(ip->r + 108) << 32; }
static void i_set_size(inode* ip, uint64_t s) {
    wr32(ip->r + 4, (uint32_t)s);
    wr32(ip->r + 108, (uint32_t)(s >> 32));
    ip->dirty = 1;
}
static uint32_t i_links(inode* ip) { return rd16(ip->r + 26); }
static uint64_t i_acl(inode* ip) { return rd32(ip->r + 104) | (uint64_t)rd16(ip->r + 118) << 32; }
static uint64_t i_blocks512(ext* f, inode* ip) {
    uint64_t v = rd32(ip->r + 28) | (uint64_t)rd16(ip->r + 116) << 32;
    return (i_flags(ip) & IF_HUGE_FILE) ? v * (f->bs / 512) : v;
}
static void i_blocks_add(ext* f, inode* ip, int64_t nblk) {
    uint64_t v = rd32(ip->r + 28) | (uint64_t)rd16(ip->r + 116) << 32;
    int64_t unit = (i_flags(ip) & IF_HUGE_FILE) ? 1 : (int64_t)(f->bs / 512);
    v = (uint64_t)((int64_t)v + nblk * unit);
    wr32(ip->r + 28, (uint32_t)v);
    wr16(ip->r + 116, (uint32_t)(v >> 32) & 0xFFFF);
    ip->dirty = 1;
}

static void set_time(ext* f, inode* ip, int off, int extra_off, uint64_t t) {
    wr32(ip->r + off, (uint32_t)t);
    if (f->isize > 128 && 128 + rd16(ip->r + 128) >= extra_off + 4) {
        int64_t lo = (int32_t)(uint32_t)t;
        uint32_t epoch = (uint32_t)(((int64_t)t - lo) >> 32) & 3;
        wr32(ip->r + extra_off, epoch);
    }
    ip->dirty = 1;
}
static uint64_t get_time(ext* f, inode* ip, int off, int extra_off) {
    int64_t t = (int32_t)rd32(ip->r + off);
    if (f->isize > 128 && 128 + rd16(ip->r + 128) >= extra_off + 4) t += (int64_t)(rd32(ip->r + extra_off) & 3) << 32;
    return t < 0 ? 0 : (uint64_t)t;
}
#define T_ATIME 8, 140
#define T_CTIME 12, 132
#define T_MTIME 16, 136
#define T_CRTIME 144, 148

static int iloc(ext* f, uint32_t ino, uint64_t* byte) {
    if (ino < 1 || ino > f->ninodes) return -MOS_ENOENT;
    uint32_t g = (ino - 1) / f->ipg, i = (ino - 1) % f->ipg;
    uint64_t t = GD_ITABLE(f, g);
    if (!t || t >= f->nblocks) return -MOS_EIO;
    *byte = t * f->bs + (uint64_t)i * f->isize;
    return 0;
}

static int iget(ext* f, uint32_t ino, inode* ip) {
    memset(ip, 0, offsetof(inode, r));
    ip->xload = 0;
    ip->xa = 0;
    ip->tb = 0;
    ip->xn = ip->xcap = ip->tbn = ip->tbcap = 0;
    ip->ino = ino;
    uint64_t at;
    int r = iloc(f, ino, &at);
    if (r) return r;
    return fsx_cread(f->c, at, ip->r, f->isize);
}

static int iput(ext* f, inode* ip) {
    int r = 0;
    if (ip->dirty && !f->ro) {
        if (f->csum) {
            uint8_t* p = ip->r;
            int hi = f->isize > 128 && rd16(p + 128) >= 4;
            wr16(p + 124, 0);
            if (hi) wr16(p + 130, 0);
            uint32_t c = crc32c(inode_seed(f, ip), p, f->isize);
            wr16(p + 124, c & 0xFFFF);
            if (hi) wr16(p + 130, c >> 16);
        }
        uint64_t at;
        r = iloc(f, ip->ino, &at);
        if (!r) r = fsx_cwrite(f->c, at, ip->r, f->isize);
        ip->dirty = 0;
    }
    if (ip->xa) f->d->free(ip->xa);
    if (ip->tb) f->d->free(ip->tb);
    ip->xa = 0;
    ip->tb = 0;
    ip->xload = 0;
    return r;
}

static int alloc_inode(ext* f, uint32_t near_group, int is_dir, uint32_t* out) {
    if (f->free_inodes == 0) return -MOS_ENOSPC;
    for (uint32_t k = 0; k < f->ngroups; k++) {
        uint32_t g = (near_group + k) % f->ngroups;
        if (gd32(f, g, GD_FREE_INODES) == 0) continue;
        int r = bitmap_load(f, g, 1, f->tmp);
        if (r) return r;
        uint32_t i = 0;
        for (; i < f->ipg; i++) {
            if (btst(f->tmp, i)) continue;
            if (g * f->ipg + i + 1 < f->first_ino) continue;
            break;
        }
        if (i >= f->ipg) continue;
        bset(f->tmp, i);
        if ((r = bitmap_store(f, g, 1, f->tmp))) return r;
        gd32_set(f, g, GD_FREE_INODES, gd32(f, g, GD_FREE_INODES) - 1);
        if (is_dir) gd32_set(f, g, GD_USED_DIRS, gd32(f, g, GD_USED_DIRS) + 1);
        if (f->csum || f->gdtcsum) {
            uint32_t unused = gd32(f, g, GD_ITABLE_UNUSED);
            if (i >= f->ipg - unused) gd32_set(f, g, GD_ITABLE_UNUSED, f->ipg - i - 1);
        }
        if ((r = gd_write(f, g))) return r;
        f->free_inodes--;
        *out = g * f->ipg + i + 1;
        return 0;
    }
    return -MOS_ENOSPC;
}

static int free_inode(ext* f, uint32_t ino, int is_dir) {
    uint32_t g = (ino - 1) / f->ipg, i = (ino - 1) % f->ipg;
    int r = bitmap_load(f, g, 1, f->tmp);
    if (r) return r;
    if (!btst(f->tmp, i)) return 0;
    bclr(f->tmp, i);
    if ((r = bitmap_store(f, g, 1, f->tmp))) return r;
    gd32_set(f, g, GD_FREE_INODES, gd32(f, g, GD_FREE_INODES) + 1);
    if (is_dir && gd32(f, g, GD_USED_DIRS)) gd32_set(f, g, GD_USED_DIRS, gd32(f, g, GD_USED_DIRS) - 1);
    f->free_inodes++;
    return gd_write(f, g);
}

/* ---------------------------------------------------------------- extents */
static int x_push(ext* f, inode* ip, uint32_t lblk, uint32_t len, uint64_t pblk, int uninit) {
    if (ip->xn == ip->xcap) {
        uint32_t nc = ip->xcap ? ip->xcap * 2 : 8;
        xent* n = (xent*)f->d->alloc(nc * sizeof *n);
        if (!n) return -MOS_ENOMEM;
        if (ip->xa) {
            memcpy(n, ip->xa, ip->xn * sizeof *n);
            f->d->free(ip->xa);
        }
        ip->xa = n;
        ip->xcap = nc;
    }
    ip->xa[ip->xn].lblk = lblk;
    ip->xa[ip->xn].len = len;
    ip->xa[ip->xn].pblk = pblk;
    ip->xa[ip->xn].uninit = (uint8_t)uninit;
    ip->xn++;
    return 0;
}

static int tb_push(ext* f, inode* ip, uint64_t blk) {
    if (ip->tbn == ip->tbcap) {
        uint32_t nc = ip->tbcap ? ip->tbcap * 2 : 4;
        uint64_t* n = (uint64_t*)f->d->alloc(nc * sizeof *n);
        if (!n) return -MOS_ENOMEM;
        if (ip->tb) {
            memcpy(n, ip->tb, ip->tbn * sizeof *n);
            f->d->free(ip->tb);
        }
        ip->tb = n;
        ip->tbcap = nc;
    }
    ip->tb[ip->tbn++] = blk;
    return 0;
}

static int x_walk(ext* f, inode* ip, const uint8_t* node, uint32_t bytes, int depth_left) {
    if (rd16(node) != EXT_MAGIC) return -MOS_EIO;
    uint32_t n = rd16(node + 2), max = rd16(node + 4), depth = rd16(node + 6);
    if (n > max || 12 + max * 12 > bytes || (int)depth > depth_left) return -MOS_EIO;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* e = node + 12 + i * 12;
        int r;
        if (depth == 0) {
            uint32_t len = rd16(e + 4);
            int un = len > 32768;
            if (un) len -= 32768;
            uint64_t p = rd32(e + 8) | (uint64_t)rd16(e + 6) << 32;
            if (!len || p + len > f->nblocks) return -MOS_EIO;
            if ((r = x_push(f, ip, rd32(e), len, p, un))) return r;
        } else {
            uint64_t child = rd32(e + 4) | (uint64_t)rd16(e + 8) << 32;
            if (!child || child >= f->nblocks) return -MOS_EIO;
            if ((r = tb_push(f, ip, child))) return r;
            uint8_t* b = (uint8_t*)f->d->alloc(f->bs);
            if (!b) return -MOS_ENOMEM;
            r = fsx_cread(f->c, child * f->bs, b, f->bs);
            if (!r) r = x_walk(f, ip, b, f->bs, (int)depth - 1);
            f->d->free(b);
            if (r) return r;
        }
    }
    return 0;
}

static int x_load(ext* f, inode* ip) {
    if (ip->xload) return 0;
    ip->xn = 0;
    ip->tbn = 0;
    int r = x_walk(f, ip, ip->r + 40, 60, 5);
    if (r) return r;
    for (uint32_t i = 1; i < ip->xn; i++)
        if (ip->xa[i].lblk < ip->xa[i - 1].lblk + ip->xa[i - 1].len) return -MOS_EIO;
    ip->xload = 1;
    return 0;
}

/* index of the first extent that ends after lblk */
static uint32_t x_find(inode* ip, uint32_t lblk) {
    uint32_t lo = 0, hi = ip->xn;
    while (lo < hi) {
        uint32_t m = (lo + hi) / 2;
        if ((uint64_t)ip->xa[m].lblk + ip->xa[m].len <= lblk) lo = m + 1;
        else hi = m;
    }
    return lo;
}

static int x_insert_at(ext* f, inode* ip, uint32_t at, xent e) {
    int r = x_push(f, ip, 0, 0, 0, 0);
    if (r) return r;
    memmove(ip->xa + at + 1, ip->xa + at, (ip->xn - 1 - at) * sizeof(xent));
    ip->xa[at] = e;
    return 0;
}

/* Remove the mapping of [from, to); free the physical blocks if fb is given. */
static int x_punch(ext* f, inode* ip, uint64_t from, uint64_t to, fbatch* fb) {
    uint32_t i = x_find(ip, (uint32_t)(from > 0xFFFFFFFFu ? 0xFFFFFFFFu : from));
    int r;
    while (i < ip->xn && ip->xa[i].lblk < to) {
        xent* e = &ip->xa[i];
        uint64_t es = e->lblk, ee = (uint64_t)e->lblk + e->len;
        uint64_t cs = es > from ? es : from, ce = ee < to ? ee : to;
        if (cs >= ce) {
            i++;
            continue;
        }
        if (fb) {
            if ((r = fb_add(f, fb, e->pblk + (cs - es), (uint32_t)(ce - cs)))) return r;
            i_blocks_add(f, ip, -(int64_t)(ce - cs));
        }
        ip->xdirty = 1;
        if (cs == es && ce == ee) { /* whole extent */
            memmove(ip->xa + i, ip->xa + i + 1, (ip->xn - i - 1) * sizeof(xent));
            ip->xn--;
        } else if (cs == es) { /* head */
            e->pblk += ce - es;
            e->len = (uint32_t)(ee - ce);
            e->lblk = (uint32_t)ce;
            i++;
        } else if (ce == ee) { /* tail */
            e->len = (uint32_t)(cs - es);
            i++;
        } else { /* middle: split in two */
            xent tail = *e;
            tail.lblk = (uint32_t)ce;
            tail.pblk = e->pblk + (ce - es);
            tail.len = (uint32_t)(ee - ce);
            e->len = (uint32_t)(cs - es);
            if ((r = x_insert_at(f, ip, i + 1, tail))) return r;
            i += 2;
        }
    }
    return 0;
}

/* Map [lblk, lblk+len) to pblk (the range must be unmapped). Merges with neighbours. */
static int x_map(ext* f, inode* ip, uint32_t lblk, uint64_t pblk, uint32_t len, int uninit) {
    uint32_t at = x_find(ip, lblk);
    uint32_t maxlen = uninit ? 32767 : 32768;
    ip->xdirty = 1;
    if (at > 0) {
        xent* p = &ip->xa[at - 1];
        if (p->lblk + p->len == lblk && p->pblk + p->len == pblk && p->uninit == uninit && p->len + len <= maxlen) {
            p->len += len;
            if (at < ip->xn) { /* now maybe touching the next one */
                xent* n = &ip->xa[at];
                if (p->lblk + p->len == n->lblk && p->pblk + p->len == n->pblk && n->uninit == uninit &&
                    p->len + n->len <= maxlen) {
                    p->len += n->len;
                    memmove(ip->xa + at, ip->xa + at + 1, (ip->xn - at - 1) * sizeof(xent));
                    ip->xn--;
                }
            }
            return 0;
        }
    }
    if (at < ip->xn) {
        xent* n = &ip->xa[at];
        if (lblk + len == n->lblk && pblk + len == n->pblk && n->uninit == uninit && n->len + len <= maxlen) {
            n->lblk = lblk;
            n->pblk = pblk;
            n->len += len;
            return 0;
        }
    }
    while (len) { /* longer than one extent can hold */
        uint32_t take = len < maxlen ? len : maxlen;
        xent e = {lblk, take, pblk, (uint8_t)uninit};
        int r = x_insert_at(f, ip, at++, e);
        if (r) return r;
        lblk += take;
        pblk += take;
        len -= take;
    }
    return 0;
}

static void x_tail(ext* f, inode* ip, uint8_t* b, uint32_t max) {
    if (!f->csum) return;
    uint32_t off = 12 + max * 12;
    if (off + 4 <= f->bs) wr32(b + off, crc32c(inode_seed(f, ip), b, off));
}

static void x_put_leaf(uint8_t* e, const xent* x) {
    wr32(e, x->lblk);
    wr16(e + 4, x->len + (x->uninit ? 32768 : 0));
    wr16(e + 6, (uint32_t)(x->pblk >> 32) & 0xFFFF);
    wr32(e + 8, (uint32_t)x->pblk);
}
static void x_put_index(uint8_t* e, uint32_t lblk, uint64_t blk) {
    wr32(e, lblk);
    wr32(e + 4, (uint32_t)blk);
    wr16(e + 8, (uint32_t)(blk >> 32) & 0xFFFF);
    wr16(e + 10, 0);
}
static void x_header(uint8_t* h, uint32_t n, uint32_t max, uint32_t depth) {
    wr16(h, EXT_MAGIC);
    wr16(h + 2, n);
    wr16(h + 4, max);
    wr16(h + 6, depth);
    wr32(h + 8, 0);
}

/* Write the extent list back as a tree of minimal depth, reusing the old tree blocks. */
static int x_store(ext* f, inode* ip) {
    if (!ip->xdirty) return 0;
    uint32_t L = (f->bs - 12) / 12, n = ip->xn;
    uint32_t need = 0, k = n, depth = 0;
    while (k > 4) {
        k = (k + L - 1) / L;
        need += k;
        depth++;
    }
    int r = 0;
    uint64_t* blks = 0;
    if (need) {
        blks = (uint64_t*)f->d->alloc(need * sizeof *blks);
        if (!blks) return -MOS_ENOMEM;
    }
    uint64_t goal = n ? ip->xa[0].pblk : 0;
    for (uint32_t i = 0; i < need; i++) {
        if (i < ip->tbn) {
            blks[i] = ip->tb[i];
            continue;
        }
        uint32_t got;
        if ((r = alloc_blocks(f, goal, 1, &blks[i], &got))) {
            for (uint32_t j = ip->tbn; j < i; j++) free_run(f, blks[j], 1);
            f->d->free(blks);
            return r;
        }
        i_blocks_add(f, ip, 1);
    }
    for (uint32_t i = need; i < ip->tbn; i++) {
        free_run(f, ip->tb[i], 1);
        i_blocks_add(f, ip, -1);
    }
    /* rebuild ip->tb as the new list */
    ip->tbn = 0;
    for (uint32_t i = 0; i < need; i++)
        if ((r = tb_push(f, ip, blks[i]))) break;
    uint8_t* b = need ? (uint8_t*)f->d->alloc(f->bs) : 0;
    uint32_t* firsts = need ? (uint32_t*)f->d->alloc(((n + L - 1) / L + 1) * sizeof(uint32_t)) : 0;
    uint64_t* nodes = need ? (uint64_t*)f->d->alloc(((n + L - 1) / L + 1) * sizeof(uint64_t)) : 0;
    if (need && (!b || !firsts || !nodes)) r = -MOS_ENOMEM;
    uint32_t bi = 0, items = n;
    for (uint32_t level = 0; !r && level < depth; level++) {
        uint32_t cnt = (items + L - 1) / L;
        for (uint32_t j = 0; j < cnt; j++) {
            uint32_t from = j * L, m = items - from < L ? items - from : L;
            memset(b, 0, f->bs);
            x_header(b, m, L, level);
            for (uint32_t q = 0; q < m; q++) {
                if (level == 0) x_put_leaf(b + 12 + q * 12, &ip->xa[from + q]);
                else x_put_index(b + 12 + q * 12, firsts[from + q], nodes[from + q]);
            }
            x_tail(f, ip, b, L);
            uint64_t blk = blks[bi++];
            if ((r = fsx_cwrite(f->c, blk * f->bs, b, f->bs))) break;
            firsts[j] = level == 0 ? ip->xa[from].lblk : firsts[from];
            nodes[j] = blk;
        }
        items = cnt;
    }
    if (!r) {
        uint8_t* root = ip->r + 40;
        memset(root, 0, 60);
        x_header(root, items, 4, depth);
        for (uint32_t q = 0; q < items; q++) {
            if (depth == 0) x_put_leaf(root + 12 + q * 12, &ip->xa[q]);
            else x_put_index(root + 12 + q * 12, firsts[q], nodes[q]);
        }
        ip->dirty = 1;
        ip->xdirty = 0;
    }
    if (b) f->d->free(b);
    if (firsts) f->d->free(firsts);
    if (nodes) f->d->free(nodes);
    if (blks) f->d->free(blks);
    return r;
}

/* ---------------------------------------------------------------- indirect maps */
static int ind_path(ext* f, uint32_t lblk, int* slot, int* levels, uint32_t idx[3]) {
    uint64_t per = f->per, l = lblk;
    if (l < 12) {
        *slot = (int)l;
        *levels = 0;
        return 0;
    }
    l -= 12;
    if (l < per) {
        *slot = 12;
        *levels = 1;
        idx[0] = (uint32_t)l;
        return 0;
    }
    l -= per;
    if (l < per * per) {
        *slot = 13;
        *levels = 2;
        idx[0] = (uint32_t)(l / per);
        idx[1] = (uint32_t)(l % per);
        return 0;
    }
    l -= per * per;
    if (l < per * per * per) {
        *slot = 14;
        *levels = 3;
        idx[0] = (uint32_t)(l / (per * per));
        idx[1] = (uint32_t)(l / per % per);
        idx[2] = (uint32_t)(l % per);
        return 0;
    }
    return -MOS_EFBIG;
}

static int ind_lookup(ext* f, inode* ip, uint32_t lblk, uint64_t* pblk) {
    int slot, levels;
    uint32_t idx[3];
    int r = ind_path(f, lblk, &slot, &levels, idx);
    if (r) return r;
    uint32_t blk = rd32(ip->r + 40 + 4 * slot);
    for (int l = 0; l < levels && blk; l++) {
        uint8_t e[4];
        if (blk >= f->nblocks) return -MOS_EIO;
        if ((r = fsx_cread(f->c, (uint64_t)blk * f->bs + 4ull * idx[l], e, 4))) return r;
        blk = rd32(e);
    }
    if (blk >= f->nblocks) return -MOS_EIO;
    *pblk = blk;
    return 0;
}

static int ind_set(ext* f, inode* ip, uint32_t lblk, uint64_t pblk) {
    int slot, levels;
    uint32_t idx[3];
    int r = ind_path(f, lblk, &slot, &levels, idx);
    if (r) return r;
    if (pblk > 0xFFFFFFFFu) return -MOS_EFBIG;
    uint8_t* where = ip->r + 40 + 4 * slot;
    uint64_t at = 0; /* byte address of the pointer to fill, 0: in the inode */
    for (int l = 0; l <= levels; l++) {
        uint32_t cur;
        uint8_t e[4];
        if (at) {
            if ((r = fsx_cread(f->c, at, e, 4))) return r;
            cur = rd32(e);
        } else {
            cur = rd32(where);
        }
        if (l == levels) {
            wr32(e, (uint32_t)pblk);
            if (at) return fsx_cwrite(f->c, at, e, 4);
            wr32(where, (uint32_t)pblk);
            ip->dirty = 1;
            return 0;
        }
        if (!cur) { /* a new indirect block */
            uint64_t nb;
            uint32_t got;
            if ((r = alloc_blocks(f, pblk, 1, &nb, &got))) return r;
            if ((r = fsx_czero(f->c, nb * f->bs, f->bs))) return r;
            i_blocks_add(f, ip, 1);
            cur = (uint32_t)nb;
            wr32(e, cur);
            if (at) {
                if ((r = fsx_cwrite(f->c, at, e, 4))) return r;
            } else {
                wr32(where, cur);
                ip->dirty = 1;
            }
        }
        at = (uint64_t)cur * f->bs + 4ull * idx[l];
    }
    return 0;
}

/* Free everything at logical blocks >= keep below blk (level 0 = data block).
 * *gone = 1 when blk itself was freed. */
static int ind_trunc(ext* f, inode* ip, uint32_t blk, int level, uint64_t base, uint64_t keep, fbatch* fb, int* gone) {
    *gone = 0;
    if (!blk) return 0;
    if (level == 0) {
        if (base >= keep) {
            i_blocks_add(f, ip, -1);
            *gone = 1;
            return fb_add(f, fb, blk, 1);
        }
        return 0;
    }
    uint64_t span = 1;
    for (int l = 1; l < level; l++) span *= f->per;
    if (base + span * f->per <= keep) return 0;
    uint8_t* b = (uint8_t*)f->d->alloc(f->bs);
    if (!b) return -MOS_ENOMEM;
    int r = fsx_cread(f->c, (uint64_t)blk * f->bs, b, f->bs);
    int left = 0, changed = 0;
    for (uint32_t i = 0; !r && i < f->per; i++) {
        uint32_t e = rd32(b + 4 * i);
        if (!e) continue;
        uint64_t cb = base + i * span;
        if (cb + span <= keep) {
            left = 1;
            continue;
        }
        int g;
        r = ind_trunc(f, ip, e, level - 1, cb, keep, fb, &g);
        if (g) wr32(b + 4 * i, 0), changed = 1;
        else left = 1;
    }
    if (!r) {
        if (!left) {
            i_blocks_add(f, ip, -1);
            *gone = 1;
            r = fb_add(f, fb, blk, 1);
        } else if (changed) {
            r = fsx_cwrite(f->c, (uint64_t)blk * f->bs, b, f->bs);
        }
    }
    f->d->free(b);
    return r;
}

/* ---------------------------------------------------------------- block mapping */
/* *pblk = 0 for a hole; *run = blocks from lblk with the same state (>= 1) */
static int bmap(ext* f, inode* ip, uint32_t lblk, uint64_t* pblk, uint32_t* run, int* uninit) {
    *uninit = 0;
    if (i_flags(ip) & IF_EXTENTS) {
        int r = x_load(f, ip);
        if (r) return r;
        uint32_t i = x_find(ip, lblk);
        if (i < ip->xn && ip->xa[i].lblk <= lblk) {
            xent* e = &ip->xa[i];
            *pblk = e->pblk + (lblk - e->lblk);
            *run = e->len - (lblk - e->lblk);
            *uninit = e->uninit;
        } else {
            *pblk = 0;
            *run = i < ip->xn ? ip->xa[i].lblk - lblk : 0xFFFFFFFFu - lblk;
            if (!*run) *run = 1;
        }
        return 0;
    }
    int r = ind_lookup(f, ip, lblk, pblk);
    if (r) return r;
    *run = 1;
    while (*run < 256 && lblk + *run > lblk) {
        uint64_t nx;
        if (ind_lookup(f, ip, lblk + *run, &nx)) break;
        if (*pblk ? nx != *pblk + *run : nx != 0) break;
        (*run)++;
    }
    return 0;
}

static int data_io(ext* f, uint64_t byte, uint8_t* buf, size_t n, int wr) {
    while (n) {
        uint32_t off = (uint32_t)(byte % f->bs);
        int r;
        if (off == 0 && n >= f->bs) {
            uint32_t units = (uint32_t)(n / f->bs);
            r = wr ? fsx_cwrite_units(f->c, byte / f->bs, units, buf) : fsx_cread_units(f->c, byte / f->bs, units, buf);
            if (r) return r;
            byte += (uint64_t)units * f->bs;
            buf += (size_t)units * f->bs;
            n -= (size_t)units * f->bs;
            continue;
        }
        size_t take = f->bs - off < n ? f->bs - off : n;
        r = wr ? fsx_cwrite(f->c, byte, buf, take) : fsx_cread(f->c, byte, buf, take);
        if (r) return r;
        byte += take;
        buf += take;
        n -= take;
    }
    return 0;
}

static int64_t ino_read(ext* f, inode* ip, uint64_t off, uint8_t* buf, size_t n) {
    uint64_t size = i_size(ip);
    if (off >= size) return 0;
    if (n > size - off) n = (size_t)(size - off);
    int fast_link = (i_mode(ip) & FSX_IFMT) == FSX_IFLNK && !(i_flags(ip) & IF_EXTENTS) && size < 60 &&
                    i_blocks512(f, ip) == (i_acl(ip) ? f->bs / 512 : 0);
    if ((i_flags(ip) & IF_INLINE) || fast_link) {
        if (size > 60) return -MOS_EIO; /* the rest lives in an extended attribute */
        memcpy(buf, ip->r + 40 + off, n);
        return (int64_t)n;
    }
    size_t done = 0;
    while (done < n) {
        uint64_t pos = off + done;
        uint32_t lblk = (uint32_t)(pos / f->bs), in = (uint32_t)(pos % f->bs);
        uint64_t p;
        uint32_t run;
        int un;
        int r = bmap(f, ip, lblk, &p, &run, &un);
        if (r) return r;
        uint64_t avail = (uint64_t)run * f->bs - in;
        size_t take = avail < n - done ? (size_t)avail : n - done;
        if (!p || un) memset(buf + done, 0, take);
        else if ((r = data_io(f, p * f->bs + in, buf + done, take, 0))) return r;
        done += take;
    }
    return (int64_t)n;
}

static uint64_t goal_for(ext* f, inode* ip, uint32_t lblk) {
    if ((i_flags(ip) & IF_EXTENTS) && ip->xload) {
        uint32_t i = x_find(ip, lblk);
        if (i > 0) {
            xent* e = &ip->xa[i - 1];
            return e->pblk + (lblk - e->lblk);
        }
        if (i < ip->xn) return ip->xa[i].pblk > lblk ? ip->xa[i].pblk - (ip->xa[i].lblk - lblk) : 0;
    } else if (lblk > 0) {
        uint64_t p;
        if (!ind_lookup(f, ip, lblk - 1, &p) && p) return p + 1;
    }
    uint32_t g = (ip->ino - 1) / f->ipg;
    return group_first(f, g);
}

static int64_t ino_write(ext* f, inode* ip, uint64_t off, const uint8_t* buf, size_t n) {
    int ext = (i_flags(ip) & IF_EXTENTS) != 0;
    uint64_t maxsz = ext ? (uint64_t)0xFFFFFFFFu * f->bs
                         : (12 + (uint64_t)f->per + (uint64_t)f->per * f->per + (uint64_t)f->per * f->per * f->per) * f->bs;
    if (off >= maxsz) return -MOS_EFBIG;
    if (n > maxsz - off) n = (size_t)(maxsz - off);
    if (i_flags(ip) & IF_INLINE) return -MOS_EROFS;
    int r = ext ? x_load(f, ip) : 0;
    if (r) return r;
    size_t done = 0;
    uint64_t end = off + n;
    while (done < n) {
        uint64_t pos = off + done;
        uint32_t lblk = (uint32_t)(pos / f->bs), in = (uint32_t)(pos % f->bs);
        uint32_t left_blocks = (uint32_t)((end - (uint64_t)lblk * f->bs + f->bs - 1) / f->bs);
        uint64_t p;
        uint32_t run;
        int un;
        if ((r = bmap(f, ip, lblk, &p, &run, &un))) break;
        uint32_t cnt = run < left_blocks ? run : left_blocks;
        if (p && !un) {
            uint64_t avail = (uint64_t)cnt * f->bs - in;
            size_t take = avail < n - done ? (size_t)avail : n - done;
            if ((r = data_io(f, p * f->bs + in, (uint8_t*)buf + done, take, 1))) break;
            done += take;
            continue;
        }
        uint64_t start;
        uint32_t got;
        if (p) { /* unwritten extent: becomes written */
            start = p;
            got = cnt;
            if ((r = x_punch(f, ip, lblk, (uint64_t)lblk + got, 0))) break;
            if ((r = x_map(f, ip, lblk, start, got, 0))) break;
        } else {
            if (!ext) { /* holes in an indirect map: count them */
                cnt = 1;
                while (cnt < left_blocks && cnt < 1024) {
                    uint64_t q;
                    if (ind_lookup(f, ip, lblk + cnt, &q) || q) break;
                    cnt++;
                }
            }
            if ((r = alloc_blocks(f, goal_for(f, ip, lblk), cnt, &start, &got))) break;
            i_blocks_add(f, ip, got);
            if (ext) r = x_map(f, ip, lblk, start, got, 0);
            else
                for (uint32_t k = 0; k < got && !r; k++) r = ind_set(f, ip, lblk + k, start + k);
            if (r) {
                free_run(f, start, got);
                i_blocks_add(f, ip, -(int64_t)got);
                break;
            }
        }
        uint64_t avail = (uint64_t)got * f->bs - in;
        size_t take = avail < n - done ? (size_t)avail : n - done;
        if (in && (r = fsx_czero(f->c, start * f->bs, in))) break;
        if ((r = data_io(f, start * f->bs + in, (uint8_t*)buf + done, take, 1))) break;
        uint64_t tail = avail - take;
        if (tail && (r = fsx_czero(f->c, start * f->bs + in + take, tail))) break;
        done += take;
    }
    int r2 = ext ? x_store(f, ip) : 0;
    if (done) {
        if (off + done > i_size(ip)) {
            i_set_size(ip, off + done);
            if (off + done > 0x7FFFFFFFu && !(f->rocompat & RO_LARGE_FILE)) {
                f->rocompat |= RO_LARGE_FILE;
                wr32(f->sb + 100, f->rocompat);
            }
        }
        uint64_t now = fsx_now(f->d);
        set_time(f, ip, T_MTIME, now);
        set_time(f, ip, T_CTIME, now);
        return (int64_t)done;
    }
    return r ? r : r2;
}

static int ino_truncate(ext* f, inode* ip, uint64_t len) {
    uint64_t size = i_size(ip);
    int r = 0;
    if (i_flags(ip) & IF_INLINE) return len == size ? 0 : -MOS_EROFS;
    if (len < size) {
        uint64_t keep = (len + f->bs - 1) / f->bs;
        fbatch fb = {0, 0};
        if (i_flags(ip) & IF_EXTENTS) {
            if ((r = x_load(f, ip))) return r;
            if ((r = x_punch(f, ip, keep, 1ull << 32, &fb))) return r;
            if ((r = x_store(f, ip))) return r;
        } else {
            for (uint32_t i = 0; i < 12; i++) {
                uint32_t b = rd32(ip->r + 40 + 4 * i);
                if (b && i >= keep) {
                    if ((r = fb_add(f, &fb, b, 1))) return r;
                    i_blocks_add(f, ip, -1);
                    wr32(ip->r + 40 + 4 * i, 0);
                }
            }
            uint64_t base = 12;
            for (int lv = 1; lv <= 3; lv++) {
                uint32_t b = rd32(ip->r + 40 + 4 * (11 + lv));
                int gone;
                if ((r = ind_trunc(f, ip, b, lv, base, keep, &fb, &gone))) return r;
                if (gone) wr32(ip->r + 40 + 4 * (11 + lv), 0);
                uint64_t span = 1;
                for (int k = 0; k < lv; k++) span *= f->per;
                base += span;
            }
            ip->dirty = 1;
        }
        if ((r = fb_flush(f, &fb))) return r;
        if (len % f->bs) { /* zero the rest of the last block */
            uint64_t p;
            uint32_t run;
            int un;
            if (!bmap(f, ip, (uint32_t)(len / f->bs), &p, &run, &un) && p && !un)
                fsx_czero(f->c, p * f->bs + len % f->bs, f->bs - len % f->bs);
        }
    }
    i_set_size(ip, len);
    uint64_t now = fsx_now(f->d);
    set_time(f, ip, T_MTIME, now);
    set_time(f, ip, T_CTIME, now);
    return 0;
}

/* ---------------------------------------------------------------- directories */
static uint32_t rec_size(uint32_t nl) { return (8 + nl + 3) & ~3u; }
static uint32_t rl_get(ext* f, const uint8_t* e) {
    uint32_t v = rd16(e + 4);
    if (f->bs >= 65536 && (v == 65535 || v == 0)) return 65536;
    return v;
}
static void rl_set(ext* f, uint8_t* e, uint32_t v) { wr16(e + 4, v >= 65536 && f->bs >= 65536 ? 65535 : v); }

static int has_tail(ext* f, const uint8_t* b) {
    const uint8_t* t = b + f->bs - 12;
    return rd32(t) == 0 && rd16(t + 4) == 12 && t[6] == 0 && t[7] == 0xDE;
}
static void dirblk_csum(ext* f, inode* dir, uint8_t* b) {
    if (f->csum && has_tail(f, b)) wr32(b + f->bs - 4, crc32c(inode_seed(f, dir), b, f->bs - 12));
}
static void dx_csum(ext* f, inode* dir, uint8_t* b, uint32_t coff) {
    if (!f->csum) return;
    uint32_t limit = rd16(b + coff), count = rd16(b + coff + 2);
    uint32_t t = coff + limit * 8;
    if (t + 8 > f->bs || count > limit) return;
    uint32_t c = crc32c(inode_seed(f, dir), b, coff + count * 8);
    c = crc32c(c, b + t, 4);
    static const uint8_t zero4[4];
    c = crc32c(c, zero4, 4); /* the checksum field itself counts as zero */
    wr32(b + t + 4, c);
}
static uint8_t ft_of(uint32_t mode) {
    switch (mode & FSX_IFMT) {
    case FSX_IFREG: return 1;
    case FSX_IFDIR: return 2;
    case 0020000: return 3;
    case 0060000: return 4;
    case 0010000: return 5;
    case 0140000: return 6;
    case FSX_IFLNK: return 7;
    }
    return 0;
}

static int dir_read_block(ext* f, inode* dir, uint32_t lblk, uint8_t* b) {
    uint64_t p;
    uint32_t run;
    int un;
    int r = bmap(f, dir, lblk, &p, &run, &un);
    if (r) return r;
    if (!p || un) {
        memset(b, 0, f->bs);
        rl_set(f, b, f->bs); /* a hole reads as an empty block */
        return 1;
    }
    return fsx_cread(f->c, p * f->bs, b, f->bs);
}
static int dir_write_block(ext* f, inode* dir, uint32_t lblk, uint8_t* b) {
    uint64_t p;
    uint32_t run;
    int un;
    int r = bmap(f, dir, lblk, &p, &run, &un);
    if (r) return r;
    if (!p) return -MOS_EIO;
    return fsx_cwrite(f->c, p * f->bs, b, f->bs);
}

/* walk the entries of one block: returns the next offset or 0 at the end / on damage */
static int dent_ok(ext* f, const uint8_t* b, uint32_t off) {
    if (off + 8 > f->bs) return 0;
    uint32_t rl = rl_get(f, b + off);
    return rl >= 8 && !(rl & 3) && off + rl <= f->bs && b[off + 6] + 8u <= rl;
}

typedef struct dloc {
    uint32_t lblk, off, prev; /* prev = 0xFFFFFFFF: first entry of the block */
    uint32_t ino;
    uint8_t ft;
} dloc;

/* ---- htree */
static void str2hashbuf(const char* msg, int len, uint32_t* buf, int num, int unsig) {
    uint32_t pad = (uint32_t)len | ((uint32_t)len << 8), val;
    pad |= pad << 16;
    val = pad;
    if (len > num * 4) len = num * 4;
    for (int i = 0; i < len; i++) {
        int c = unsig ? (int)(unsigned char)msg[i] : (int)(signed char)msg[i];
        val = (uint32_t)c + (val << 8);
        if ((i % 4) == 3) {
            *buf++ = val;
            val = pad;
            num--;
        }
    }
    if (--num >= 0) *buf++ = val;
    while (--num >= 0) *buf++ = pad;
}

static uint32_t rol32(uint32_t x, int s) { return (x << s) | (x >> (32 - s)); }
#define HF(x, y, z) ((z) ^ ((x) & ((y) ^ (z))))
#define HG(x, y, z) (((x) & (y)) + (((x) ^ (y)) & (z)))
#define HH(x, y, z) ((x) ^ (y) ^ (z))
#define HROUND(f, a, b, c, d, x, s) (a += f(b, c, d) + (x), a = rol32(a, s))
static void half_md4(uint32_t* buf, const uint32_t* in) {
    uint32_t a = buf[0], b = buf[1], c = buf[2], d = buf[3];
    const uint32_t K2 = 0x5A827999u, K3 = 0x6ED9EBA1u;
    HROUND(HF, a, b, c, d, in[0], 3);
    HROUND(HF, d, a, b, c, in[1], 7);
    HROUND(HF, c, d, a, b, in[2], 11);
    HROUND(HF, b, c, d, a, in[3], 19);
    HROUND(HF, a, b, c, d, in[4], 3);
    HROUND(HF, d, a, b, c, in[5], 7);
    HROUND(HF, c, d, a, b, in[6], 11);
    HROUND(HF, b, c, d, a, in[7], 19);
    HROUND(HG, a, b, c, d, in[1] + K2, 3);
    HROUND(HG, d, a, b, c, in[3] + K2, 5);
    HROUND(HG, c, d, a, b, in[5] + K2, 9);
    HROUND(HG, b, c, d, a, in[7] + K2, 13);
    HROUND(HG, a, b, c, d, in[0] + K2, 3);
    HROUND(HG, d, a, b, c, in[2] + K2, 5);
    HROUND(HG, c, d, a, b, in[4] + K2, 9);
    HROUND(HG, b, c, d, a, in[6] + K2, 13);
    HROUND(HH, a, b, c, d, in[3] + K3, 3);
    HROUND(HH, d, a, b, c, in[7] + K3, 9);
    HROUND(HH, c, d, a, b, in[2] + K3, 11);
    HROUND(HH, b, c, d, a, in[6] + K3, 15);
    HROUND(HH, a, b, c, d, in[1] + K3, 3);
    HROUND(HH, d, a, b, c, in[5] + K3, 9);
    HROUND(HH, c, d, a, b, in[0] + K3, 11);
    HROUND(HH, b, c, d, a, in[4] + K3, 15);
    buf[0] += a;
    buf[1] += b;
    buf[2] += c;
    buf[3] += d;
}

static void tea(uint32_t* buf, const uint32_t* in) {
    uint32_t sum = 0, b0 = buf[0], b1 = buf[1];
    uint32_t a = in[0], b = in[1], c = in[2], d = in[3];
    for (int n = 0; n < 16; n++) {
        sum += 0x9E3779B9u;
        b0 += ((b1 << 4) + a) ^ (b1 + sum) ^ ((b1 >> 5) + b);
        b1 += ((b0 << 4) + c) ^ (b0 + sum) ^ ((b0 >> 5) + d);
    }
    buf[0] += b0;
    buf[1] += b1;
}

static uint32_t legacy_hash(const char* name, int len, int unsig) {
    uint32_t hash, h0 = 0x12a3fe2d, h1 = 0x37abe8f9;
    for (int i = 0; i < len; i++) {
        int c = unsig ? (int)(unsigned char)name[i] : (int)(signed char)name[i];
        hash = h1 + (h0 ^ (uint32_t)(c * 7152373));
        if (hash & 0x80000000u) hash -= 0x7fffffff;
        h1 = h0;
        h0 = hash;
    }
    return h0 << 1;
}

static int dx_hash(ext* f, int ver, const char* name, int len, uint32_t* out) {
    uint32_t buf[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476}, in[8], hash;
    int seeded = 0;
    for (int i = 0; i < 4; i++) seeded |= rd32(f->sb + 236 + 4 * i) != 0;
    if (seeded)
        for (int i = 0; i < 4; i++) buf[i] = rd32(f->sb + 236 + 4 * i);
    if (ver <= 2 && f->hash_unsigned) ver += 3;
    switch (ver) {
    case 0:
    case 3: hash = legacy_hash(name, len, ver == 3); break;
    case 1:
    case 4:
        for (const char* p = name; len > 0; len -= 32, p += 32) {
            str2hashbuf(p, len, in, 8, ver == 4);
            half_md4(buf, in);
        }
        hash = buf[1];
        break;
    case 2:
    case 5:
        for (const char* p = name; len > 0; len -= 16, p += 16) {
            str2hashbuf(p, len, in, 4, ver == 5);
            tea(buf, in);
        }
        hash = buf[0];
        break;
    default: return -MOS_EIO;
    }
    hash &= ~1u;
    if (hash == 0xFFFFFFFEu) hash = 0xFFFFFFFCu;
    *out = hash;
    return 0;
}

typedef struct dxframe {
    uint32_t lblk, coff, idx;
} dxframe;

/* Descend the index to the leaf for hash. fr[0..*nf) receives the index blocks. */
static int dx_path(ext* f, inode* dir, const char* name, int len, uint32_t* hash, dxframe* fr, int* nf, uint32_t* leaf,
                   uint8_t* b) {
    int r = dir_read_block(f, dir, 0, b);
    if (r) return r < 0 ? r : -MOS_EIO;
    uint8_t* info = b + 24;
    uint32_t levels = info[6];
    uint32_t maxlv = (f->incompat & INCOMPAT_LARGEDIR) ? 3 : 2;
    if (rd32(info) != 0 || info[5] != 8 || levels >= maxlv || (info[7] & 1)) return -MOS_EIO;
    if ((r = dx_hash(f, info[4], name, len, hash))) return r;
    uint32_t lblk = 0, coff = 32;
    for (uint32_t lv = 0; lv <= levels; lv++) {
        if (lv) {
            if ((r = dir_read_block(f, dir, lblk, b))) return r < 0 ? r : -MOS_EIO;
            if (rd32(b) != 0 || rl_get(f, b) != f->bs) return -MOS_EIO;
            coff = 8;
        }
        uint32_t limit = rd16(b + coff), count = rd16(b + coff + 2);
        if (!count || count > limit || coff + limit * 8 > f->bs) return -MOS_EIO;
        uint32_t i = 0;
        while (i + 1 < count && rd32(b + coff + (i + 1) * 8) <= *hash) i++;
        fr[lv].lblk = lblk;
        fr[lv].coff = coff;
        fr[lv].idx = i;
        lblk = rd32(b + coff + i * 8 + 4) & 0x0FFFFFFF;
        if ((uint64_t)lblk * f->bs >= i_size(dir)) return -MOS_EIO;
    }
    *nf = (int)levels + 1;
    *leaf = lblk;
    return 0;
}

static int scan_block(ext* f, const uint8_t* b, const char* name, size_t len, dloc* out) {
    uint32_t off = 0, prev = 0xFFFFFFFFu;
    while (off < f->bs && dent_ok(f, b, off)) {
        const uint8_t* e = b + off;
        if (rd32(e) && e[6] == len && !memcmp(e + 8, name, len)) {
            out->off = off;
            out->prev = prev;
            out->ino = rd32(e);
            out->ft = f->filetype ? e[7] : 0;
            return 1;
        }
        prev = off;
        off += rl_get(f, e);
    }
    return 0;
}

static int dir_find(ext* f, inode* dir, const char* name, size_t len, dloc* out) {
    if ((i_mode(dir) & FSX_IFMT) != FSX_IFDIR) return -MOS_ENOTDIR;
    if (i_flags(dir) & IF_INLINE) return -MOS_EIO;
    uint8_t* b = (uint8_t*)f->d->alloc(f->bs);
    if (!b) return -MOS_ENOMEM;
    int r;
    if (i_flags(dir) & IF_INDEX) {
        uint32_t hash, leaf;
        dxframe fr[3];
        int nf;
        if (dx_path(f, dir, name, (int)len, &hash, fr, &nf, &leaf, b) == 0 && dir_read_block(f, dir, leaf, b) == 0 &&
            scan_block(f, b, name, len, out)) {
            out->lblk = leaf;
            f->d->free(b);
            return 0;
        }
        /* not in its leaf (hash collisions continue in the next): fall back to a full scan */
    }
    uint32_t nblk = (uint32_t)(i_size(dir) / f->bs);
    for (uint32_t l = 0; l < nblk; l++) {
        if ((r = dir_read_block(f, dir, l, b)) < 0) {
            f->d->free(b);
            return r;
        }
        if (scan_block(f, b, name, len, out)) {
            out->lblk = l;
            f->d->free(b);
            return 0;
        }
    }
    f->d->free(b);
    return -MOS_ENOENT;
}

/* put an entry into a block if there is room: 1 = done, 0 = full */
static int leaf_insert(ext* f, uint8_t* b, const char* name, size_t len, uint32_t ino, uint8_t ft) {
    uint32_t need = rec_size((uint32_t)len), end = f->bs - (has_tail(f, b) ? 12 : 0);
    for (uint32_t off = 0; off < end;) {
        if (!dent_ok(f, b, off)) return -MOS_EIO;
        uint8_t* e = b + off;
        uint32_t rl = rl_get(f, e), used = rd32(e) ? rec_size(e[6]) : 0;
        if (rl >= used + need && off + rl <= end) {
            uint8_t* n = e;
            uint32_t nrl = rl;
            if (used) {
                rl_set(f, e, used);
                n = e + used;
                nrl = rl - used;
            }
            wr32(n, ino);
            rl_set(f, n, nrl);
            n[6] = (uint8_t)len;
            n[7] = f->filetype ? ft : 0;
            memcpy(n + 8, name, len);
            return 1;
        }
        off += rl;
    }
    return 0;
}

static void empty_block(ext* f, uint8_t* b) {
    memset(b, 0, f->bs);
    uint32_t end = f->bs;
    if (f->csum) {
        end -= 12;
        uint8_t* t = b + end;
        wr16(t + 4, 12);
        t[7] = 0xDE;
    }
    rl_set(f, b, end);
}

/* add a block to a directory: returns its logical number */
static int dir_grow(ext* f, inode* dir, uint32_t* lblk_out, uint8_t* b) {
    uint32_t lblk = (uint32_t)(i_size(dir) / f->bs);
    uint64_t pblk;
    uint32_t got;
    int r;
    if (i_flags(dir) & IF_EXTENTS)
        if ((r = x_load(f, dir))) return r;
    if ((r = alloc_blocks(f, goal_for(f, dir, lblk), 1, &pblk, &got))) return r;
    i_blocks_add(f, dir, 1);
    if (i_flags(dir) & IF_EXTENTS) {
        r = x_map(f, dir, lblk, pblk, 1, 0);
        if (!r) r = x_store(f, dir);
    } else {
        r = ind_set(f, dir, lblk, pblk);
    }
    if (r) {
        free_run(f, pblk, 1);
        i_blocks_add(f, dir, -1);
        return r;
    }
    i_set_size(dir, (uint64_t)(lblk + 1) * f->bs);
    empty_block(f, b);
    *lblk_out = lblk;
    return 0;
}

typedef struct hent {
    uint32_t hash, off, size;
} hent;

/* Make room in the bottom index node xb (frames fr[0..*nf)) for one more entry: a full
 * root moves its entries into a new node one level down; a full level-1 node splits in
 * two and the root gets an entry for the new half. Afterwards xb and fr describe the
 * node the entry for hash belongs in. (A third level, largedir, is not grown.) */
static int dx_make_room(ext* f, inode* dir, dxframe* fr, int* nf, uint8_t* xb) {
    dxframe* bot = &fr[*nf - 1];
    uint32_t limit = rd16(xb + bot->coff), count = rd16(xb + bot->coff + 2);
    if (count < limit) return 0;
    uint32_t nlimit = (f->bs - 8 - (f->csum ? 8 : 0)) / 8;
    uint8_t* nn = (uint8_t*)f->d->alloc(f->bs * 2);
    if (!nn) return -MOS_ENOMEM;
    uint8_t* rb = nn + f->bs;
    uint32_t nl;
    int r;
    if (*nf == 1) { /* root full: add a level */
        if ((r = dir_grow(f, dir, &nl, nn))) goto out;
        memset(nn, 0, f->bs);
        rl_set(f, nn, f->bs);
        memcpy(nn + 8, xb + 32, count * 8);
        wr16(nn + 8, nlimit);
        wr16(nn + 10, count);
        dx_csum(f, dir, nn, 8);
        if ((r = dir_write_block(f, dir, nl, nn))) goto out;
        wr16(xb + 34, 1);
        wr32(xb + 36, nl);
        xb[30] = 1; /* indirect levels */
        dx_csum(f, dir, xb, 32);
        if ((r = dir_write_block(f, dir, 0, xb))) goto out;
        fr[1].lblk = nl;
        fr[1].coff = 8;
        fr[1].idx = fr[0].idx;
        fr[0].idx = 0;
        *nf = 2;
        memcpy(xb, nn, f->bs);
        r = 0;
        goto out;
    }
    if (*nf != 2) {
        r = -MOS_ENOSPC;
        goto out;
    }
    if ((r = dir_read_block(f, dir, 0, rb))) {
        r = r < 0 ? r : -MOS_EIO;
        goto out;
    }
    {
        uint32_t rlimit = rd16(rb + 32), rcount = rd16(rb + 34);
        if (rcount >= rlimit) {
            r = -MOS_ENOSPC;
            goto out;
        }
        if ((r = dir_grow(f, dir, &nl, nn))) goto out;
        uint32_t m = count / 2;
        memset(nn, 0, f->bs);
        rl_set(f, nn, f->bs);
        memcpy(nn + 8, xb + 8 + m * 8, (count - m) * 8);
        uint32_t key = rd32(xb + 8 + m * 8);
        wr16(nn + 8, limit);
        wr16(nn + 10, count - m);
        wr16(xb + 10, m);
        uint8_t* ent = rb + 32 + (fr[0].idx + 1) * 8;
        memmove(ent + 8, ent, (rcount - fr[0].idx - 1) * 8);
        wr32(ent, key);
        wr32(ent + 4, nl);
        wr16(rb + 34, rcount + 1);
        dx_csum(f, dir, xb, 8);
        dx_csum(f, dir, nn, 8);
        dx_csum(f, dir, rb, 32);
        if ((r = dir_write_block(f, dir, fr[1].lblk, xb)) || (r = dir_write_block(f, dir, nl, nn)) ||
            (r = dir_write_block(f, dir, 0, rb)))
            goto out;
        if (fr[1].idx >= m) {
            fr[1].lblk = nl;
            fr[1].idx -= m;
            fr[0].idx++;
            memcpy(xb, nn, f->bs);
        }
    }
out:
    f->d->free(nn);
    return r;
}

static int dx_add(ext* f, inode* dir, const char* name, size_t len, uint32_t ino, uint8_t ft) {
    uint8_t* nb = (uint8_t*)f->d->alloc(f->bs * 3);
    if (!nb) return -MOS_ENOMEM;
    uint8_t *lb = nb + f->bs, *xb = nb + 2 * f->bs;
    uint32_t hash, leaf;
    dxframe fr[3];
    int nf, r;
    hent* map = 0;
    if ((r = dx_path(f, dir, name, (int)len, &hash, fr, &nf, &leaf, xb))) goto out; /* xb: bottom index node */
    if ((r = dir_read_block(f, dir, leaf, lb)) < 0) goto out;
    if ((r = leaf_insert(f, lb, name, len, ino, ft)) != 0) {
        if (r == 1) {
            dirblk_csum(f, dir, lb);
            r = dir_write_block(f, dir, leaf, lb);
        }
        goto out;
    }
    /* split the leaf */
    {
        if ((r = dx_make_room(f, dir, fr, &nf, xb))) goto out;
        dxframe* bot = &fr[nf - 1];
        uint32_t limit = rd16(xb + bot->coff), count = rd16(xb + bot->coff + 2);
        if (count >= limit) {
            r = -MOS_ENOSPC;
            goto out;
        }
        uint32_t end = f->bs - (has_tail(f, lb) ? 12 : 0), n = 0, total = 0;
        map = (hent*)f->d->alloc((f->bs / 12 + 1) * sizeof *map);
        if (!map) {
            r = -MOS_ENOMEM;
            goto out;
        }
        int ver = 0;
        {
            uint8_t* root = (uint8_t*)f->d->alloc(f->bs);
            if (!root) {
                r = -MOS_ENOMEM;
                goto out;
            }
            if ((r = dir_read_block(f, dir, 0, root)) < 0) {
                f->d->free(root);
                goto out;
            }
            ver = root[28];
            f->d->free(root);
        }
        for (uint32_t off = 0; off < end;) {
            if (!dent_ok(f, lb, off)) {
                r = -MOS_EIO;
                goto out;
            }
            uint8_t* e = lb + off;
            if (rd32(e)) {
                if ((r = dx_hash(f, ver, (const char*)e + 8, e[6], &map[n].hash))) goto out;
                map[n].off = off;
                map[n].size = rec_size(e[6]);
                total += map[n].size;
                n++;
            }
            off += rl_get(f, e);
        }
        if (n < 2) {
            r = -MOS_ENOSPC;
            goto out;
        }
        for (uint32_t i = 1; i < n; i++) { /* insertion sort by hash */
            hent t = map[i];
            uint32_t j = i;
            while (j > 0 && map[j - 1].hash > t.hash) map[j] = map[j - 1], j--;
            map[j] = t;
        }
        uint32_t split = 0, acc = 0;
        while (split < n - 1 && acc + map[split].size <= total / 2) acc += map[split++].size;
        if (split == 0) split = 1;
        uint32_t hash2 = map[split].hash, cont = map[split - 1].hash == hash2;
        uint32_t nl;
        if ((r = dir_grow(f, dir, &nl, nb))) goto out;
        /* rebuild both blocks: lb keeps [0, split), nb gets [split, n) */
        uint8_t* old = (uint8_t*)f->d->alloc(f->bs);
        if (!old) {
            r = -MOS_ENOMEM;
            goto out;
        }
        memcpy(old, lb, f->bs);
        for (int side = 0; side < 2; side++) {
            uint8_t* dst = side ? nb : lb;
            empty_block(f, dst);
            uint32_t dend = f->bs - (f->csum ? 12 : 0), off = 0, last = 0;
            uint32_t a = side ? split : 0, z = side ? n : split;
            for (uint32_t i = a; i < z; i++) {
                const uint8_t* e = old + map[i].off;
                memcpy(dst + off, e, 8 + e[6]);
                rl_set(f, dst + off, map[i].size);
                last = off;
                off += map[i].size;
            }
            rl_set(f, dst + last, dend - last);
        }
        f->d->free(old);
        /* the new block's entry in the index node, after the current one */
        uint8_t* ent = xb + bot->coff + (bot->idx + 1) * 8;
        memmove(ent + 8, ent, (count - bot->idx - 1) * 8);
        wr32(ent, hash2 + cont);
        wr32(ent + 4, nl);
        wr16(xb + bot->coff + 2, count + 1);
        dx_csum(f, dir, xb, bot->coff);
        if ((r = dir_write_block(f, dir, bot->lblk, xb))) goto out;
        uint8_t* tgt = hash >= hash2 ? nb : lb;
        r = leaf_insert(f, tgt, name, len, ino, ft);
        if (r == 0) r = -MOS_ENOSPC;
        if (r < 0) goto out;
        dirblk_csum(f, dir, lb);
        dirblk_csum(f, dir, nb);
        if ((r = dir_write_block(f, dir, leaf, lb))) goto out;
        r = dir_write_block(f, dir, nl, nb);
    }
out:
    if (map) f->d->free(map);
    f->d->free(nb);
    return r < 0 ? r : 0;
}

static int dir_add(ext* f, inode* dir, const char* name, size_t len, uint32_t ino, uint8_t ft) {
    if (len == 0 || len > 255) return -MOS_ENAMETOOLONG;
    if (i_flags(dir) & IF_INDEX) {
        int r = dx_add(f, dir, name, len, ino, ft);
        if (r != -MOS_EIO) return r;
        return r; /* a damaged index is not touched */
    }
    uint8_t* b = (uint8_t*)f->d->alloc(f->bs);
    if (!b) return -MOS_ENOMEM;
    uint32_t nblk = (uint32_t)(i_size(dir) / f->bs);
    int r = 0;
    for (uint32_t l = 0; l < nblk; l++) {
        if ((r = dir_read_block(f, dir, l, b)) < 0) break;
        if (r == 1) continue; /* hole */
        if ((r = leaf_insert(f, b, name, len, ino, ft)) < 0) break;
        if (r == 1) {
            dirblk_csum(f, dir, b);
            r = dir_write_block(f, dir, l, b);
            f->d->free(b);
            return r;
        }
    }
    if (r >= 0) {
        uint32_t l;
        if (!(r = dir_grow(f, dir, &l, b))) {
            leaf_insert(f, b, name, len, ino, ft);
            dirblk_csum(f, dir, b);
            r = dir_write_block(f, dir, l, b);
        }
    }
    f->d->free(b);
    return r;
}

static int dir_del(ext* f, inode* dir, const dloc* at) {
    uint8_t* b = (uint8_t*)f->d->alloc(f->bs);
    if (!b) return -MOS_ENOMEM;
    int r = dir_read_block(f, dir, at->lblk, b);
    if (r == 0) {
        uint8_t* e = b + at->off;
        if (at->prev != 0xFFFFFFFFu) {
            uint8_t* p = b + at->prev;
            rl_set(f, p, rl_get(f, p) + rl_get(f, e));
        } else {
            wr32(e, 0);
        }
        dirblk_csum(f, dir, b);
        r = dir_write_block(f, dir, at->lblk, b);
    } else if (r > 0) {
        r = -MOS_EIO;
    }
    f->d->free(b);
    return r;
}

static int dir_is_empty(ext* f, inode* dir) {
    uint8_t* b = (uint8_t*)f->d->alloc(f->bs);
    if (!b) return -MOS_ENOMEM;
    uint32_t nblk = (uint32_t)(i_size(dir) / f->bs);
    int r = 1;
    for (uint32_t l = 0; l < nblk && r == 1; l++) {
        int q = dir_read_block(f, dir, l, b);
        if (q < 0) {
            r = q;
            break;
        }
        for (uint32_t off = 0; off < f->bs && dent_ok(f, b, off); off += rl_get(f, b + off)) {
            uint8_t* e = b + off;
            if (!rd32(e)) continue;
            if ((e[6] == 1 && e[8] == '.') || (e[6] == 2 && e[8] == '.' && e[9] == '.')) continue;
            r = 0;
            break;
        }
    }
    f->d->free(b);
    return r;
}

/* point ".." of directory d at parent */
static int set_dotdot(ext* f, inode* d, uint32_t parent) {
    uint8_t* b = (uint8_t*)f->d->alloc(f->bs);
    if (!b) return -MOS_ENOMEM;
    int r = dir_read_block(f, d, 0, b);
    if (r == 0) {
        uint32_t o = rl_get(f, b);
        if (dent_ok(f, b, 0) && dent_ok(f, b, o) && b[o + 6] == 2 && b[o + 8] == '.' && b[o + 9] == '.') {
            wr32(b + o, parent);
            if (i_flags(d) & IF_INDEX) dx_csum(f, d, b, 32);
            else dirblk_csum(f, d, b);
            r = dir_write_block(f, d, 0, b);
        } else {
            r = -MOS_EIO;
        }
    } else if (r > 0) {
        r = -MOS_EIO;
    }
    f->d->free(b);
    return r;
}

/* ---------------------------------------------------------------- freeing inodes */
static int release_xattr_block(ext* f, uint64_t blk) {
    if (!blk || blk >= f->nblocks) return 0;
    uint8_t* b = (uint8_t*)f->d->alloc(f->bs);
    if (!b) return -MOS_ENOMEM;
    int r = fsx_cread(f->c, blk * f->bs, b, f->bs);
    if (!r && rd32(b) == 0xEA020000u) {
        uint32_t refs = rd32(b + 4);
        if (refs <= 1) {
            r = free_run(f, blk, 1);
        } else {
            wr32(b + 4, refs - 1);
            if (f->csum) {
                uint8_t nb[8];
                for (int i = 0; i < 8; i++) nb[i] = (uint8_t)(blk >> (8 * i));
                wr32(b + 16, 0);
                uint32_t c = crc32c(f->seed, nb, 8);
                wr32(b + 16, crc32c(c, b, f->bs));
            }
            r = fsx_cwrite(f->c, blk * f->bs, b, f->bs);
        }
    }
    f->d->free(b);
    return r;
}

static int inode_destroy(ext* f, inode* ip) {
    int is_dir = (i_mode(ip) & FSX_IFMT) == FSX_IFDIR;
    int r = 0;
    int fast_link = (i_mode(ip) & FSX_IFMT) == FSX_IFLNK && !(i_flags(ip) & IF_EXTENTS) && i_size(ip) < 60 &&
                    i_blocks512(f, ip) == (i_acl(ip) ? f->bs / 512 : 0);
    if (!fast_link && !(i_flags(ip) & IF_INLINE)) {
        if (is_dir) i_set_size(ip, i_size(ip)); /* truncate below treats dirs like files */
        r = ino_truncate(f, ip, 0);
    }
    if (!r && i_acl(ip)) {
        r = release_xattr_block(f, i_acl(ip));
        wr32(ip->r + 104, 0);
        wr16(ip->r + 118, 0);
    }
    wr16(ip->r + 26, 0);
    wr32(ip->r + 20, (uint32_t)fsx_now(f->d));
    ip->dirty = 1;
    if (!r) r = free_inode(f, ip->ino, is_dir);
    return r;
}

/* ---------------------------------------------------------------- extended attributes
 * Only POSIX access ACLs ("system.posix_acl_access": name index 2, empty name) are read and
 * written; every other attribute, default ACLs included, is kept as it is. An attribute
 * lives in the inode after its extra fields when there is room, else in the attribute block,
 * whose entries stay sorted and which several inodes may share (it is copied before a change). */
#define XATTR_MAGIC 0xEA020000u
#define XI_ACL_ACCESS 2
#define COMPAT_EXT_ATTR 0x8
#define XA_MAX 160

static int sb_write(ext* f);

typedef struct xattr {
    uint8_t idx, nlen;
    const uint8_t* name;
    const uint8_t* val;
    uint32_t vlen, hash;
} xattr;

/* The in-inode attribute area (a 4-byte magic, then entries), or 0 when the inode has none. */
static uint8_t* xa_ibody(ext* f, inode* ip, uint32_t* cap) {
    if (f->isize <= 128) return 0;
    uint32_t extra = rd16(ip->r + 128);
    if ((extra & 3) || 128 + extra + 8 > f->isize) return 0;
    *cap = f->isize - 128 - extra - 4;
    return ip->r + 128 + extra;
}

static int xa_any(ext* f, inode* ip) {
    uint32_t cap;
    uint8_t* b = xa_ibody(f, ip, &cap);
    return i_acl(ip) || (b && rd32(b) == XATTR_MAGIC && rd32(b + 4));
}

static uint32_t xa_hash(const xattr* a) {
    uint32_t h = 0;
    for (uint32_t i = 0; i < a->nlen; i++) h = (h << 5) ^ (h >> 27) ^ a->name[i];
    for (uint32_t i = 0; i < a->vlen; i += 4) {
        uint8_t w[4] = {0, 0, 0, 0};
        for (uint32_t k = 0; k < 4 && i + k < a->vlen; k++) w[k] = a->val[i + k];
        h = (h << 16) ^ (h >> 16) ^ rd32(w);
    }
    return h;
}

/* entries from p up to end; values at vbase + offset, inside the vcap bytes from vbase */
static int xa_parse(const uint8_t* p, const uint8_t* end, const uint8_t* vbase, uint32_t vcap, xattr* out, int* n) {
    while (p + 4 <= end && rd32(p)) {
        if (p + 16 > end || *n >= XA_MAX) return -MOS_EIO;
        xattr* a = &out[(*n)++];
        a->nlen = p[0];
        a->idx = p[1];
        uint32_t off = rd16(p + 2);
        a->vlen = rd32(p + 8);
        a->hash = rd32(p + 12);
        a->name = p + 16;
        a->val = vbase + off;
        if (rd32(p + 4) || p + 16 + a->nlen > end || (a->vlen && off + (uint64_t)a->vlen > vcap)) return -MOS_EIO;
        p += (16 + a->nlen + 3) & ~3u;
    }
    return 0;
}

/* Entries from dst + eoff upwards, values down from dst + size (offsets from dst). */
static int xa_pack(uint8_t* dst, uint32_t size, uint32_t eoff, const xattr* a, int n) {
    memset(dst + eoff, 0, size - eoff);
    uint32_t e = eoff, v = size;
    for (int i = 0; i < n; i++) {
        uint32_t es = (16 + a[i].nlen + 3) & ~3u, vs = (a[i].vlen + 3) & ~3u;
        if (vs > v || e + es + 4 > v - vs) return -MOS_ENOSPC;
        v -= vs;
        uint8_t* p = dst + e;
        p[0] = a[i].nlen;
        p[1] = a[i].idx;
        wr16(p + 2, a[i].vlen ? v : 0);
        wr32(p + 4, 0);
        wr32(p + 8, a[i].vlen);
        wr32(p + 12, a[i].hash);
        memcpy(p + 16, a[i].name, a[i].nlen);
        memcpy(dst + v, a[i].val, a[i].vlen);
        e += es;
    }
    return 0;
}

static int xa_cmp(const xattr* a, const xattr* b) {
    if (a->idx != b->idx) return a->idx < b->idx ? -1 : 1;
    if (a->nlen != b->nlen) return a->nlen < b->nlen ? -1 : 1;
    return memcmp(a->name, b->name, a->nlen);
}

/* The inode's attributes: in-inode ones are a[0..*ni), the block's (read into blk) follow up to *n. */
static int xa_load(ext* f, inode* ip, uint8_t* blk, xattr* a, int* ni, int* n) {
    *ni = *n = 0;
    uint32_t cap;
    uint8_t* body = xa_ibody(f, ip, &cap);
    int r = 0;
    if (body && rd32(body) == XATTR_MAGIC) r = xa_parse(body + 4, body + 4 + cap, body + 4, cap, a, n);
    if (r) return r;
    *ni = *n;
    uint64_t b = i_acl(ip);
    if (!b) return 0;
    if (b >= f->nblocks) return -MOS_EIO;
    if ((r = fsx_cread(f->c, b * f->bs, blk, f->bs))) return r;
    if (rd32(blk) != XATTR_MAGIC || rd32(blk + 8) != 1) return -MOS_EIO;
    return xa_parse(blk + 32, blk + f->bs, blk, f->bs, a, n);
}

/* ACL values on disk: version 1, then 4-byte entries (tag, perm) with 8 bytes (an id added) for
 * the named USER and GROUP ones */
static int acl_decode(const uint8_t* v, uint32_t len, fsx_acl_entry* out, int max) {
    if (len < 4 || rd32(v) != 1) return -MOS_EIO;
    int n = 0;
    for (uint32_t o = 4; o < len; n++) {
        if (o + 4 > len) return -MOS_EIO;
        if (n >= max) return -MOS_ERANGE;
        uint16_t tag = rd16(v + o), perm = rd16(v + o + 2);
        uint32_t id = 0;
        if (tag == FSX_ACL_USER || tag == FSX_ACL_GROUP) {
            if (o + 8 > len) return -MOS_EIO;
            id = rd32(v + o + 4);
            o += 8;
        } else {
            o += 4;
        }
        out[n].tag = tag;
        out[n].perm = perm & 7;
        out[n].id = id;
    }
    return n;
}

static uint32_t acl_encode(const fsx_acl_entry* e, int n, uint8_t* v) {
    wr32(v, 1);
    uint32_t o = 4;
    for (int i = 0; i < n; i++) {
        wr16(v + o, e[i].tag);
        wr16(v + o + 2, e[i].perm);
        o += 4;
        if (e[i].tag == FSX_ACL_USER || e[i].tag == FSX_ACL_GROUP) wr32(v + o, e[i].id), o += 4;
    }
    return o;
}

typedef struct xabuf {
    uint8_t* blk;
    uint8_t* nb;
    xattr* a;
} xabuf;

static int xa_bufs(ext* f, xabuf* x) {
    x->blk = (uint8_t*)f->d->alloc(f->bs);
    x->nb = (uint8_t*)f->d->alloc(f->bs > 1024 ? f->bs : 1024);
    x->a = (xattr*)f->d->alloc(2 * XA_MAX * sizeof(xattr));
    if (x->blk && x->nb && x->a) return 0;
    if (x->blk) f->d->free(x->blk);
    if (x->nb) f->d->free(x->nb);
    if (x->a) f->d->free(x->a);
    return -MOS_ENOMEM;
}
static void xa_unbufs(ext* f, xabuf* x) {
    f->d->free(x->blk);
    f->d->free(x->nb);
    f->d->free(x->a);
}

static int acl_read(ext* f, inode* ip, fsx_acl_entry* out, int max) {
    if (!xa_any(f, ip)) return 0;
    xabuf x;
    int r = xa_bufs(f, &x), ni, n;
    if (r) return r;
    r = xa_load(f, ip, x.blk, x.a, &ni, &n);
    for (int i = 0; !r && i < n; i++)
        if (x.a[i].idx == XI_ACL_ACCESS && !x.a[i].nlen) {
            r = acl_decode(x.a[i].val, x.a[i].vlen, out, max);
            break;
        }
    xa_unbufs(f, &x);
    return r;
}

/* Writes the attribute block for the entries a[0..n) (sorted here); n = 0 drops it. */
static int xa_store_block(ext* f, inode* ip, xabuf* x, xattr* a, int n) {
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && xa_cmp(&a[j], &a[j - 1]) < 0; j--) {
            xattr t = a[j];
            a[j] = a[j - 1];
            a[j - 1] = t;
        }
    uint64_t old = i_acl(ip);
    int r;
    if (!n) {
        if (!old) return 0;
        r = release_xattr_block(f, old);
        wr32(ip->r + 104, 0);
        wr16(ip->r + 118, 0);
        i_blocks_add(f, ip, -1);
        return r;
    }
    uint8_t* b = x->nb;
    memset(b, 0, 32);
    if ((r = xa_pack(b, f->bs, 32, a, n))) return r;
    uint32_t h = 0;
    for (int i = 0; i < n; i++) {
        if (!a[i].hash) {
            h = 0;
            break;
        }
        h = (h << 16) ^ (h >> 16) ^ a[i].hash;
    }
    wr32(b, XATTR_MAGIC);
    wr32(b + 4, 1);
    wr32(b + 8, 1);
    wr32(b + 12, h);
    uint64_t at = old;
    if (old && rd32(x->blk + 4) > 1) { /* shared with other inodes: they keep the old block */
        if ((r = release_xattr_block(f, old))) return r;
        at = 0;
    }
    if (!at) {
        uint32_t got;
        uint64_t goal = f->first_data + (uint64_t)((ip->ino - 1) / f->ipg) * f->bpg;
        if ((r = alloc_blocks(f, goal, 1, &at, &got))) return r;
        if (!old) i_blocks_add(f, ip, 1);
        wr32(ip->r + 104, (uint32_t)at);
        wr16(ip->r + 118, (uint32_t)(at >> 32));
        ip->dirty = 1;
    }
    if (f->csum) {
        uint8_t nbuf[8];
        for (int i = 0; i < 8; i++) nbuf[i] = (uint8_t)(at >> (8 * i));
        wr32(b + 16, crc32c(crc32c(f->seed, nbuf, 8), b, f->bs));
    }
    return fsx_cwrite(f->c, at * f->bs, b, f->bs);
}

/* Replaces the inode's access ACL (n = 0 removes it). */
static int acl_store(ext* f, inode* ip, const fsx_acl_entry* e, int n) {
    xabuf x;
    int r = xa_bufs(f, &x), ni, nall;
    if (r) return r;
    uint8_t val[4 + 8 * FSX_ACL_MAX];
    xattr* il = x.a;          /* in the inode */
    xattr* bl = x.a + XA_MAX; /* in the block */
    int nil = 0, nbl = 0, was_block = 0, to_block = 0;
    uint32_t cap;
    uint8_t* body = xa_ibody(f, ip, &cap);
    xattr na = {XI_ACL_ACCESS, 0, val, val, 0, 0};
    if ((r = xa_load(f, ip, x.blk, x.a, &ni, &nall))) goto out;
    for (int i = 0; i < nall; i++) { /* split, leaving out the old ACL */
        if (x.a[i].idx == XI_ACL_ACCESS && !x.a[i].nlen) was_block |= i >= ni;
        else if (i < ni) il[nil++] = x.a[i];
        else bl[nbl++] = x.a[i];
    }
    if (n) {
        na.vlen = acl_encode(e, n, val);
        na.hash = xa_hash(&na);
        to_block = 1;
    }
    if (body) {
        if (n && nil < XA_MAX) {
            il[nil] = na;
            if (!xa_pack(x.nb, cap, 0, il, nil + 1)) nil++, to_block = 0;
        }
        if (to_block || !n) r = xa_pack(x.nb, cap, 0, il, nil);
        if (r) goto out;
        if (nil) {
            wr32(body, XATTR_MAGIC);
            memcpy(body + 4, x.nb, cap);
        } else {
            memset(body, 0, cap + 4);
        }
        ip->dirty = 1;
    }
    if (to_block) {
        if (nbl >= XA_MAX) {
            r = -MOS_ENOSPC;
            goto out;
        }
        bl[nbl++] = na;
    }
    if (to_block || was_block) r = xa_store_block(f, ip, &x, bl, nbl);
    if (!r && n && !(f->compat & COMPAT_EXT_ATTR)) {
        f->compat |= COMPAT_EXT_ATTR;
        wr32(f->sb + 92, f->compat);
        r = sb_write(f);
    }
out:
    xa_unbufs(f, &x);
    return r;
}

/* chmod: the ACL's owner, mask (or owning group without one) and other entries follow the mode */
static int acl_follow_mode(ext* f, inode* ip) {
    fsx_acl_entry e[FSX_ACL_MAX];
    int n = acl_read(f, ip, e, FSX_ACL_MAX);
    if (n <= 0) return n;
    uint32_t m = i_mode(ip);
    int mask = 0;
    for (int i = 0; i < n; i++) mask |= e[i].tag == FSX_ACL_MASK;
    for (int i = 0; i < n; i++) {
        if (e[i].tag == FSX_ACL_USER_OBJ) e[i].perm = (m >> 6) & 7;
        if (e[i].tag == (mask ? FSX_ACL_MASK : FSX_ACL_GROUP_OBJ)) e[i].perm = (m >> 3) & 7;
        if (e[i].tag == FSX_ACL_OTHER) e[i].perm = m & 7;
    }
    return acl_store(f, ip, e, n);
}

static int orphan_add(ext* f, uint32_t ino) {
    if (f->norph == f->corph) {
        uint32_t nc = f->corph ? f->corph * 2 : 8;
        uint32_t* n = (uint32_t*)f->d->alloc(nc * sizeof *n);
        if (!n) return -MOS_ENOMEM;
        if (f->orph) {
            memcpy(n, f->orph, f->norph * sizeof *n);
            f->d->free(f->orph);
        }
        f->orph = n;
        f->corph = nc;
    }
    f->orph[f->norph++] = ino;
    return 0;
}

/* one link fewer; frees the inode when none are left and nobody has it open */
static int drop_link(ext* f, inode* ip) {
    int is_dir = (i_mode(ip) & FSX_IFMT) == FSX_IFDIR;
    uint32_t l = i_links(ip);
    if (is_dir) l = 0;
    else if (l) l--;
    wr16(ip->r + 26, l);
    set_time(f, ip, T_CTIME, fsx_now(f->d));
    if (l) return 0;
    if (f->d->in_use && f->d->in_use(f->d->ctx, ip->ino)) return orphan_add(f, ip->ino);
    return inode_destroy(f, ip);
}

/* ---------------------------------------------------------------- fsx_ops */
static int ext_probe(fsx_dev* d) {
    uint8_t b[512];
    if (d->sectors < 8 || d->read(d->ctx, 2, 1, b)) return 0;
    return rd16(b + 56) == 0xEF53;
}

static int sb_write(ext* f) {
    uint8_t* s = f->sb;
    wr32(s + 12, (uint32_t)f->free_blocks);
    if (f->incompat & INCOMPAT_64BIT) wr32(s + 344, (uint32_t)(f->free_blocks >> 32));
    wr32(s + 16, (uint32_t)f->free_inodes);
    wr32(s + 48, (uint32_t)fsx_now(f->d));
    if (f->csum) wr32(s + 1020, crc32c(0xFFFFFFFFu, s, 1020));
    return fsx_cwrite(f->c, 1024, s, 1024);
}

static int ext_mount(fsx_dev* d, int flags, void** out, uint64_t* root) {
    crc_setup();
    ext* f = (ext*)d->alloc(sizeof *f);
    if (!f) return -MOS_ENOMEM;
    memset(f, 0, sizeof *f);
    f->d = d;
    int r = d->read(d->ctx, 2, 2, f->sb);
    uint8_t* s = f->sb;
    if (r || rd16(s + 56) != 0xEF53) {
        d->free(f);
        return r ? r : -MOS_EINVAL;
    }
    uint32_t log = rd32(s + 24);
    f->rocompat = rd32(s + 100);
    f->incompat = rd32(s + 96);
    f->compat = rd32(s + 92);
    if (log > 6 || (f->incompat & ~(uint32_t)INCOMPAT_KNOWN)) {
        d->free(f);
        return -MOS_EINVAL;
    }
    f->bs = 1024u << log;
    f->per = f->bs / 4;
    f->nblocks = rd32(s + 4) | ((f->incompat & INCOMPAT_64BIT) ? (uint64_t)rd32(s + 336) << 32 : 0);
    f->first_data = rd32(s + 20);
    f->bpg = rd32(s + 32);
    f->ipg = rd32(s + 40);
    f->ninodes = rd32(s + 0);
    int rev = rd32(s + 76) >= 1;
    f->isize = rev ? rd16(s + 88) : 128;
    f->first_ino = rev ? rd32(s + 84) : 11;
    f->desc_size = (f->incompat & INCOMPAT_64BIT) ? rd16(s + 254) : 32;
    if (f->desc_size < 32) f->desc_size = 32;
    if (!f->bpg || !f->ipg || f->bpg > f->bs * 8 || f->ipg > f->bs * 8 || f->isize < 128 || f->isize > 1024 ||
        f->isize > f->bs || (f->isize & (f->isize - 1)) || f->desc_size > 1024 || (f->desc_size & (f->desc_size - 1)) ||
        f->nblocks <= f->first_data || f->nblocks * (f->bs / 512) > d->sectors + f->bs / 512 ||
        (rd32(s + 28) != log && (f->rocompat & 0x200) == 0)) {
        d->free(f);
        return -MOS_EINVAL;
    }
    f->ngroups = (uint32_t)((f->nblocks - f->first_data + f->bpg - 1) / f->bpg);
    f->dpb = f->bs / f->desc_size;
    f->itb = (f->ipg * f->isize + f->bs - 1) / f->bs;
    f->csum = (f->rocompat & RO_METADATA_CSUM) != 0;
    f->gdtcsum = !f->csum && (f->rocompat & RO_GDT_CSUM);
    f->filetype = (f->incompat & INCOMPAT_FILETYPE) != 0;
    f->hash_unsigned = (rd32(s + 352) & 2) != 0;
    if ((uint64_t)f->ngroups * f->ipg < f->ninodes) {
        d->free(f);
        return -MOS_EINVAL;
    }
    f->seed = (f->incompat & INCOMPAT_CSUM_SEED) ? rd32(s + 0x270) : crc32c(0xFFFFFFFFu, s + 104, 16);
    f->ro = flags & FSX_RDONLY;
    if ((f->incompat & INCOMPAT_RO) || (f->rocompat & ~(uint32_t)RO_WRITABLE)) f->ro = 1;
    uint16_t state = rd16(s + 58);
    if (!(state & 1) || (state & 2)) f->ro = 1; /* not clean, or errors: needs e2fsck first */
    if (f->csum && (s[373] != 1 || rd32(s + 1020) != crc32c(0xFFFFFFFFu, s, 1020))) f->ro = 1;
    if (f->compat & COMPAT_HAS_JOURNAL) {
        /* the journal of an unclean volume needs replaying; RECOVER is checked above */
    }
    memcpy(f->label, s + 120, 16);
    f->label[16] = 0;
    f->c = fsx_cache_new(d, f->bs, (1024 * 1024) / f->bs);
    f->gd = (uint8_t*)d->alloc((size_t)f->ngroups * f->desc_size);
    f->tmp = (uint8_t*)d->alloc(f->bs);
    if (!f->c || !f->gd || !f->tmp) {
        r = -MOS_ENOMEM;
        goto fail;
    }
    for (uint32_t g = 0; g < f->ngroups; g += f->dpb) {
        uint32_t n = f->ngroups - g < f->dpb ? f->ngroups - g : f->dpb;
        if ((r = fsx_cread(f->c, gd_block(f, g) * f->bs, gdp(f, g), (size_t)n * f->desc_size))) goto fail;
    }
    for (uint32_t g = 0; g < f->ngroups; g++) {
        f->free_blocks += gd32(f, g, GD_FREE_BLOCKS);
        f->free_inodes += gd32(f, g, GD_FREE_INODES);
        if (GD_ITABLE(f, g) + f->itb > f->nblocks) {
            r = -MOS_EINVAL;
            goto fail;
        }
    }
    f->gen = (uint32_t)fsx_now(d) * 2654435761u;
    if (!f->ro) { /* mark the volume in use: a crash now shows up as "not clean" */
        wr16(s + 58, state & ~1u);
        wr32(s + 44, (uint32_t)fsx_now(d));
        wr16(s + 52, rd16(s + 52) + 1);
        if ((r = sb_write(f)) || (r = fsx_cache_flush(f->c))) goto fail;
    }
    *out = f;
    *root = ROOT_INO;
    return 0;
fail:
    if (f->c) fsx_cache_free(f->c);
    if (f->gd) d->free(f->gd);
    if (f->tmp) d->free(f->tmp);
    d->free(f);
    return r;
}

static int ext_sync(void* fs) {
    ext* f = (ext*)fs;
    if (f->ro) return 0;
    int r = sb_write(f);
    int r2 = fsx_cache_flush(f->c);
    return r ? r : r2;
}

static int ext_unmount(void* fs) {
    ext* f = (ext*)fs;
    int r = 0;
    if (!f->ro) {
        for (uint32_t i = 0; i < f->norph; i++) { /* files deleted while open */
            inode ip;
            if (!iget(f, f->orph[i], &ip)) {
                if (!i_links(&ip)) inode_destroy(f, &ip);
                iput(f, &ip);
            }
        }
        wr16(f->sb + 58, rd16(f->sb + 58) | 1);
        r = ext_sync(fs);
    }
    if (f->orph) f->d->free(f->orph);
    fsx_cache_free(f->c);
    f->d->free(f->gd);
    f->d->free(f->tmp);
    f->d->free(f);
    return r;
}

static int ext_lookup(void* fs, uint64_t dir, const char* name, size_t len, uint64_t* ino) {
    ext* f = (ext*)fs;
    inode d;
    int r = iget(f, (uint32_t)dir, &d);
    if (r) return r;
    dloc at;
    r = dir_find(f, &d, name, len, &at);
    iput(f, &d);
    if (r) return r;
    *ino = at.ino;
    return 0;
}

static int ext_getattr(void* fs, uint64_t ino, fsx_stat* st) {
    ext* f = (ext*)fs;
    inode ip;
    int r = iget(f, (uint32_t)ino, &ip);
    if (r) return r;
    memset(st, 0, sizeof *st);
    st->ino = ino;
    st->mode = i_mode(&ip);
    st->uid = rd16(ip.r + 2) | (uint32_t)rd16(ip.r + 120) << 16;
    st->gid = rd16(ip.r + 24) | (uint32_t)rd16(ip.r + 122) << 16;
    st->size = i_size(&ip);
    st->links = i_links(&ip);
    st->blocks = i_blocks512(f, &ip);
    st->atime = get_time(f, &ip, T_ATIME);
    st->mtime = get_time(f, &ip, T_MTIME);
    st->ctime = get_time(f, &ip, T_CTIME);
    iput(f, &ip);
    return 0;
}

static int ext_setattr(void* fs, uint64_t ino, const fsx_stat* st, unsigned mask) {
    ext* f = (ext*)fs;
    if (f->ro) return -MOS_EROFS;
    inode ip;
    int r = iget(f, (uint32_t)ino, &ip);
    if (r) return r;
    if (mask & FSX_SET_MODE) wr16(ip.r, (i_mode(&ip) & FSX_IFMT) | (st->mode & 07777));
    if (mask & FSX_SET_UID) {
        wr16(ip.r + 2, st->uid & 0xFFFF);
        wr16(ip.r + 120, st->uid >> 16);
    }
    if (mask & FSX_SET_GID) {
        wr16(ip.r + 24, st->gid & 0xFFFF);
        wr16(ip.r + 122, st->gid >> 16);
    }
    if (mask & FSX_SET_MTIME) set_time(f, &ip, T_MTIME, st->mtime);
    if (mask & FSX_SET_ATIME) set_time(f, &ip, T_ATIME, st->atime);
    set_time(f, &ip, T_CTIME, fsx_now(f->d));
    if (mask & FSX_SET_MODE) r = acl_follow_mode(f, &ip);
    int r2 = iput(f, &ip);
    return r ? r : r2;
}

static int64_t ext_read(void* fs, uint64_t ino, uint64_t off, void* buf, size_t n) {
    ext* f = (ext*)fs;
    inode ip;
    int r = iget(f, (uint32_t)ino, &ip);
    if (r) return r;
    int64_t got = (i_mode(&ip) & FSX_IFMT) == FSX_IFDIR ? -MOS_EISDIR : ino_read(f, &ip, off, (uint8_t*)buf, n);
    iput(f, &ip);
    return got;
}

static int64_t ext_write(void* fs, uint64_t ino, uint64_t off, const void* buf, size_t n) {
    ext* f = (ext*)fs;
    if (f->ro) return -MOS_EROFS;
    if (!n) return 0;
    inode ip;
    int r = iget(f, (uint32_t)ino, &ip);
    if (r) return r;
    int64_t w = (i_mode(&ip) & FSX_IFMT) != FSX_IFREG ? -MOS_EISDIR : ino_write(f, &ip, off, (const uint8_t*)buf, n);
    r = iput(f, &ip);
    return w < 0 ? w : r ? r : w;
}

static int ext_truncate(void* fs, uint64_t ino, uint64_t len) {
    ext* f = (ext*)fs;
    if (f->ro) return -MOS_EROFS;
    inode ip;
    int r = iget(f, (uint32_t)ino, &ip);
    if (r) return r;
    if ((i_mode(&ip) & FSX_IFMT) != FSX_IFREG) r = -MOS_EISDIR;
    else r = ino_truncate(f, &ip, len);
    int r2 = iput(f, &ip);
    return r ? r : r2;
}

static int ext_readdir(void* fs, uint64_t dir, uint64_t* cookie, fsx_dirent* out) {
    ext* f = (ext*)fs;
    inode d;
    int r = iget(f, (uint32_t)dir, &d);
    if (r) return r;
    if ((i_mode(&d) & FSX_IFMT) != FSX_IFDIR) {
        iput(f, &d);
        return -MOS_ENOTDIR;
    }
    if (i_flags(&d) & IF_INLINE) {
        iput(f, &d);
        return -MOS_EIO;
    }
    uint8_t* b = (uint8_t*)f->d->alloc(f->bs);
    if (!b) {
        iput(f, &d);
        return -MOS_ENOMEM;
    }
    uint64_t size = i_size(&d), pos = *cookie;
    r = 0;
    while (pos < size) {
        uint32_t l = (uint32_t)(pos / f->bs), want = (uint32_t)(pos % f->bs);
        int q = dir_read_block(f, &d, l, b);
        if (q < 0) {
            r = q;
            break;
        }
        uint32_t off = 0;
        while (off < f->bs && dent_ok(f, b, off)) {
            uint8_t* e = b + off;
            uint32_t next = off + rl_get(f, e);
            if (off >= want && rd32(e) && e[6] && !(e[6] == 1 && e[8] == '.') &&
                !(e[6] == 2 && e[8] == '.' && e[9] == '.')) {
                out->ino = rd32(e);
                memcpy(out->name, e + 8, e[6]);
                out->name[e[6]] = 0;
                uint8_t ft = f->filetype ? e[7] : 0;
                if (!ft) {
                    inode t;
                    if (!iget(f, rd32(e), &t)) ft = ft_of(i_mode(&t)), iput(f, &t);
                }
                out->mode = ft == 2 ? FSX_IFDIR : ft == 7 ? FSX_IFLNK : FSX_IFREG;
                *cookie = (uint64_t)l * f->bs + next;
                r = 1;
                break;
            }
            off = next;
        }
        if (r) break;
        pos = (uint64_t)(l + 1) * f->bs;
    }
    if (!r) *cookie = size;
    f->d->free(b);
    iput(f, &d);
    return r;
}

static void init_inode(ext* f, inode* ip, uint32_t ino, uint32_t mode) {
    memset(ip->r, 0, sizeof ip->r);
    ip->ino = ino;
    ip->xload = 0;
    ip->xa = 0;
    ip->tb = 0;
    ip->xn = ip->xcap = ip->tbn = ip->tbcap = 0;
    ip->xdirty = 0;
    wr16(ip->r, mode);
    wr16(ip->r + 26, (mode & FSX_IFMT) == FSX_IFDIR ? 2 : 1);
    wr32(ip->r + 100, f->gen++);
    if (f->isize > 128) {
        uint32_t want = rd16(f->sb + 350);
        if (want < 32) want = 32;
        if (want > f->isize - 128) want = f->isize - 128;
        wr16(ip->r + 128, want);
    }
    uint64_t now = fsx_now(f->d);
    set_time(f, ip, T_ATIME, now);
    set_time(f, ip, T_MTIME, now);
    set_time(f, ip, T_CTIME, now);
    if (f->isize > 128 && 128 + rd16(ip->r + 128) >= 152) set_time(f, ip, T_CRTIME, now);
    if (f->incompat & INCOMPAT_EXTENTS) {
        wr32(ip->r + 32, IF_EXTENTS);
        x_header(ip->r + 40, 0, 4, 0);
        ip->xload = 1;
    }
    ip->dirty = 1;
}

static int ext_create(void* fs, uint64_t dir, const char* name, size_t len, uint32_t mode, uint64_t* ino_out) {
    ext* f = (ext*)fs;
    if (f->ro) return -MOS_EROFS;
    if (len == 0 || len > 255) return -MOS_ENAMETOOLONG;
    uint32_t type = mode & FSX_IFMT;
    if (!type) type = FSX_IFREG;
    if (type != FSX_IFREG && type != FSX_IFDIR) return -MOS_EPERM;
    inode d, ip;
    int r = iget(f, (uint32_t)dir, &d);
    if (r) return r;
    dloc at;
    r = dir_find(f, &d, name, len, &at);
    if (r != -MOS_ENOENT) {
        iput(f, &d);
        return r ? r : -MOS_EEXIST;
    }
    uint32_t ino;
    int is_dir = type == FSX_IFDIR;
    if ((r = alloc_inode(f, ((uint32_t)dir - 1) / f->ipg, is_dir, &ino))) {
        iput(f, &d);
        return r;
    }
    init_inode(f, &ip, ino, type | (mode & 07777));
    if (is_dir) {
        uint8_t* b = (uint8_t*)f->d->alloc(f->bs);
        uint32_t l;
        r = b ? dir_grow(f, &ip, &l, b) : -MOS_ENOMEM;
        if (!r) {
            uint32_t end = rl_get(f, b);
            wr32(b, ino);
            rl_set(f, b, 12);
            b[6] = 1;
            b[7] = f->filetype ? 2 : 0;
            b[8] = '.';
            wr32(b + 12, (uint32_t)dir);
            rl_set(f, b + 12, end - 12);
            b[18] = 2;
            b[19] = f->filetype ? 2 : 0;
            b[20] = b[21] = '.';
            dirblk_csum(f, &ip, b);
            r = dir_write_block(f, &ip, 0, b);
        }
        if (b) f->d->free(b);
    }
    if (!r) r = dir_add(f, &d, name, len, ino, ft_of(type));
    if (r) { /* undo */
        ino_truncate(f, &ip, 0);
        ip.dirty = 0;
        free_inode(f, ino, is_dir);
        iput(f, &ip);
        iput(f, &d);
        return r;
    }
    if (is_dir) {
        uint32_t l = i_links(&d);
        if (l >= 64999 && (f->rocompat & RO_DIR_NLINK)) l = 1;
        else if (l != 1) l++;
        wr16(d.r + 26, l);
    }
    uint64_t now = fsx_now(f->d);
    set_time(f, &d, T_MTIME, now);
    set_time(f, &d, T_CTIME, now);
    r = iput(f, &ip);
    int r2 = iput(f, &d);
    *ino_out = ino;
    return r ? r : r2;
}

static void dir_unlink_parent(inode* d) {
    uint32_t l = i_links(d);
    if (l > 2) wr16(d->r + 26, l - 1);
    d->dirty = 1;
}

static int ext_remove(void* fs, uint64_t dir, const char* name, size_t len, int is_dir) {
    ext* f = (ext*)fs;
    if (f->ro) return -MOS_EROFS;
    inode d, ip;
    int r = iget(f, (uint32_t)dir, &d);
    if (r) return r;
    dloc at;
    if ((r = dir_find(f, &d, name, len, &at))) {
        iput(f, &d);
        return r;
    }
    if ((r = iget(f, at.ino, &ip))) {
        iput(f, &d);
        return r;
    }
    int t_dir = (i_mode(&ip) & FSX_IFMT) == FSX_IFDIR;
    if (is_dir && !t_dir) r = -MOS_ENOTDIR;
    else if (!is_dir && t_dir) r = -MOS_EISDIR;
    else if (t_dir && (r = dir_is_empty(f, &ip)) >= 0) r = r ? 0 : -MOS_ENOTEMPTY;
    if (!r) r = dir_del(f, &d, &at);
    if (!r) {
        if (t_dir) dir_unlink_parent(&d);
        uint64_t now = fsx_now(f->d);
        set_time(f, &d, T_MTIME, now);
        set_time(f, &d, T_CTIME, now);
        r = drop_link(f, &ip);
    }
    int r2 = iput(f, &ip);
    int r3 = iput(f, &d);
    return r ? r : r2 ? r2 : r3;
}

static int ext_rename(void* fs, uint64_t sdir, const char* sname, size_t slen, uint64_t ddir, const char* dname,
                      size_t dlen) {
    ext* f = (ext*)fs;
    if (f->ro) return -MOS_EROFS;
    if (dlen == 0 || dlen > 255) return -MOS_ENAMETOOLONG;
    inode sd, dd, src;
    inode* dp = &dd;
    int r = iget(f, (uint32_t)sdir, &sd);
    if (r) return r;
    if (ddir == sdir) dp = &sd;
    else if ((r = iget(f, (uint32_t)ddir, &dd))) {
        iput(f, &sd);
        return r;
    }
    dloc sat, dat;
    int have_src = 0;
    if ((r = dir_find(f, &sd, sname, slen, &sat))) goto out;
    if ((r = iget(f, sat.ino, &src))) goto out;
    have_src = 1;
    int s_dir = (i_mode(&src) & FSX_IFMT) == FSX_IFDIR;
    if (s_dir && ddir != sdir) { /* not into its own subtree */
        uint32_t cur = (uint32_t)ddir;
        for (int depth = 0; cur != ROOT_INO && depth < 4096; depth++) {
            if (cur == sat.ino) {
                r = -MOS_EINVAL;
                goto out;
            }
            inode t;
            dloc up;
            if ((r = iget(f, cur, &t))) goto out;
            r = dir_find(f, &t, "..", 2, &up);
            iput(f, &t);
            if (r) goto out;
            if (up.ino == cur) break;
            cur = up.ino;
        }
    }
    r = dir_find(f, dp, dname, dlen, &dat);
    if (r == 0) {
        if (dat.ino == sat.ino) {
            r = 0;
            goto out;
        }
        inode old;
        if ((r = iget(f, dat.ino, &old))) goto out;
        int o_dir = (i_mode(&old) & FSX_IFMT) == FSX_IFDIR;
        if (s_dir && !o_dir) r = -MOS_ENOTDIR;
        else if (!s_dir && o_dir) r = -MOS_EISDIR;
        else if (o_dir && (r = dir_is_empty(f, &old)) >= 0) r = r ? 0 : -MOS_ENOTEMPTY;
        if (!r) { /* point the existing entry at the source */
            uint8_t* b = (uint8_t*)f->d->alloc(f->bs);
            r = b ? dir_read_block(f, dp, dat.lblk, b) : -MOS_ENOMEM;
            if (r == 0) {
                wr32(b + dat.off, sat.ino);
                if (f->filetype) b[dat.off + 7] = ft_of(i_mode(&src));
                dirblk_csum(f, dp, b);
                r = dir_write_block(f, dp, dat.lblk, b);
            } else if (r > 0) {
                r = -MOS_EIO;
            }
            if (b) f->d->free(b);
        }
        if (!r) {
            if (o_dir) dir_unlink_parent(dp);
            r = drop_link(f, &old);
        }
        int r2 = iput(f, &old);
        if (r || (r = r2)) goto out;
    } else if (r == -MOS_ENOENT) {
        if ((r = dir_add(f, dp, dname, dlen, sat.ino, ft_of(i_mode(&src))))) goto out;
    } else {
        goto out;
    }
    /* remove the old name (find it again: adding may have moved entries) */
    if ((r = dir_find(f, &sd, sname, slen, &sat))) goto out;
    if ((r = dir_del(f, &sd, &sat))) goto out;
    if (s_dir && ddir != sdir) {
        if ((r = set_dotdot(f, &src, (uint32_t)ddir))) goto out;
        dir_unlink_parent(&sd);
        uint32_t l = i_links(dp);
        if (l >= 64999 && (f->rocompat & RO_DIR_NLINK)) l = 1;
        else if (l != 1) l++;
        wr16(dp->r + 26, l);
        dp->dirty = 1;
    }
    {
        uint64_t now = fsx_now(f->d);
        set_time(f, &sd, T_MTIME, now);
        set_time(f, &sd, T_CTIME, now);
        set_time(f, dp, T_MTIME, now);
        set_time(f, dp, T_CTIME, now);
        set_time(f, &src, T_CTIME, now);
    }
out:
    if (have_src) {
        int q = iput(f, &src);
        if (!r) r = q;
    }
    if (dp == &dd) {
        int q = iput(f, &dd);
        if (!r) r = q;
    }
    int q = iput(f, &sd);
    return r ? r : q;
}

static int ext_readlink(void* fs, uint64_t ino, char* buf, size_t n) {
    ext* f = (ext*)fs;
    inode ip;
    int r = iget(f, (uint32_t)ino, &ip);
    if (r) return r;
    if ((i_mode(&ip) & FSX_IFMT) != FSX_IFLNK) {
        iput(f, &ip);
        return -MOS_EINVAL;
    }
    uint64_t size = i_size(&ip);
    if (size > n) size = n;
    int fast = !(i_flags(&ip) & IF_EXTENTS) && i_size(&ip) < 60 &&
               i_blocks512(f, &ip) == (i_acl(&ip) ? f->bs / 512 : 0);
    int64_t got;
    if (fast || (i_flags(&ip) & IF_INLINE)) {
        memcpy(buf, ip.r + 40, (size_t)size);
        got = (int64_t)size;
    } else {
        got = ino_read(f, &ip, 0, (uint8_t*)buf, (size_t)size);
    }
    iput(f, &ip);
    return (int)got;
}

static int ext_statfs(void* fs, fsx_statfs* out) {
    ext* f = (ext*)fs;
    memset(out, 0, sizeof *out);
    out->block_size = f->bs;
    out->blocks = f->nblocks;
    out->free_blocks = f->free_blocks;
    out->files = f->ninodes;
    out->free_files = f->free_inodes;
    strlcpy(out->label, f->label, sizeof out->label);
    const char* t = (f->incompat & (INCOMPAT_EXTENTS | INCOMPAT_64BIT | INCOMPAT_FLEX_BG)) || f->csum ? "ext4"
                    : (f->compat & COMPAT_HAS_JOURNAL)                                             ? "ext3"
                                                                                                   : "ext2";
    strlcpy(out->type, t, sizeof out->type);
    if (f->ro) strlcpy(out->type + strlen(t), " (ro)", sizeof out->type - strlen(t));
    return 0;
}

static int ext_release(void* fs, uint64_t ino) {
    ext* f = (ext*)fs;
    for (uint32_t i = 0; i < f->norph; i++) {
        if (f->orph[i] != ino) continue;
        f->orph[i] = f->orph[--f->norph];
        inode ip;
        int r = iget(f, (uint32_t)ino, &ip);
        if (r) return r;
        if (!i_links(&ip) && !f->ro) r = inode_destroy(f, &ip);
        int r2 = iput(f, &ip);
        return r ? r : r2;
    }
    return 0;
}

static int ext_acl_get(void* fs, uint64_t ino, fsx_acl_entry* out, int max) {
    ext* f = (ext*)fs;
    inode ip;
    int r = iget(f, (uint32_t)ino, &ip);
    if (r) return r;
    r = acl_read(f, &ip, out, max);
    iput(f, &ip);
    return r;
}

static int ext_acl_set(void* fs, uint64_t ino, uint32_t mode, const fsx_acl_entry* e, int n) {
    ext* f = (ext*)fs;
    if (f->ro) return -MOS_EROFS;
    if (n < 0 || n > FSX_ACL_MAX) return -MOS_EINVAL;
    inode ip;
    int r = iget(f, (uint32_t)ino, &ip);
    if (r) return r;
    r = acl_store(f, &ip, e, n);
    if (!r) {
        wr16(ip.r, (i_mode(&ip) & FSX_IFMT) | (mode & 07777));
        set_time(f, &ip, T_CTIME, fsx_now(f->d));
    }
    int r2 = iput(f, &ip);
    return r ? r : r2;
}

const fsx_ops fsx_ext_ops = {
    "ext4",       ext_probe,  ext_mount,  ext_unmount, ext_sync,     ext_lookup, ext_getattr,
    ext_setattr,  ext_read,   ext_write,  ext_truncate, ext_readdir, ext_create, ext_remove,
    ext_rename,   ext_readlink, ext_statfs, ext_release, ext_acl_get, ext_acl_set,
};
