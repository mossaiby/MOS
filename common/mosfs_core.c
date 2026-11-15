/* Portable MOSFS implementation. See include/mos/mosfs.h for the format. */
#include "mosfs_core.h"
#include "mos_common.h"
#include <mos/syscall.h>
#ifdef MOS_HOST_TEST
#include <string.h>
#endif
#include <stdarg.h>

#define BS MOSFS_BLOCK_SIZE
#define PPB MOSFS_PTRS_PER_BLOCK

static void* balloc_buf(mosfs* fs) { return fs->dev.alloc(BS); }
static void bfree_buf(mosfs* fs, void* p) { fs->dev.free(p); }
static uint64_t now(mosfs* fs) { return fs->dev.now ? fs->dev.now(fs->dev.ctx) : 0; }
static int rd(mosfs* fs, uint32_t b, void* buf) { return fs->dev.read(fs->dev.ctx, b, buf); }
static int wr(mosfs* fs, uint32_t b, const void* buf) {
    if (fs->readonly) return -MOS_EROFS;
    return fs->dev.write(fs->dev.ctx, b, buf);
}

static int write_super(mosfs* fs) { return wr(fs, 0, &fs->sb); }

/* ---------------------------------------------------------------- format */
int mosfs_format(const mosfs_dev* dev, uint32_t total, uint32_t inodes, const char* label) {
    if (total < 64) return -MOS_EINVAL;
    if (!inodes) inodes = total / 4;
    inodes = (inodes + MOSFS_INODES_PER_BLOCK - 1) / MOSFS_INODES_PER_BLOCK * MOSFS_INODES_PER_BLOCK;
    uint32_t bits = BS * 8;
    mosfs fs;
    memset(&fs, 0, sizeof fs);
    fs.dev = *dev;
    mosfs_super* sb = &fs.sb;
    memcpy(sb->magic, MOSFS_MAGIC, 8);
    sb->version = MOSFS_VERSION;
    sb->block_size = BS;
    sb->total_blocks = total;
    sb->inode_count = inodes;
    sb->inode_bitmap_start = 1;
    sb->inode_bitmap_blocks = (inodes + bits - 1) / bits;
    sb->block_bitmap_start = sb->inode_bitmap_start + sb->inode_bitmap_blocks;
    sb->block_bitmap_blocks = (total + bits - 1) / bits;
    sb->inode_table_start = sb->block_bitmap_start + sb->block_bitmap_blocks;
    sb->inode_table_blocks = inodes / MOSFS_INODES_PER_BLOCK;
    sb->data_start = sb->inode_table_start + sb->inode_table_blocks;
    if (sb->data_start + 16 > total) return -MOS_ENOSPC;
    sb->root_inode = MOSFS_ROOT_INO;
    sb->state = MOSFS_STATE_CLEAN;
    sb->created = now(&fs);
    if (label) strlcpy(sb->label, label, sizeof sb->label);

    uint8_t* buf = (uint8_t*)dev->alloc(BS);
    if (!buf) return -MOS_ENOMEM;
    int r = 0;
    /* zero all metadata blocks */
    memset(buf, 0, BS);
    for (uint32_t b = 1; b < sb->data_start && r == 0; b++) r = dev->write(dev->ctx, b, buf);
    /* block bitmap: metadata + root dir block used; bits beyond total used */
    uint32_t used = sb->data_start + 1;
    for (uint32_t i = 0; i < sb->block_bitmap_blocks && r == 0; i++) {
        memset(buf, 0, BS);
        for (uint32_t bit = 0; bit < bits; bit++) {
            uint32_t blk = i * bits + bit;
            if (blk < used || blk >= total) buf[bit / 8] |= (uint8_t)(1u << (bit % 8));
        }
        r = dev->write(dev->ctx, sb->block_bitmap_start + i, buf);
    }
    /* inode bitmap: inode 0 reserved, 1 root; bits beyond count used */
    for (uint32_t i = 0; i < sb->inode_bitmap_blocks && r == 0; i++) {
        memset(buf, 0, BS);
        for (uint32_t bit = 0; bit < bits; bit++) {
            uint32_t ino = i * bits + bit;
            if (ino <= 1 || ino >= inodes) buf[bit / 8] |= (uint8_t)(1u << (bit % 8));
        }
        r = dev->write(dev->ctx, sb->inode_bitmap_start + i, buf);
    }
    /* root directory: one empty data block */
    if (r == 0) {
        memset(buf, 0, BS);
        r = dev->write(dev->ctx, sb->data_start, buf);
    }
    if (r == 0) {
        memset(buf, 0, BS);
        mosfs_inode* root = (mosfs_inode*)buf + MOSFS_ROOT_INO;
        root->mode = MOSFS_TYPE_DIR | 0755;
        root->links = 2;
        root->size = BS;
        root->blocks = 1;
        root->direct[0] = sb->data_start;
        root->mtime = root->ctime = root->atime = sb->created;
        r = dev->write(dev->ctx, sb->inode_table_start, buf);
    }
    dev->free(buf);
    sb->free_blocks = total - used;
    sb->free_inodes = inodes - 2;
    if (r == 0) r = dev->write(dev->ctx, 0, sb);
    return r;
}

/* ---------------------------------------------------------------- mount */
int mosfs_mount(mosfs* fs, const mosfs_dev* dev) {
    memset(fs, 0, sizeof *fs);
    fs->dev = *dev;
    int r = rd(fs, 0, &fs->sb);
    if (r) return r;
    mosfs_super* sb = &fs->sb;
    if (memcmp(sb->magic, MOSFS_MAGIC, 8) || sb->version != MOSFS_VERSION || sb->block_size != BS) return -MOS_EINVAL;
    if (sb->data_start >= sb->total_blocks || sb->root_inode != MOSFS_ROOT_INO) return -MOS_EINVAL;
    fs->block_hint = sb->data_start;
    fs->inode_hint = 2;
    sb->mount_count++;
    sb->last_mount = now(fs);
    sb->state = MOSFS_STATE_DIRTY;
    return write_super(fs);
}

int mosfs_unmount(mosfs* fs) {
    fs->sb.state = MOSFS_STATE_CLEAN;
    return write_super(fs);
}

int mosfs_statfs_get(mosfs* fs, mosfs_statfs* o) {
    o->total_blocks = fs->sb.total_blocks;
    o->free_blocks = fs->sb.free_blocks;
    o->inode_count = fs->sb.inode_count;
    o->free_inodes = fs->sb.free_inodes;
    memcpy(o->label, fs->sb.label, sizeof o->label);
    return 0;
}

/* ---------------------------------------------------------------- bitmaps */
/* Find and set a zero bit in a bitmap region, starting near *hint. */
static int bitmap_alloc(mosfs* fs, uint32_t start, uint32_t nblocks, uint32_t limit, uint32_t* hint, uint32_t* out) {
    uint8_t* buf = (uint8_t*)balloc_buf(fs);
    if (!buf) return -MOS_ENOMEM;
    uint32_t bits = BS * 8;
    for (int pass = 0; pass < 2; pass++) {
        uint32_t from = pass == 0 ? *hint : 0;
        uint32_t to = pass == 0 ? limit : *hint;
        for (uint32_t bi = from / bits; bi < nblocks && bi * bits < to; bi++) {
            int r = rd(fs, start + bi, buf);
            if (r) { bfree_buf(fs, buf); return r; }
            uint32_t first = bi == from / bits ? from % bits : 0;
            for (uint32_t bit = first; bit < bits; bit++) {
                uint32_t n = bi * bits + bit;
                if (n >= to) break;
                if (buf[bit / 8] == 0xFF && bit % 8 == 0) { bit += 7; continue; }
                if (!(buf[bit / 8] & (1u << (bit % 8)))) {
                    buf[bit / 8] |= (uint8_t)(1u << (bit % 8));
                    r = wr(fs, start + bi, buf);
                    bfree_buf(fs, buf);
                    if (r) return r;
                    *hint = n + 1;
                    *out = n;
                    return 0;
                }
            }
        }
    }
    bfree_buf(fs, buf);
    return -MOS_ENOSPC;
}

static int bitmap_set(mosfs* fs, uint32_t start, uint32_t n, int value) {
    uint8_t* buf = (uint8_t*)balloc_buf(fs);
    if (!buf) return -MOS_ENOMEM;
    uint32_t bits = BS * 8;
    int r = rd(fs, start + n / bits, buf);
    if (!r) {
        uint32_t bit = n % bits;
        int was = (buf[bit / 8] >> (bit % 8)) & 1;
        if (value) buf[bit / 8] |= (uint8_t)(1u << (bit % 8));
        else buf[bit / 8] &= (uint8_t)~(1u << (bit % 8));
        r = wr(fs, start + n / bits, buf);
        if (!r && was == value) r = 1; /* no change: report double free/alloc */
    }
    bfree_buf(fs, buf);
    return r;
}

static int alloc_block(mosfs* fs, uint32_t* out) {
    if (fs->sb.free_blocks == 0) return -MOS_ENOSPC;
    int r = bitmap_alloc(fs, fs->sb.block_bitmap_start, fs->sb.block_bitmap_blocks, fs->sb.total_blocks,
                         &fs->block_hint, out);
    if (r) return r;
    fs->sb.free_blocks--;
    uint8_t* z = (uint8_t*)balloc_buf(fs);
    if (!z) return -MOS_ENOMEM;
    memset(z, 0, BS);
    r = wr(fs, *out, z);
    bfree_buf(fs, z);
    return r;
}

static int free_block(mosfs* fs, uint32_t b) {
    if (b < fs->sb.data_start || b >= fs->sb.total_blocks) return -MOS_EIO;
    int r = bitmap_set(fs, fs->sb.block_bitmap_start, b, 0);
    if (r < 0) return r;
    if (r == 0) fs->sb.free_blocks++;
    if (b < fs->block_hint) fs->block_hint = b;
    return 0;
}

static int alloc_inode(mosfs* fs, uint32_t* out) {
    if (fs->sb.free_inodes == 0) return -MOS_ENOSPC;
    int r = bitmap_alloc(fs, fs->sb.inode_bitmap_start, fs->sb.inode_bitmap_blocks, fs->sb.inode_count,
                         &fs->inode_hint, out);
    if (r) return r;
    fs->sb.free_inodes--;
    return 0;
}

static int free_inode(mosfs* fs, uint32_t ino) {
    int r = bitmap_set(fs, fs->sb.inode_bitmap_start, ino, 0);
    if (r < 0) return r;
    if (r == 0) fs->sb.free_inodes++;
    if (ino < fs->inode_hint) fs->inode_hint = ino;
    return 0;
}

/* ---------------------------------------------------------------- inodes */
int mosfs_read_inode(mosfs* fs, uint32_t ino, mosfs_inode* out) {
    if (ino == 0 || ino >= fs->sb.inode_count) return -MOS_EINVAL;
    uint8_t* buf = (uint8_t*)balloc_buf(fs);
    if (!buf) return -MOS_ENOMEM;
    int r = rd(fs, fs->sb.inode_table_start + ino / MOSFS_INODES_PER_BLOCK, buf);
    if (!r) memcpy(out, buf + (ino % MOSFS_INODES_PER_BLOCK) * MOSFS_INODE_SIZE, sizeof *out);
    bfree_buf(fs, buf);
    return r;
}

int mosfs_write_inode(mosfs* fs, uint32_t ino, const mosfs_inode* in) {
    if (ino == 0 || ino >= fs->sb.inode_count) return -MOS_EINVAL;
    uint8_t* buf = (uint8_t*)balloc_buf(fs);
    if (!buf) return -MOS_ENOMEM;
    uint32_t blk = fs->sb.inode_table_start + ino / MOSFS_INODES_PER_BLOCK;
    int r = rd(fs, blk, buf);
    if (!r) {
        memcpy(buf + (ino % MOSFS_INODES_PER_BLOCK) * MOSFS_INODE_SIZE, in, sizeof *in);
        r = wr(fs, blk, buf);
    }
    bfree_buf(fs, buf);
    return r;
}

/* ---------------------------------------------------------------- block mapping */
/* Walk an indirect tree of the given depth rooted at *slot to entry `idx`.
 * With alloc, missing tables/blocks are created (and inode->blocks updated). */
static int map_tree(mosfs* fs, mosfs_inode* ino, uint32_t* slot, int depth, uint32_t idx, int alloc, uint32_t* out) {
    if (*slot == 0) {
        if (!alloc) { *out = 0; return 0; }
        int r = alloc_block(fs, slot);
        if (r) return r;
        ino->blocks++;
    }
    if (depth == 0) {
        *out = *slot;
        return 0;
    }
    uint32_t span = 1;
    for (int i = 1; i < depth; i++) span *= PPB;
    uint32_t* tab = (uint32_t*)balloc_buf(fs);
    if (!tab) return -MOS_ENOMEM;
    int r = rd(fs, *slot, tab);
    if (r) { bfree_buf(fs, tab); return r; }
    uint32_t e = idx / span;
    uint32_t before = tab[e];
    r = map_tree(fs, ino, &tab[e], depth - 1, idx % span, alloc, out);
    if (!r && tab[e] != before) r = wr(fs, *slot, tab);
    bfree_buf(fs, tab);
    return r;
}

static int bmap(mosfs* fs, mosfs_inode* ino, uint32_t fb, int alloc, uint32_t* out) {
    if (fb < MOSFS_DIRECT) return map_tree(fs, ino, &ino->direct[fb], 0, 0, alloc, out);
    fb -= MOSFS_DIRECT;
    if (fb < PPB) return map_tree(fs, ino, &ino->indirect, 1, fb, alloc, out);
    fb -= PPB;
    if (fb < PPB * PPB) return map_tree(fs, ino, &ino->dindirect, 2, fb, alloc, out);
    fb -= PPB * PPB;
    if ((uint64_t)fb < (uint64_t)PPB * PPB * PPB) return map_tree(fs, ino, &ino->tindirect, 3, fb, alloc, out);
    return -MOS_EFBIG;
}

/* Free all blocks of the subtree with file-block index >= keep (relative to subtree start). */
static int free_tree(mosfs* fs, mosfs_inode* ino, uint32_t* slot, int depth, uint64_t keep) {
    if (*slot == 0) return 0;
    if (depth == 0) {
        if (keep > 0) return 0;
        int r = free_block(fs, *slot);
        *slot = 0;
        ino->blocks--;
        return r;
    }
    uint64_t span = 1;
    for (int i = 1; i < depth; i++) span *= PPB;
    uint32_t* tab = (uint32_t*)balloc_buf(fs);
    if (!tab) return -MOS_ENOMEM;
    int r = rd(fs, *slot, tab);
    int changed = 0;
    for (uint32_t e = 0; e < PPB && !r; e++) {
        uint64_t start = e * span;
        if (!tab[e] || start + span <= keep) continue;
        uint32_t before = tab[e];
        r = free_tree(fs, ino, &tab[e], depth - 1, keep > start ? keep - start : 0);
        if (tab[e] != before) changed = 1;
    }
    if (!r) {
        if (keep == 0) {
            r = free_block(fs, *slot);
            *slot = 0;
            ino->blocks--;
        } else if (changed) {
            r = wr(fs, *slot, tab);
        }
    }
    bfree_buf(fs, tab);
    return r;
}

static int truncate_inode(mosfs* fs, mosfs_inode* ino, uint64_t size) {
    uint64_t keep = (size + BS - 1) / BS;
    int r = 0;
    for (uint32_t i = 0; i < MOSFS_DIRECT && !r; i++)
        if (i >= keep) r = free_tree(fs, ino, &ino->direct[i], 0, 0);
    uint64_t base = MOSFS_DIRECT;
    if (!r) r = free_tree(fs, ino, &ino->indirect, 1, keep > base ? keep - base : 0);
    base += PPB;
    if (!r) r = free_tree(fs, ino, &ino->dindirect, 2, keep > base ? keep - base : 0);
    base += (uint64_t)PPB * PPB;
    if (!r) r = free_tree(fs, ino, &ino->tindirect, 3, keep > base ? keep - base : 0);
    /* zero the tail of the last partial block so later growth reads zeros */
    if (!r && size % BS && size < ino->size) {
        uint32_t pb;
        r = bmap(fs, ino, (uint32_t)(size / BS), 0, &pb);
        if (!r && pb) {
            uint8_t* b = (uint8_t*)balloc_buf(fs);
            if (!b) return -MOS_ENOMEM;
            r = rd(fs, pb, b);
            if (!r) {
                memset(b + size % BS, 0, BS - size % BS);
                r = wr(fs, pb, b);
            }
            bfree_buf(fs, b);
        }
    }
    if (!r) ino->size = size;
    return r;
}

/* ---------------------------------------------------------------- file data */
int64_t mosfs_read(mosfs* fs, uint32_t ino_n, uint64_t off, void* buf, size_t n) {
    mosfs_inode ino;
    int r = mosfs_read_inode(fs, ino_n, &ino);
    if (r) return r;
    if (off >= ino.size) return 0;
    if (n > ino.size - off) n = (size_t)(ino.size - off);
    uint8_t* blk = (uint8_t*)balloc_buf(fs);
    if (!blk) return -MOS_ENOMEM;
    size_t done = 0;
    while (done < n) {
        uint32_t fb = (uint32_t)((off + done) / BS), pb;
        uint32_t bo = (uint32_t)((off + done) % BS);
        size_t c = BS - bo < n - done ? BS - bo : n - done;
        r = bmap(fs, &ino, fb, 0, &pb);
        if (r) break;
        if (pb == 0) {
            memset((uint8_t*)buf + done, 0, c);
        } else if (bo == 0 && c == BS) {
            r = rd(fs, pb, (uint8_t*)buf + done);
            if (r) break;
        } else {
            r = rd(fs, pb, blk);
            if (r) break;
            memcpy((uint8_t*)buf + done, blk + bo, c);
        }
        done += c;
    }
    bfree_buf(fs, blk);
    return done ? (int64_t)done : r;
}

int64_t mosfs_write(mosfs* fs, uint32_t ino_n, uint64_t off, const void* buf, size_t n) {
    mosfs_inode ino;
    int r = mosfs_read_inode(fs, ino_n, &ino);
    if (r) return r;
    uint8_t* blk = (uint8_t*)balloc_buf(fs);
    if (!blk) return -MOS_ENOMEM;
    size_t done = 0;
    while (done < n) {
        uint32_t fb = (uint32_t)((off + done) / BS), pb;
        uint32_t bo = (uint32_t)((off + done) % BS);
        size_t c = BS - bo < n - done ? BS - bo : n - done;
        r = bmap(fs, &ino, fb, 1, &pb);
        if (r) break;
        if (bo == 0 && c == BS) {
            r = wr(fs, pb, (const uint8_t*)buf + done);
        } else {
            r = rd(fs, pb, blk);
            if (!r) {
                memcpy(blk + bo, (const uint8_t*)buf + done, c);
                r = wr(fs, pb, blk);
            }
        }
        if (r) break;
        done += c;
        if (off + done > ino.size) ino.size = off + done;
    }
    bfree_buf(fs, blk);
    ino.mtime = now(fs);
    int r2 = mosfs_write_inode(fs, ino_n, &ino);
    write_super(fs);
    if (done) return (int64_t)done;
    return r ? r : r2;
}

int mosfs_truncate(mosfs* fs, uint32_t ino_n, uint64_t size) {
    mosfs_inode ino;
    int r = mosfs_read_inode(fs, ino_n, &ino);
    if (r) return r;
    if ((ino.mode & MOSFS_TYPE_MASK) == MOSFS_TYPE_DIR) return -MOS_EISDIR;
    if (size < ino.size) r = truncate_inode(fs, &ino, size);
    else ino.size = size; /* growth creates a hole */
    ino.mtime = now(fs);
    if (!r) r = mosfs_write_inode(fs, ino_n, &ino);
    write_super(fs);
    return r;
}

/* ---------------------------------------------------------------- directories */
static int dir_find(mosfs* fs, uint32_t dir, const char* name, size_t len, uint32_t* ino, uint64_t* pos) {
    mosfs_inode d;
    int r = mosfs_read_inode(fs, dir, &d);
    if (r) return r;
    if ((d.mode & MOSFS_TYPE_MASK) != MOSFS_TYPE_DIR) return -MOS_ENOTDIR;
    mosfs_dirent* ents = (mosfs_dirent*)balloc_buf(fs);
    if (!ents) return -MOS_ENOMEM;
    r = -MOS_ENOENT;
    for (uint64_t off = 0; off < d.size; off += BS) {
        uint32_t pb;
        int e = bmap(fs, &d, (uint32_t)(off / BS), 0, &pb);
        if (e) { r = e; break; }
        if (!pb) continue;
        if ((e = rd(fs, pb, ents))) { r = e; break; }
        for (int i = 0; i < MOSFS_DIRENTS_PER_BLOCK; i++) {
            if (ents[i].inode && ents[i].name_len == len && !memcmp(ents[i].name, name, len)) {
                *ino = ents[i].inode;
                if (pos) *pos = off + (uint64_t)i * MOSFS_DIRENT_SIZE;
                r = 0;
                goto out;
            }
        }
    }
out:
    bfree_buf(fs, ents);
    return r;
}

static int dir_add(mosfs* fs, uint32_t dir, const char* name, size_t len, uint32_t ino, uint8_t type) {
    mosfs_inode d;
    int r = mosfs_read_inode(fs, dir, &d);
    if (r) return r;
    mosfs_dirent* ents = (mosfs_dirent*)balloc_buf(fs);
    if (!ents) return -MOS_ENOMEM;
    uint64_t slot = d.size; /* append if nothing free */
    for (uint64_t off = 0; off < d.size && slot == d.size; off += BS) {
        uint32_t pb;
        if ((r = bmap(fs, &d, (uint32_t)(off / BS), 0, &pb))) goto out;
        if (!pb) { slot = off; break; }
        if ((r = rd(fs, pb, ents))) goto out;
        for (int i = 0; i < MOSFS_DIRENTS_PER_BLOCK; i++)
            if (!ents[i].inode) { slot = off + (uint64_t)i * MOSFS_DIRENT_SIZE; break; }
    }
    mosfs_dirent e;
    memset(&e, 0, sizeof e);
    e.inode = ino;
    e.type = type;
    e.name_len = (uint8_t)len;
    memcpy(e.name, name, len);
    if (slot == d.size) { /* grow by one zeroed block */
        uint32_t pb;
        if ((r = bmap(fs, &d, (uint32_t)(d.size / BS), 1, &pb))) goto out;
        d.size += BS;
    }
    {
        uint32_t pb;
        if ((r = bmap(fs, &d, (uint32_t)(slot / BS), 1, &pb))) goto out;
        if ((r = rd(fs, pb, ents))) goto out;
        ents[(slot % BS) / MOSFS_DIRENT_SIZE] = e;
        if ((r = wr(fs, pb, ents))) goto out;
    }
    d.mtime = now(fs);
    r = mosfs_write_inode(fs, dir, &d);
out:
    bfree_buf(fs, ents);
    return r;
}

static int dir_remove_at(mosfs* fs, uint32_t dir, uint64_t pos) {
    mosfs_inode d;
    int r = mosfs_read_inode(fs, dir, &d);
    if (r) return r;
    uint32_t pb;
    if ((r = bmap(fs, &d, (uint32_t)(pos / BS), 0, &pb))) return r;
    if (!pb) return -MOS_EIO;
    mosfs_dirent* ents = (mosfs_dirent*)balloc_buf(fs);
    if (!ents) return -MOS_ENOMEM;
    r = rd(fs, pb, ents);
    if (!r) {
        memset(&ents[(pos % BS) / MOSFS_DIRENT_SIZE], 0, MOSFS_DIRENT_SIZE);
        r = wr(fs, pb, ents);
    }
    bfree_buf(fs, ents);
    d.mtime = now(fs);
    if (!r) r = mosfs_write_inode(fs, dir, &d);
    return r;
}

static int dir_is_empty(mosfs* fs, uint32_t dir) {
    uint32_t cookie = 0;
    mosfs_dirent e;
    int r = mosfs_readdir(fs, dir, &cookie, &e);
    return r < 0 ? r : r == 0;
}

int mosfs_readdir(mosfs* fs, uint32_t dir, uint32_t* cookie, mosfs_dirent* out) {
    mosfs_inode d;
    int r = mosfs_read_inode(fs, dir, &d);
    if (r) return r;
    if ((d.mode & MOSFS_TYPE_MASK) != MOSFS_TYPE_DIR) return -MOS_ENOTDIR;
    mosfs_dirent* ents = (mosfs_dirent*)balloc_buf(fs);
    if (!ents) return -MOS_ENOMEM;
    uint32_t total = (uint32_t)(d.size / MOSFS_DIRENT_SIZE);
    uint32_t loaded = 0xFFFFFFFF;
    r = 0;
    while (*cookie < total) {
        uint32_t idx = *cookie;
        uint32_t fb = idx / MOSFS_DIRENTS_PER_BLOCK;
        if (fb != loaded) {
            uint32_t pb;
            int e = bmap(fs, &d, fb, 0, &pb);
            if (e) { r = e; break; }
            if (!pb) { *cookie = (fb + 1) * MOSFS_DIRENTS_PER_BLOCK; continue; }
            if ((e = rd(fs, pb, ents))) { r = e; break; }
            loaded = fb;
        }
        (*cookie)++;
        mosfs_dirent* e = &ents[idx % MOSFS_DIRENTS_PER_BLOCK];
        if (e->inode) {
            *out = *e;
            out->name[MOSFS_NAME_MAX] = 0;
            r = 1;
            break;
        }
    }
    bfree_buf(fs, ents);
    return r;
}

/* ---------------------------------------------------------------- paths */
/* Next component of path at *p; returns its length (0 at end). */
static size_t next_comp(const char** p, const char** comp) {
    const char* s = *p;
    while (*s == '/') s++;
    const char* e = s;
    while (*e && *e != '/') e++;
    *comp = s;
    *p = e;
    return (size_t)(e - s);
}

int mosfs_lookup(mosfs* fs, const char* path, uint32_t* out) {
    uint32_t cur = MOSFS_ROOT_INO;
    const char* p = path;
    const char* c;
    size_t len;
    while ((len = next_comp(&p, &c)) > 0) {
        if (len == 1 && c[0] == '.') continue;
        if (len > MOSFS_NAME_MAX) return -MOS_ENAMETOOLONG;
        int r = dir_find(fs, cur, c, len, &cur, 0);
        if (r) return r;
    }
    *out = cur;
    return 0;
}

/* Split into parent inode and final name. */
static int lookup_parent(mosfs* fs, const char* path, uint32_t* parent, const char** name, size_t* len) {
    const char* last = 0;
    size_t ll = 0;
    const char* p = path;
    const char* c;
    size_t l;
    const char* prev_end = path;
    const char* parent_end = path;
    while ((l = next_comp(&p, &c)) > 0) {
        parent_end = prev_end;
        last = c;
        ll = l;
        prev_end = p;
    }
    if (!last) return -MOS_EEXIST; /* the root itself */
    if (ll > MOSFS_NAME_MAX) return -MOS_ENAMETOOLONG;
    char buf[512];
    size_t pl = (size_t)(parent_end - path);
    if (pl >= sizeof buf) return -MOS_ENAMETOOLONG;
    memcpy(buf, path, pl);
    buf[pl] = 0;
    int r = mosfs_lookup(fs, buf, parent);
    if (r) return r;
    mosfs_inode pi;
    if ((r = mosfs_read_inode(fs, *parent, &pi))) return r;
    if ((pi.mode & MOSFS_TYPE_MASK) != MOSFS_TYPE_DIR) return -MOS_ENOTDIR;
    *name = last;
    *len = ll;
    return 0;
}

int mosfs_create(mosfs* fs, const char* path, uint16_t mode, uint32_t* out) {
    uint32_t parent, existing;
    const char* name;
    size_t len;
    int r = lookup_parent(fs, path, &parent, &name, &len);
    if (r) return r;
    if (dir_find(fs, parent, name, len, &existing, 0) == 0) return -MOS_EEXIST;
    uint32_t ino;
    if ((r = alloc_inode(fs, &ino))) return r;
    mosfs_inode in;
    memset(&in, 0, sizeof in);
    in.mode = mode;
    in.links = (mode & MOSFS_TYPE_MASK) == MOSFS_TYPE_DIR ? 2 : 1;
    in.mtime = in.ctime = in.atime = now(fs);
    if (!r) r = mosfs_write_inode(fs, ino, &in);
    uint8_t type = (mode & MOSFS_TYPE_MASK) == MOSFS_TYPE_DIR ? MOS_FT_DIR : MOS_FT_FILE;
    if (!r) r = dir_add(fs, parent, name, len, ino, type);
    if (r) {
        free_inode(fs, ino);
    } else if (out) {
        *out = ino;
    }
    write_super(fs);
    return r;
}

static int remove_common(mosfs* fs, const char* path, int want_dir) {
    uint32_t parent, ino;
    const char* name;
    size_t len;
    int r = lookup_parent(fs, path, &parent, &name, &len);
    if (r) return r == -MOS_EEXIST ? -MOS_EBUSY : r;
    uint64_t pos;
    if ((r = dir_find(fs, parent, name, len, &ino, &pos))) return r;
    mosfs_inode in;
    if ((r = mosfs_read_inode(fs, ino, &in))) return r;
    int is_dir = (in.mode & MOSFS_TYPE_MASK) == MOSFS_TYPE_DIR;
    if (want_dir && !is_dir) return -MOS_ENOTDIR;
    if (!want_dir && is_dir) return -MOS_EISDIR;
    if (is_dir) {
        r = dir_is_empty(fs, ino);
        if (r < 0) return r;
        if (!r) return -MOS_ENOTEMPTY;
    }
    if ((r = dir_remove_at(fs, parent, pos))) return r;
    if (in.links > 1 && !is_dir) {
        in.links--;
        r = mosfs_write_inode(fs, ino, &in);
    } else {
        r = truncate_inode(fs, &in, 0);
        memset(&in, 0, sizeof in);
        if (!r) r = mosfs_write_inode(fs, ino, &in);
        if (!r) r = free_inode(fs, ino);
    }
    write_super(fs);
    return r;
}

int mosfs_unlink(mosfs* fs, const char* path) { return remove_common(fs, path, 0); }
int mosfs_rmdir(mosfs* fs, const char* path) { return remove_common(fs, path, 1); }

int mosfs_rename(mosfs* fs, const char* from, const char* to) {
    uint32_t sp, dp, ino, dst;
    const char *sn, *dn;
    size_t sl, dl;
    int r = lookup_parent(fs, from, &sp, &sn, &sl);
    if (r) return r;
    if ((r = lookup_parent(fs, to, &dp, &dn, &dl))) return r;
    uint64_t spos;
    if ((r = dir_find(fs, sp, sn, sl, &ino, &spos))) return r;
    mosfs_inode in;
    if ((r = mosfs_read_inode(fs, ino, &in))) return r;
    int is_dir = (in.mode & MOSFS_TYPE_MASK) == MOSFS_TYPE_DIR;
    if (is_dir) { /* refuse moving a directory into itself */
        size_t fl = strlen(from);
        if (!strncmp(to, from, fl) && (to[fl] == '/' || to[fl] == 0)) return -MOS_EINVAL;
    }
    if (dir_find(fs, dp, dn, dl, &dst, 0) == 0) {
        if (dst == ino) return 0;
        mosfs_inode di;
        if ((r = mosfs_read_inode(fs, dst, &di))) return r;
        int ddir = (di.mode & MOSFS_TYPE_MASK) == MOSFS_TYPE_DIR;
        if (ddir != is_dir) return ddir ? -MOS_EISDIR : -MOS_ENOTDIR;
        r = ddir ? mosfs_rmdir(fs, to) : mosfs_unlink(fs, to);
        if (r) return r;
        /* the source slot position may be unchanged; re-find to be safe */
        if ((r = dir_find(fs, sp, sn, sl, &ino, &spos))) return r;
    }
    if ((r = dir_add(fs, dp, dn, dl, ino, is_dir ? MOS_FT_DIR : MOS_FT_FILE))) return r;
    if (sp == dp) { /* dir_add may have reused nothing before spos; re-find the old entry */
        uint32_t tmp;
        if ((r = dir_find(fs, sp, sn, sl, &tmp, &spos))) return r;
    }
    r = dir_remove_at(fs, sp, spos);
    write_super(fs);
    return r;
}

/* ---------------------------------------------------------------- fsck */
typedef struct {
    mosfs* fs;
    void (*report)(void*, const char*);
    void* ctx;
    int errors;
    uint8_t* used;   /* reconstructed block bitmap (1 byte per block) */
} checker;

static void problem(checker* c, const char* fmt, ...) {
    char msg[160];
    va_list ap;
    va_start(ap, fmt);
    mos_vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    c->errors++;
    if (c->report) c->report(c->ctx, msg);
}

static void mark(checker* c, uint32_t ino, uint32_t b) {
    if (b < c->fs->sb.data_start || b >= c->fs->sb.total_blocks) {
        problem(c, "inode %u: block %u out of range", ino, b);
        return;
    }
    if (c->used[b]) problem(c, "inode %u: block %u used twice", ino, b);
    c->used[b] = 1;
}

static uint32_t walk_tree(checker* c, uint32_t ino, uint32_t blk, int depth) {
    if (!blk) return 0;
    mark(c, ino, blk);
    if (depth == 0 || blk >= c->fs->sb.total_blocks) return 1;
    uint32_t* tab = (uint32_t*)balloc_buf(c->fs);
    if (!tab) return 1;
    uint32_t n = 1;
    if (rd(c->fs, blk, tab) == 0)
        for (uint32_t i = 0; i < PPB; i++) n += walk_tree(c, ino, tab[i], depth - 1);
    bfree_buf(c->fs, tab);
    return n;
}

static int bit_get(mosfs* fs, uint32_t start, uint32_t n, uint8_t* buf, uint32_t* loaded) {
    uint32_t bits = BS * 8, b = n / bits;
    if (*loaded != b) {
        if (rd(fs, start + b, buf)) return -1;
        *loaded = b;
    }
    return (buf[(n % bits) / 8] >> (n % 8)) & 1;
}

int mosfs_check(mosfs* fs, void (*report)(void*, const char*), void* ctx) {
    checker c = {fs, report, ctx, 0, 0};
    mosfs_super* sb = &fs->sb;
    if (sb->inode_table_start + sb->inode_table_blocks != sb->data_start) problem(&c, "superblock: bad layout");
    c.used = (uint8_t*)fs->dev.alloc(sb->total_blocks);
    uint8_t* bm = (uint8_t*)balloc_buf(fs);
    if (!c.used || !bm) return -MOS_ENOMEM;
    memset(c.used, 0, sb->total_blocks);
    for (uint32_t b = 0; b < sb->data_start; b++) c.used[b] = 1;
    uint32_t loaded = 0xFFFFFFFF, used_inodes = 0;
    for (uint32_t i = 1; i < sb->inode_count; i++) {
        int bit = bit_get(fs, sb->inode_bitmap_start, i, bm, &loaded);
        mosfs_inode in;
        if (mosfs_read_inode(fs, i, &in)) { problem(&c, "inode %u unreadable", i); continue; }
        int allocated = in.mode != 0;
        if (bit != allocated) problem(&c, "inode %u: bitmap says %s but inode is %s", i, bit ? "used" : "free",
                                      allocated ? "in use" : "empty");
        if (!allocated) continue;
        used_inodes++;
        uint32_t n = 0;
        for (int d = 0; d < MOSFS_DIRECT; d++) n += walk_tree(&c, i, in.direct[d], 0);
        n += walk_tree(&c, i, in.indirect, 1);
        n += walk_tree(&c, i, in.dindirect, 2);
        n += walk_tree(&c, i, in.tindirect, 3);
        if (n != in.blocks) problem(&c, "inode %u: block count %u, found %u", i, in.blocks, n);
        if ((in.mode & MOSFS_TYPE_MASK) == MOSFS_TYPE_DIR) {
            uint32_t cookie = 0;
            mosfs_dirent e;
            while (mosfs_readdir(fs, i, &cookie, &e) == 1) {
                mosfs_inode t;
                if (e.inode >= sb->inode_count || mosfs_read_inode(fs, e.inode, &t) || t.mode == 0)
                    problem(&c, "dir inode %u: entry '%s' points to free inode %u", i, e.name, e.inode);
            }
        }
    }
    if (sb->inode_count - 1 - used_inodes != sb->free_inodes)
        problem(&c, "superblock: free inodes %u, counted %u", sb->free_inodes, sb->inode_count - 1 - used_inodes);
    loaded = 0xFFFFFFFF;
    uint32_t free_blocks = 0;
    for (uint32_t b = 0; b < sb->total_blocks; b++) {
        int bit = bit_get(fs, sb->block_bitmap_start, b, bm, &loaded);
        if (bit != c.used[b]) problem(&c, "block %u: bitmap %d, reachable %d", b, bit, c.used[b]);
        if (!c.used[b]) free_blocks++;
    }
    if (free_blocks != sb->free_blocks)
        problem(&c, "superblock: free blocks %u, counted %u", sb->free_blocks, free_blocks);
    fs->dev.free(c.used);
    bfree_buf(fs, bm);
    return c.errors;
}
