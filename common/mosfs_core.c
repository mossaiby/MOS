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
/* largest file: what the direct, single, double and triple indirect pointers reach */
#define MAX_BYTES (((uint64_t)MOSFS_DIRECT + PPB + (uint64_t)PPB * PPB + (uint64_t)PPB * PPB * PPB) * BS)

static void* balloc_buf(mosfs* fs) { return fs->dev.alloc(BS); }
static void bfree_buf(mosfs* fs, void* p) { fs->dev.free(p); }
static uint64_t now(mosfs* fs) { return fs->dev.now ? fs->dev.now(fs->dev.ctx) : 0; }

/* ---------------------------------------------------------------- CRC-32 (IEEE) */
static uint32_t g_crc_table[256];
static uint32_t crc32_update(uint32_t crc, const void* data, size_t n) {
    if (!g_crc_table[1]) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            g_crc_table[i] = c;
        }
    }
    const uint8_t* p = (const uint8_t*)data;
    crc = ~crc;
    while (n--) crc = g_crc_table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

/* ---------------------------------------------------------------- block I/O + transactions */
static int tx_find(mosfs* fs, uint32_t b) {
    for (uint32_t i = 0; i < fs->tx.count; i++)
        if (fs->tx.blocks[i] == b) return (int)i;
    return -1;
}

static int rd(mosfs* fs, uint32_t b, void* buf) {
    if (fs->tx.depth) {
        int i = tx_find(fs, b);
        if (i >= 0) {
            memcpy(buf, fs->tx.data + (size_t)i * BS, BS);
            return 0;
        }
    }
    return fs->dev.read(fs->dev.ctx, b, buf);
}

static int tx_commit(mosfs* fs);

/* Metadata write: buffered in the running transaction (journaled volumes). */
static int wr(mosfs* fs, uint32_t b, const void* buf) {
    if (fs->readonly) return -MOS_EROFS;
    if (!fs->journal || !fs->tx.depth) return fs->dev.write(fs->dev.ctx, b, buf);
    int i = tx_find(fs, b);
    if (i < 0) {
        if (fs->tx.count == fs->tx.max) { /* oversized operation: split it */
            int r = tx_commit(fs);
            if (r) return r;
        }
        i = (int)fs->tx.count++;
        fs->tx.blocks[i] = b;
    }
    memcpy(fs->tx.data + (size_t)i * BS, buf, BS);
    return 0;
}

/* File contents: written in place, before the commit of the operation (ordered mode). */
static int wr_data(mosfs* fs, uint32_t b, const void* buf) {
    if (fs->readonly) return -MOS_EROFS;
    if (fs->tx.depth) {
        int i = tx_find(fs, b);
        if (i >= 0) memcpy(fs->tx.data + (size_t)i * BS, buf, BS);
    }
    if (fs->dev.write_data) return fs->dev.write_data(fs->dev.ctx, b, buf);
    return fs->dev.write(fs->dev.ctx, b, buf);
}

static int write_super(mosfs* fs) { return wr(fs, 0, &fs->sb); }

static int dev_sync(mosfs* fs) { return fs->dev.sync ? fs->dev.sync(fs->dev.ctx) : 0; }

static int write_jheader(mosfs* fs) {
    mosfs_jheader* h = (mosfs_jheader*)balloc_buf(fs);
    if (!h) return -MOS_ENOMEM;
    memset(h, 0, BS);
    memcpy(h->magic, MOSFS_JHEADER_MAGIC, 8);
    h->seq = fs->jseq;
    h->blocks = fs->sb.journal_blocks;
    int r = fs->dev.write(fs->dev.ctx, fs->sb.journal_start, h);
    bfree_buf(fs, h);
    return r;
}

/* All home blocks durable -> the log can start over. */
static int checkpoint(mosfs* fs) {
    int r = dev_sync(fs);
    if (r) return r;
    if (fs->freed) { /* frees are durable now: those blocks may be reused */
        memset(fs->freed, 0, (fs->sb.total_blocks + 7) / 8);
        fs->freed_count = 0;
    }
    if (fs->jpos == 0) return 0;
    fs->jpos = 0;
    fs->checkpoints++;
    return write_jheader(fs);
}

/* Write the transaction to the log, then to the home locations. */
static int tx_commit(mosfs* fs) {
    mosfs_tx* tx = &fs->tx;
    if (!tx->count) return 0;
    uint32_t need = tx->count + 2, cap = fs->sb.journal_blocks - 1;
    int r = 0;
    if (fs->jpos + need > cap && (r = checkpoint(fs))) return r;
    mosfs_jdesc* d = (mosfs_jdesc*)balloc_buf(fs);
    if (!d) return -MOS_ENOMEM;
    memset(d, 0, BS);
    memcpy(d->magic, MOSFS_JDESC_MAGIC, 8);
    d->seq = fs->jseq;
    d->count = tx->count;
    uint32_t crc = 0;
    for (uint32_t i = 0; i < tx->count; i++) {
        d->tags[i] = tx->blocks[i];
        crc = crc32_update(crc, tx->data + (size_t)i * BS, BS);
    }
    d->data_crc = crc;
    uint32_t log = fs->sb.journal_start + 1 + fs->jpos;
    r = fs->dev.write(fs->dev.ctx, log, d);
    for (uint32_t i = 0; i < tx->count && !r; i++) r = fs->dev.write(fs->dev.ctx, log + 1 + i, tx->data + (size_t)i * BS);
    if (!r) {
        uint32_t dcrc = crc32_update(0, d, BS);
        mosfs_jcommit* c = (mosfs_jcommit*)d;
        memset(c, 0, BS);
        memcpy(c->magic, MOSFS_JCOMMIT_MAGIC, 8);
        c->seq = fs->jseq;
        c->count = tx->count;
        c->data_crc = crc;
        c->desc_crc = dcrc;
        r = fs->dev.write(fs->dev.ctx, log + 1 + tx->count, c);
    }
    bfree_buf(fs, d);
    /* home locations (a write-back device orders these after the commit block) */
    for (uint32_t i = 0; i < tx->count && !r; i++) r = fs->dev.write(fs->dev.ctx, tx->blocks[i], tx->data + (size_t)i * BS);
    if (r) return r;
    fs->jpos += need;
    fs->jseq++;
    fs->commits++;
    tx->count = 0;
    return 0;
}

static void tx_begin(mosfs* fs) {
    if (!fs->journal) return;
    if (fs->tx.depth++ == 0 && fs->sb.state == MOSFS_STATE_CLEAN && !fs->readonly) {
        fs->sb.state = MOSFS_STATE_DIRTY; /* modified since the last clean sync */
        write_super(fs);
    }
}

static int tx_end(mosfs* fs, int r) {
    if (!fs->journal) return r;
    if (--fs->tx.depth == 0) {
        int c = tx_commit(fs); /* also after errors: earlier steps are already applied */
        if (c && r >= 0) r = c;
    }
    return r;
}

/* Replay committed transactions (mount). Returns the number replayed or an error. */
static int journal_replay(mosfs* fs) {
    uint8_t* hb = (uint8_t*)balloc_buf(fs);
    mosfs_jdesc* d = (mosfs_jdesc*)balloc_buf(fs);
    uint8_t* blk = (uint8_t*)balloc_buf(fs);
    int r = (hb && d && blk) ? 0 : -MOS_ENOMEM;
    int replayed = 0;
    if (!r) r = fs->dev.read(fs->dev.ctx, fs->sb.journal_start, hb);
    mosfs_jheader* h = (mosfs_jheader*)hb;
    if (!r && memcmp(h->magic, MOSFS_JHEADER_MAGIC, 8)) r = -MOS_EINVAL;
    uint32_t cap = fs->sb.journal_blocks - 1, pos = 0;
    uint64_t seq = r ? 0 : h->seq;
    while (!r && pos + 2 <= cap) {
        uint32_t log = fs->sb.journal_start + 1 + pos;
        if (fs->dev.read(fs->dev.ctx, log, d)) break;
        if (memcmp(d->magic, MOSFS_JDESC_MAGIC, 8) || d->seq != seq || d->count == 0 ||
            d->count > MOSFS_JDESC_TAGS || pos + d->count + 2 > cap)
            break;
        uint32_t crc = 0, ok = 1;
        for (uint32_t i = 0; i < d->count && ok; i++) {
            if (fs->dev.read(fs->dev.ctx, log + 1 + i, blk) || d->tags[i] >= fs->sb.total_blocks) ok = 0;
            else crc = crc32_update(crc, blk, BS);
        }
        uint32_t dcrc = crc32_update(0, d, BS);
        mosfs_jcommit* c = (mosfs_jcommit*)blk;
        if (!ok || fs->dev.read(fs->dev.ctx, log + 1 + d->count, c) || memcmp(c->magic, MOSFS_JCOMMIT_MAGIC, 8) ||
            c->seq != seq || c->count != d->count || c->data_crc != crc || d->data_crc != crc || c->desc_crc != dcrc)
            break; /* torn or never committed: the log ends here */
        for (uint32_t i = 0; i < d->count && !r; i++) {
            r = fs->dev.read(fs->dev.ctx, log + 1 + i, blk);
            if (!r) r = fs->dev.write(fs->dev.ctx, d->tags[i], blk);
        }
        pos += d->count + 2;
        seq++;
        replayed++;
    }
    if (hb) bfree_buf(fs, hb);
    if (d) bfree_buf(fs, d);
    if (blk) bfree_buf(fs, blk);
    if (r) return r;
    fs->jseq = seq;
    fs->jpos = pos;
    return replayed;
}

/* ---------------------------------------------------------------- format */
int mosfs_format(const mosfs_dev* dev, uint32_t total, uint32_t inodes, const char* label) {
    return mosfs_format_ex(dev, total, inodes, label, 0);
}

int mosfs_format_ex(const mosfs_dev* dev, uint32_t total, uint32_t inodes, const char* label, int jblocks) {
    return mosfs_format_opts(dev, total, inodes, label, jblocks, MOSFS_FEATURE_EXTENTS);
}

int mosfs_format_opts(const mosfs_dev* dev, uint32_t total, uint32_t inodes, const char* label, int jblocks,
                      uint32_t features) {
    if (features & ~(uint32_t)MOSFS_FEATURE_EXTENTS) return -MOS_EINVAL;
    if (total < 64) return -MOS_EINVAL;
    if (jblocks == 0) {
        jblocks = total < 1024 ? (total >= 256 ? 64 : -1) : (int)(total / 64);
        if (jblocks > 2048) jblocks = 2048;
        if (jblocks > 0 && jblocks < 64) jblocks = 64;
    }
    if (jblocks > 0 && jblocks < 8) return -MOS_EINVAL;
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
    sb->features = features;
    if (jblocks > 0) {
        sb->features |= MOSFS_FEATURE_JOURNAL;
        sb->journal_start = sb->data_start;
        sb->journal_blocks = (uint32_t)jblocks;
        sb->data_start += (uint32_t)jblocks;
    }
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
    if (r == 0 && jblocks > 0) { /* journal header: empty log, sequence 1 */
        mosfs_jheader* h = (mosfs_jheader*)buf;
        memset(h, 0, BS);
        memcpy(h->magic, MOSFS_JHEADER_MAGIC, 8);
        h->seq = 1;
        h->blocks = (uint32_t)jblocks;
        r = dev->write(dev->ctx, sb->journal_start, h);
    }
    dev->free(buf);
    sb->free_blocks = total - used;
    sb->free_inodes = inodes - 2;
    if (r == 0) r = dev->write(dev->ctx, 0, sb);
    return r;
}

/* ---------------------------------------------------------------- mount */
static void release(mosfs* fs) {
    if (fs->tx.blocks) fs->dev.free(fs->tx.blocks);
    if (fs->tx.data) fs->dev.free(fs->tx.data);
    if (fs->freed) fs->dev.free(fs->freed);
    fs->tx.blocks = 0;
    fs->tx.data = 0;
    fs->freed = 0;
}

int mosfs_mount(mosfs* fs, const mosfs_dev* dev) {
    memset(fs, 0, sizeof *fs);
    fs->dev = *dev;
    int r = rd(fs, 0, &fs->sb);
    if (r) return r;
    mosfs_super* sb = &fs->sb;
    if (memcmp(sb->magic, MOSFS_MAGIC, 8) || sb->version != MOSFS_VERSION || sb->block_size != BS) return -MOS_EINVAL;
    if (sb->data_start >= sb->total_blocks || sb->root_inode != MOSFS_ROOT_INO) return -MOS_EINVAL;
    if (sb->features & ~(uint32_t)(MOSFS_FEATURE_JOURNAL | MOSFS_FEATURE_EXTENTS)) return -MOS_EINVAL; /* unknown */
    if (sb->features & MOSFS_FEATURE_JOURNAL) {
        if (sb->journal_blocks < 8 || sb->journal_start <= sb->inode_table_start ||
            sb->journal_start + sb->journal_blocks > sb->data_start)
            return -MOS_EINVAL;
        int n = journal_replay(fs);
        if (n < 0) return n;
        fs->replayed = (uint64_t)n;
        if (n > 0) { /* the superblock may have been replayed */
            if ((r = dev_sync(fs)) || (r = fs->dev.read(fs->dev.ctx, 0, &fs->sb))) return r;
        }
        fs->journal = 1;
        fs->tx.max = sb->journal_blocks - 3 < 128 ? sb->journal_blocks - 3 : 128;
        fs->tx.blocks = (uint32_t*)dev->alloc(fs->tx.max * sizeof(uint32_t));
        fs->tx.data = (uint8_t*)dev->alloc((size_t)fs->tx.max * BS);
        if (dev->sync) fs->freed = (uint8_t*)dev->alloc((sb->total_blocks + 7) / 8);
        if (!fs->tx.blocks || !fs->tx.data || (dev->sync && !fs->freed)) {
            release(fs);
            return -MOS_ENOMEM;
        }
        if (fs->freed) memset(fs->freed, 0, (sb->total_blocks + 7) / 8);
        fs->jpos = 1; /* force the checkpoint below to rewrite the header */
        if ((r = checkpoint(fs))) { release(fs); return r; }
    }
    fs->block_hint = sb->data_start;
    fs->inode_hint = 2;
    tx_begin(fs);
    sb->mount_count++;
    sb->last_mount = now(fs);
    sb->state = MOSFS_STATE_DIRTY;
    r = tx_end(fs, write_super(fs));
    if (r) release(fs);
    return r;
}

int mosfs_sync(mosfs* fs, int mark_clean) {
    int r = 0;
    if (mark_clean && fs->sb.state != MOSFS_STATE_CLEAN) {
        tx_begin(fs);
        fs->sb.state = MOSFS_STATE_CLEAN;
        r = tx_end(fs, write_super(fs));
    }
    if (fs->journal) {
        int c = checkpoint(fs);
        if (!r) r = c;
        if (!r) r = dev_sync(fs); /* the reset header too */
    } else if (!r) {
        r = dev_sync(fs);
    }
    return r;
}

int mosfs_unmount(mosfs* fs) {
    int r = mosfs_sync(fs, 1);
    release(fs);
    fs->journal = 0;
    return r;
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
static int bitmap_alloc(mosfs* fs, uint32_t start, uint32_t nblocks, uint32_t limit, uint32_t* hint, uint32_t* out,
                        const uint8_t* skip) {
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
                if (!(buf[bit / 8] & (1u << (bit % 8))) && !(skip && (skip[n / 8] >> (n % 8) & 1))) {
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

static int free_block(mosfs* fs, uint32_t b);

/* Allocation modes for bmap()/map_tree() and alloc_block() */
enum { ALLOC_NONE = 0, ALLOC_DATA = 1, ALLOC_META = 2, ALLOC_DATA_NOZERO = 3 };

/* Allocate a block, searching from *hint (which moves past it). */
static int alloc_block_at(mosfs* fs, uint32_t* out, int mode, uint32_t* hint) {
    if (fs->sb.free_blocks == 0) return -MOS_ENOSPC;
    int r = bitmap_alloc(fs, fs->sb.block_bitmap_start, fs->sb.block_bitmap_blocks, fs->sb.total_blocks,
                         hint, out, fs->freed);
    if (r == -MOS_ENOSPC && fs->freed_count) {
        /* only blocks freed by not-yet-durable transactions are left: make them durable.
         * (Inside a transaction: commit what we have first, so the frees reach the log.) */
        if (fs->tx.depth && (r = tx_commit(fs))) return r;
        if ((r = checkpoint(fs))) return r;
        r = bitmap_alloc(fs, fs->sb.block_bitmap_start, fs->sb.block_bitmap_blocks, fs->sb.total_blocks,
                         hint, out, fs->freed);
    }
    if (r) return r;
    fs->sb.free_blocks--;
    if (mode == ALLOC_DATA_NOZERO) return 0; /* the caller overwrites the whole block */
    uint8_t* z = (uint8_t*)balloc_buf(fs);
    if (!z) { /* give the block back rather than leak it */
        free_block(fs, *out);
        return -MOS_ENOMEM;
    }
    memset(z, 0, BS);
    r = mode == ALLOC_META ? wr(fs, *out, z) : wr_data(fs, *out, z);
    bfree_buf(fs, z);
    return r;
}

static int alloc_block(mosfs* fs, uint32_t* out, int mode) { return alloc_block_at(fs, out, mode, &fs->block_hint); }

static int free_block(mosfs* fs, uint32_t b) {
    if (b < fs->sb.data_start || b >= fs->sb.total_blocks) return -MOS_EIO;
    int r = bitmap_set(fs, fs->sb.block_bitmap_start, b, 0);
    if (r < 0) return r;
    if (r == 0) fs->sb.free_blocks++;
    if (r == 0 && fs->freed && !(fs->freed[b / 8] >> (b % 8) & 1)) {
        fs->freed[b / 8] |= (uint8_t)(1u << (b % 8));
        fs->freed_count++;
    }
    if (b < fs->block_hint) fs->block_hint = b;
    return 0;
}

static int alloc_inode(mosfs* fs, uint32_t* out) {
    if (fs->sb.free_inodes == 0) return -MOS_ENOSPC;
    int r = bitmap_alloc(fs, fs->sb.inode_bitmap_start, fs->sb.inode_bitmap_blocks, fs->sb.inode_count,
                         &fs->inode_hint, out, 0);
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

/* Quota accounting: blocks and inodes are charged to the owner of the inode. */
static int q_hook(mosfs* fs, uint32_t uid, int32_t blocks, int32_t inodes, int mode) {
    return fs->quota ? fs->quota(fs->qctx, uid, blocks, inodes, mode) : 0;
}

/* Allocate a block for ino and count it; qmode MOSFS_Q_FORCE for blocks that must not fail
 * on the quota (they are needed to finish a change already under way). */
static int ino_alloc(mosfs* fs, mosfs_inode* ino, uint32_t* out, int mode, uint32_t* hint, int qmode) {
    int r = q_hook(fs, ino->uid, 1, 0, qmode);
    if (r) return r;
    if ((r = alloc_block_at(fs, out, mode, hint))) {
        q_hook(fs, ino->uid, -1, 0, MOSFS_Q_FORCE);
        return r;
    }
    ino->blocks++;
    return 0;
}

static int ino_free(mosfs* fs, mosfs_inode* ino, uint32_t b) {
    int r = free_block(fs, b);
    if (ino->blocks) ino->blocks--;
    q_hook(fs, ino->uid, -1, 0, MOSFS_Q_FORCE);
    return r;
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

static int write_inode(mosfs* fs, uint32_t ino, const mosfs_inode* in);
int mosfs_write_inode(mosfs* fs, uint32_t ino, const mosfs_inode* in) {
    tx_begin(fs);
    return tx_end(fs, write_inode(fs, ino, in));
}

static int write_inode(mosfs* fs, uint32_t ino, const mosfs_inode* in) {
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
        /* tables are metadata */
        int r = ino_alloc(fs, ino, slot, depth > 0 ? ALLOC_META : alloc, &fs->block_hint, MOSFS_Q_ENFORCE);
        if (r) return r;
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

/* ---------------------------------------------------------------- extent trees */
/* Files with MOSFS_INODE_EXTENTS map their blocks with an extent tree whose root fills the
 * inode's 15 block pointers (see mosfs.h). Nodes are handled in one-block heap buffers: the
 * root is copied in and out of the inode, other nodes are metadata blocks. The key of an
 * index entry is at most the first file block of its subtree, and the subtree holds only
 * blocks below the next entry's key; entry 0 also takes anything below its key. */
typedef struct {
    mosfs_ext_header h;
    mosfs_extent e[MOSFS_EXT_PER_BLOCK];
} ext_node;

#define EXT_MAX_DEPTH 4 /* levels below the root, at most */
#define EXT_ROOT_BYTES (sizeof(mosfs_ext_header) + MOSFS_EXT_ROOT * sizeof(mosfs_extent))
_Static_assert(sizeof(ext_node) <= MOSFS_BLOCK_SIZE, "extent node larger than a block");
_Static_assert(EXT_ROOT_BYTES == (MOSFS_DIRECT + 3) * sizeof(uint32_t), "extent root must fill the pointers");

static int is_ext(const mosfs_inode* ino) { return (ino->flags & MOSFS_INODE_EXTENTS) != 0; }
static uint8_t* ext_root_area(mosfs_inode* ino) { return (uint8_t*)ino + offsetof(mosfs_inode, direct); }
static void ext_root_load(const mosfs_inode* ino, ext_node* n) {
    memcpy(n, (const uint8_t*)ino + offsetof(mosfs_inode, direct), EXT_ROOT_BYTES);
}
static void ext_root_store(mosfs_inode* ino, const ext_node* n) { memcpy(ext_root_area(ino), n, EXT_ROOT_BYTES); }

static void ext_init_root(mosfs_inode* ino) {
    mosfs_ext_header h = {MOSFS_EXT_MAGIC, 0, MOSFS_EXT_ROOT, 0, 0};
    memset(ext_root_area(ino), 0, EXT_ROOT_BYTES);
    memcpy(ext_root_area(ino), &h, sizeof h);
    ino->flags |= MOSFS_INODE_EXTENTS;
}

static int ext_root_ok(const ext_node* n) {
    return n->h.magic == MOSFS_EXT_MAGIC && n->h.max == MOSFS_EXT_ROOT && n->h.count <= MOSFS_EXT_ROOT &&
           n->h.depth <= EXT_MAX_DEPTH;
}

static int ext_read_node(mosfs* fs, uint32_t b, ext_node* n, uint16_t depth) {
    if (b < fs->sb.data_start || b >= fs->sb.total_blocks) return -MOS_EIO;
    int r = rd(fs, b, n);
    if (r) return r;
    if (n->h.magic != MOSFS_EXT_MAGIC || n->h.depth != depth || n->h.max != MOSFS_EXT_PER_BLOCK ||
        n->h.count > MOSFS_EXT_PER_BLOCK)
        return -MOS_EIO;
    return 0;
}

static int ext_child(const ext_node* n, uint32_t fb) {
    int i = 0;
    while (i + 1 < n->h.count && n->e[i + 1].lblock <= fb) i++;
    return i;
}

/* Disk block of file block fb (0: a hole) and how many blocks from fb on follow it on disk
 * (in a hole: how many blocks until the next mapping, or a large number). */
static int ext_lookup(mosfs* fs, const mosfs_inode* ino, uint32_t fb, uint32_t* pb, uint32_t* run) {
    ext_node* n = (ext_node*)balloc_buf(fs);
    if (!n) return -MOS_ENOMEM;
    ext_root_load(ino, n);
    int r = ext_root_ok(n) ? 0 : -MOS_EIO;
    uint32_t next = 0xFFFFFFFF;   /* where the subtree we are in ends */
    while (!r && n->h.depth > 0 && n->h.count) {
        int i = ext_child(n, fb);
        if (i + 1 < n->h.count && n->e[i + 1].lblock < next) next = n->e[i + 1].lblock;
        r = ext_read_node(fs, n->e[i].pblock, n, (uint16_t)(n->h.depth - 1));
    }
    *pb = 0;
    *run = next > fb ? next - fb : 1;
    if (!r && n->h.depth == 0) {
        for (int i = 0; i < n->h.count; i++) {
            const mosfs_extent* e = &n->e[i];
            if (fb < e->lblock) {
                if (e->lblock - fb < *run) *run = e->lblock - fb;
                break;
            }
            if (fb - e->lblock < e->len) {
                *pb = e->pblock + (fb - e->lblock);
                *run = e->len - (fb - e->lblock);
                break;
            }
        }
    }
    bfree_buf(fs, n);
    return r;
}

static void ext_insert_at(ext_node* n, int i, const mosfs_extent* x) {
    memmove(&n->e[i + 1], &n->e[i], (size_t)(n->h.count - i) * sizeof(mosfs_extent));
    n->e[i] = *x;
    n->h.count++;
}

static void ext_remove_at(ext_node* n, int i) {
    memmove(&n->e[i], &n->e[i + 1], (size_t)(n->h.count - i - 1) * sizeof(mosfs_extent));
    n->h.count--;
}

/* Add the one-block mapping fb -> pb to a leaf, merged into a neighbour when it continues
 * one. Returns 0, or -1 if a new entry is needed and the leaf is full. */
static int ext_leaf_add(ext_node* n, uint32_t fb, uint32_t pb) {
    int i = 0;
    while (i < n->h.count && n->e[i].lblock < fb) i++;
    mosfs_extent* prev = i > 0 ? &n->e[i - 1] : 0;
    mosfs_extent* next = i < n->h.count ? &n->e[i] : 0;
    int join_prev = prev && prev->lblock + prev->len == fb && prev->pblock + prev->len == pb;
    int join_next = next && next->lblock == fb + 1 && next->pblock == pb + 1;
    if (join_prev && join_next) {
        prev->len += 1 + next->len;
        ext_remove_at(n, i);
    } else if (join_prev) {
        prev->len++;
    } else if (join_next) {
        next->lblock--;
        next->pblock--;
        next->len++;
    } else {
        if (n->h.count >= n->h.max) return -1;
        mosfs_extent x = {fb, pb, 1};
        ext_insert_at(n, i, &x);
    }
    return 0;
}

/* Split the full node n: its upper half moves to the new block *nb (buffer s). */
static int ext_split(mosfs* fs, mosfs_inode* ino, ext_node* n, ext_node* s, uint32_t* nb) {
    int r = ino_alloc(fs, ino, nb, ALLOC_META, &fs->block_hint, MOSFS_Q_FORCE);
    if (r) return r;
    memset(s, 0, BS);
    s->h = n->h;
    s->h.max = MOSFS_EXT_PER_BLOCK;
    int half = n->h.count / 2;
    s->h.count = (uint16_t)(n->h.count - half);
    memcpy(s->e, &n->e[half], s->h.count * sizeof(mosfs_extent));
    n->h.count = (uint16_t)half;
    return 0;
}

/* Insert fb -> pb into the subtree of n, which is stored in block nb (0: n is the root,
 * stored by the caller). If n has to split, its upper half goes to a new block, returned
 * in *split with its first key in *split_key. */
static int ext_insert(mosfs* fs, mosfs_inode* ino, ext_node* n, uint32_t nb, uint32_t fb, uint32_t pb,
                      uint32_t* split, uint32_t* split_key) {
    *split = 0;
    int r = 0, changed = 1;
    ext_node* s = 0;
    if (n->h.depth == 0) {
        if (ext_leaf_add(n, fb, pb) < 0) {
            if (!(s = (ext_node*)balloc_buf(fs))) return -MOS_ENOMEM;
            r = ext_split(fs, ino, n, s, split);
            if (!r) {
                ext_leaf_add(fb >= s->e[0].lblock ? s : n, fb, pb);   /* both halves have room */
                *split_key = s->e[0].lblock;
                r = wr(fs, *split, s);
            }
        }
    } else {
        int i = ext_child(n, fb);
        ext_node* c = (ext_node*)balloc_buf(fs);
        if (!c) return -MOS_ENOMEM;
        uint32_t cb = n->e[i].pblock, cs = 0, ck = 0;
        r = ext_read_node(fs, cb, c, (uint16_t)(n->h.depth - 1));
        if (!r) r = ext_insert(fs, ino, c, cb, fb, pb, &cs, &ck);
        bfree_buf(fs, c);
        if (r) return r;
        changed = 0;
        if (fb < n->e[i].lblock) {   /* only entry 0 can be below fb's key */
            n->e[i].lblock = fb;
            changed = 1;
        }
        if (cs) {
            mosfs_extent x = {ck, cs, 0};
            changed = 1;
            if (n->h.count < n->h.max) {
                ext_insert_at(n, i + 1, &x);
            } else {
                if (!(s = (ext_node*)balloc_buf(fs))) return -MOS_ENOMEM;
                int half = n->h.count / 2;
                r = ext_split(fs, ino, n, s, split);
                if (!r) {
                    if (i + 1 >= half) ext_insert_at(s, i + 1 - half, &x);
                    else ext_insert_at(n, i + 1, &x);
                    *split_key = s->e[0].lblock;
                    r = wr(fs, *split, s);
                }
            }
        }
    }
    if (s) bfree_buf(fs, s);
    if (!r && nb && changed) r = wr(fs, nb, n);
    return r;
}

static int ext_map(mosfs* fs, mosfs_inode* ino, uint32_t fb, int alloc, uint32_t* out) {
    uint32_t run;
    int r = ext_lookup(fs, ino, fb, out, &run);
    if (r || *out || !alloc) return r;
    ext_node* root = (ext_node*)balloc_buf(fs);
    if (!root) return -MOS_ENOMEM;
    ext_root_load(ino, root);
    /* room for the data block, a split at every level and a new root child, so a full
     * disk fails before the tree changes */
    if (fs->sb.free_blocks < (uint32_t)root->h.depth + 3) r = -MOS_ENOSPC;
    else if (root->h.depth >= EXT_MAX_DEPTH && root->h.count >= MOSFS_EXT_ROOT) r = -MOS_EFBIG;
    if (!r) {
        /* put the block right after the previous one, so the file grows as one extent */
        uint32_t goal = fs->block_hint, prev = 0;
        if (fb && !ext_lookup(fs, ino, fb - 1, &prev, &run) && prev) goal = prev + 1;
        r = ino_alloc(fs, ino, out, alloc, &goal, MOSFS_Q_ENFORCE);
    }
    if (r) {
        bfree_buf(fs, root);
        return r;
    }
    uint32_t s, k;
    r = ext_insert(fs, ino, root, 0, fb, *out, &s, &k);
    if (!r && s) {
        /* the root split: its lower half moves to a block too and the tree grows a level */
        ext_node* c = (ext_node*)balloc_buf(fs);
        uint32_t cb;
        r = c ? ino_alloc(fs, ino, &cb, ALLOC_META, &fs->block_hint, MOSFS_Q_FORCE) : -MOS_ENOMEM;
        if (!r) {
            memset(c, 0, BS);
            c->h = root->h;
            c->h.max = MOSFS_EXT_PER_BLOCK;
            memcpy(c->e, root->e, root->h.count * sizeof(mosfs_extent));
            r = wr(fs, cb, c);
            mosfs_extent lo = {0, cb, 0}, hi = {k, s, 0};
            root->h.depth++;
            root->h.count = 2;
            root->e[0] = lo;
            root->e[1] = hi;
        }
        if (c) bfree_buf(fs, c);
    }
    if (!r) ext_root_store(ino, root);
    bfree_buf(fs, root);
    return r;
}

/* Free the mappings of file blocks >= keep in the subtree of n (stored in block nb; 0: the
 * root, stored by the caller). Empty child nodes are freed. */
static int ext_trim(mosfs* fs, mosfs_inode* ino, ext_node* n, uint32_t nb, uint32_t keep) {
    int r = 0, changed = 0;
    for (int i = n->h.count - 1; i >= 0 && !r; i--) {
        mosfs_extent* e = &n->e[i];
        if (n->h.depth == 0) {
            if (e->lblock + e->len <= keep) break;   /* this and all before end below keep */
            uint32_t from = e->lblock >= keep ? 0 : keep - e->lblock;
            for (uint32_t j = from; j < e->len && !r; j++) {
                r = ino_free(fs, ino, e->pblock + j);
            }
            if (from == 0) ext_remove_at(n, i);
            else e->len = from;
            changed = 1;
            continue;
        }
        if (i + 1 < n->h.count && n->e[i + 1].lblock <= keep) break;   /* subtree ends below keep */
        uint32_t key = e->lblock, cb = e->pblock;
        ext_node* c = (ext_node*)balloc_buf(fs);
        if (!c) return -MOS_ENOMEM;
        r = ext_read_node(fs, cb, c, (uint16_t)(n->h.depth - 1));
        if (!r) r = ext_trim(fs, ino, c, cb, keep);
        if (!r && c->h.count == 0) {
            r = ino_free(fs, ino, cb);
            ext_remove_at(n, i);
            changed = 1;
        }
        bfree_buf(fs, c);
        if (key < keep) break;   /* the subtrees before this one end below keep */
    }
    if (!r && nb && changed) r = wr(fs, nb, n);
    return r;
}

static int ext_truncate(mosfs* fs, mosfs_inode* ino, uint32_t keep) {
    ext_node* root = (ext_node*)balloc_buf(fs);
    ext_node* c = (ext_node*)balloc_buf(fs);
    int r = root && c ? 0 : -MOS_ENOMEM;
    if (!r) {
        ext_root_load(ino, root);
        r = ext_root_ok(root) ? ext_trim(fs, ino, root, 0, keep) : -MOS_EIO;
    }
    /* shrink the tree while the root's only child fits in the root */
    while (!r && root->h.depth > 0 && root->h.count <= 1) {
        if (root->h.count == 0) {
            root->h.depth = 0;
            break;
        }
        uint32_t cb = root->e[0].pblock;
        if ((r = ext_read_node(fs, cb, c, (uint16_t)(root->h.depth - 1)))) break;
        if (c->h.count > MOSFS_EXT_ROOT) break;
        memcpy(root->e, c->e, c->h.count * sizeof(mosfs_extent));
        root->h.count = c->h.count;
        root->h.depth = c->h.depth;
        r = ino_free(fs, ino, cb);
    }
    if (!r) ext_root_store(ino, root);
    if (root) bfree_buf(fs, root);
    if (c) bfree_buf(fs, c);
    return r;
}

static int bmap(mosfs* fs, mosfs_inode* ino, uint32_t fb, int alloc, uint32_t* out) {
    if (is_ext(ino)) return ext_map(fs, ino, fb, alloc, out);
    if (fb < MOSFS_DIRECT) return map_tree(fs, ino, &ino->direct[fb], 0, 0, alloc, out);
    fb -= MOSFS_DIRECT;
    if (fb < PPB) return map_tree(fs, ino, &ino->indirect, 1, fb, alloc, out);
    fb -= PPB;
    if (fb < PPB * PPB) return map_tree(fs, ino, &ino->dindirect, 2, fb, alloc, out);
    fb -= PPB * PPB;
    if ((uint64_t)fb < (uint64_t)PPB * PPB * PPB) return map_tree(fs, ino, &ino->tindirect, 3, fb, alloc, out);
    return -MOS_EFBIG;
}

int mosfs_bmap(mosfs* fs, mosfs_inode* in, uint32_t fb, uint32_t* block) {
    *block = 0;
    return bmap(fs, in, fb, 0, block);
}

/* Free all blocks of the subtree with file-block index >= keep (relative to subtree start). */
static int free_tree(mosfs* fs, mosfs_inode* ino, uint32_t* slot, int depth, uint64_t keep) {
    if (*slot == 0) return 0;
    if (depth == 0) {
        if (keep > 0) return 0;
        int r = ino_free(fs, ino, *slot);
        *slot = 0;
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
            r = ino_free(fs, ino, *slot);
            *slot = 0;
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
    if (is_ext(ino)) {
        r = ext_truncate(fs, ino, keep > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)keep);
    } else {
        for (uint32_t i = 0; i < MOSFS_DIRECT && !r; i++)
            if (i >= keep) r = free_tree(fs, ino, &ino->direct[i], 0, 0);
        uint64_t base = MOSFS_DIRECT;
        if (!r) r = free_tree(fs, ino, &ino->indirect, 1, keep > base ? keep - base : 0);
        base += PPB;
        if (!r) r = free_tree(fs, ino, &ino->dindirect, 2, keep > base ? keep - base : 0);
        base += (uint64_t)PPB * PPB;
        if (!r) r = free_tree(fs, ino, &ino->tindirect, 3, keep > base ? keep - base : 0);
    }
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
                r = wr_data(fs, pb, b);
            }
            bfree_buf(fs, b);
        }
    }
    if (!r) ino->size = size;
    return r;
}

/* ---------------------------------------------------------------- file data */
#define RA_WINDOW 32   /* blocks read ahead of a sequential reader */
#define RA_MAX 64      /* largest read-ahead request, in blocks */

/* Ask the device to fetch the disk blocks behind file blocks [from, to) in contiguous runs. */
static void readahead(mosfs* fs, mosfs_inode* ino, uint32_t from, uint32_t to) {
    uint32_t start = 0, count = 0;
    for (uint32_t fb = from; fb < to;) {
        uint32_t pb, run = 1;
        if (is_ext(ino) ? ext_lookup(fs, ino, fb, &pb, &run) : bmap(fs, ino, fb, 0, &pb)) break;
        if (run > to - fb) run = to - fb;
        if (count && (!pb || pb != start + count)) {
            fs->dev.readahead(fs->dev.ctx, start, count);
            count = 0;
        }
        if (pb) {
            if (!count) start = pb;
            count += run;
        }
        fb += run;
    }
    if (count) fs->dev.readahead(fs->dev.ctx, start, count);
}

int64_t mosfs_read(mosfs* fs, uint32_t ino_n, uint64_t off, void* buf, size_t n) {
    mosfs_inode ino;
    int r = mosfs_read_inode(fs, ino_n, &ino);
    if (r) return r;
    if (off >= ino.size || off >= MAX_BYTES) return 0;
    if (n > ino.size - off) n = (size_t)(ino.size - off);
    /* read-ahead: fetch the blocks of this read in large requests and, for a sequential
     * reader, a window beyond them, asked for again when the reader is half way through */
    uint32_t want = 0;
    if (fs->dev.readahead && n && (ino.mode & MOSFS_TYPE_MASK) == MOSFS_TYPE_FILE) {
        uint32_t first = (uint32_t)(off / BS), last = (uint32_t)((off + n - 1) / BS);
        uint32_t nblocks = (uint32_t)((ino.size + BS - 1) / BS);
        int cont = fs->ra_ino == ino_n && fs->ra_next == first, seq = cont || off == 0;
        if (!cont || fs->ra_until < first || fs->ra_until > nblocks) fs->ra_until = first;
        want = last + 1 + (seq ? RA_WINDOW : 0);
        if (want > nblocks) want = nblocks;
        fs->ra_ino = ino_n;
        fs->ra_next = last + 1;
    }
    uint8_t* blk = (uint8_t*)balloc_buf(fs);
    if (!blk) return -MOS_ENOMEM;
    size_t done = 0;
    while (done < n) {
        uint32_t fb = (uint32_t)((off + done) / BS), pb;
        uint32_t bo = (uint32_t)((off + done) % BS);
        size_t c = BS - bo < n - done ? BS - bo : n - done;
        if (fs->ra_until < want && fs->ra_until - fb < RA_WINDOW / 2) {
            uint32_t to = want - fs->ra_until > RA_MAX ? fs->ra_until + RA_MAX : want;
            if (to - fs->ra_until > 1) readahead(fs, &ino, fs->ra_until, to);   /* one block: just read it */
            fs->ra_until = to;
        }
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

static int64_t do_write(mosfs* fs, uint32_t ino_n, uint64_t off, const void* buf, size_t n);
int64_t mosfs_write(mosfs* fs, uint32_t ino_n, uint64_t off, const void* buf, size_t n) {
    tx_begin(fs);
    int64_t r = do_write(fs, ino_n, off, buf, n);
    int c = tx_end(fs, 0);
    return r >= 0 && c < 0 ? c : r;
}

static int64_t do_write(mosfs* fs, uint32_t ino_n, uint64_t off, const void* buf, size_t n) {
    /* file block numbers are 32-bit: refuse offsets past the largest file, not wrap */
    if (off >= MAX_BYTES) return n ? -MOS_EFBIG : 0;
    if (n > MAX_BYTES - off) n = (size_t)(MAX_BYTES - off);
    mosfs_inode ino;
    int r = mosfs_read_inode(fs, ino_n, &ino);
    if (r) return r;
    int is_dir = (ino.mode & MOSFS_TYPE_MASK) == MOSFS_TYPE_DIR;
    uint8_t* blk = (uint8_t*)balloc_buf(fs);
    if (!blk) return -MOS_ENOMEM;
    size_t done = 0;
    while (done < n) {
        uint32_t fb = (uint32_t)((off + done) / BS), pb;
        uint32_t bo = (uint32_t)((off + done) % BS);
        size_t c = BS - bo < n - done ? BS - bo : n - done;
        int full = bo == 0 && c == BS;
        r = bmap(fs, &ino, fb, is_dir ? ALLOC_META : full ? ALLOC_DATA_NOZERO : ALLOC_DATA, &pb);
        if (r) break;
        if (full) {
            r = is_dir ? wr(fs, pb, (const uint8_t*)buf + done) : wr_data(fs, pb, (const uint8_t*)buf + done);
        } else {
            r = rd(fs, pb, blk);
            if (!r) {
                memcpy(blk + bo, (const uint8_t*)buf + done, c);
                r = is_dir ? wr(fs, pb, blk) : wr_data(fs, pb, blk);
            }
        }
        if (r) break;
        done += c;
        if (off + done > ino.size) ino.size = off + done;
    }
    bfree_buf(fs, blk);
    ino.mtime = now(fs);
    int r2 = write_inode(fs, ino_n, &ino);
    write_super(fs);
    if (done) return (int64_t)done;
    return r ? r : r2;
}

static int do_truncate(mosfs* fs, uint32_t ino_n, uint64_t size);
int mosfs_truncate(mosfs* fs, uint32_t ino_n, uint64_t size) {
    tx_begin(fs);
    return tx_end(fs, do_truncate(fs, ino_n, size));
}

static int do_truncate(mosfs* fs, uint32_t ino_n, uint64_t size) {
    mosfs_inode ino;
    int r = mosfs_read_inode(fs, ino_n, &ino);
    if (r) return r;
    if ((ino.mode & MOSFS_TYPE_MASK) == MOSFS_TYPE_DIR) return -MOS_EISDIR;
    if (size > MAX_BYTES) return -MOS_EFBIG;
    if (size < ino.size) r = truncate_inode(fs, &ino, size);
    else ino.size = size; /* growth creates a hole */
    ino.mtime = now(fs);
    if (!r) r = write_inode(fs, ino_n, &ino);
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
        if ((r = bmap(fs, &d, (uint32_t)(d.size / BS), ALLOC_META, &pb))) goto out;
        d.size += BS;
    }
    {
        uint32_t pb;
        if ((r = bmap(fs, &d, (uint32_t)(slot / BS), ALLOC_META, &pb))) goto out;
        if ((r = rd(fs, pb, ents))) goto out;
        ents[(slot % BS) / MOSFS_DIRENT_SIZE] = e;
        if ((r = wr(fs, pb, ents))) goto out;
    }
    d.mtime = now(fs);
    r = write_inode(fs, dir, &d);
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
    if (!r) r = write_inode(fs, dir, &d);
    return r;
}

/* Point the entry at pos (same name) at another inode. */
static int dir_set_at(mosfs* fs, uint32_t dir, uint64_t pos, uint32_t ino, uint8_t type) {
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
        mosfs_dirent* e = &ents[(pos % BS) / MOSFS_DIRENT_SIZE];
        e->inode = ino;
        e->type = type;
        r = wr(fs, pb, ents);
    }
    bfree_buf(fs, ents);
    d.mtime = now(fs);
    if (!r) r = write_inode(fs, dir, &d);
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

static int do_create(mosfs* fs, const char* path, uint16_t mode, uint32_t* out);
int mosfs_create(mosfs* fs, const char* path, uint16_t mode, uint32_t* out) {
    tx_begin(fs);
    return tx_end(fs, do_create(fs, path, mode, out));
}

static int do_create(mosfs* fs, const char* path, uint16_t mode, uint32_t* out) {
    uint32_t parent, existing;
    const char* name;
    size_t len;
    int r = lookup_parent(fs, path, &parent, &name, &len);
    if (r) return r;
    if (dir_find(fs, parent, name, len, &existing, 0) == 0) return -MOS_EEXIST;
    uint32_t ino, uid = fs->new_uid;
    if ((r = q_hook(fs, uid, 0, 1, MOSFS_Q_ENFORCE))) return r;
    if ((r = alloc_inode(fs, &ino))) {
        q_hook(fs, uid, 0, -1, MOSFS_Q_FORCE);
        return r;
    }
    mosfs_inode in;
    memset(&in, 0, sizeof in);
    in.mode = mode;
    in.uid = (uint16_t)uid;
    in.gid = (uint16_t)fs->new_gid;
    in.links = (mode & MOSFS_TYPE_MASK) == MOSFS_TYPE_DIR ? 2 : 1;
    in.mtime = in.ctime = in.atime = now(fs);
    if ((fs->sb.features & MOSFS_FEATURE_EXTENTS) && (mode & MOSFS_TYPE_MASK) == MOSFS_TYPE_FILE) ext_init_root(&in);
    if (!r) r = write_inode(fs, ino, &in);
    uint8_t type = (mode & MOSFS_TYPE_MASK) == MOSFS_TYPE_DIR ? MOS_FT_DIR : MOS_FT_FILE;
    if (!r) r = dir_add(fs, parent, name, len, ino, type);
    if (r) { /* leave no half-made inode behind (it would look like an orphan) */
        memset(&in, 0, sizeof in);
        write_inode(fs, ino, &in);
        free_inode(fs, ino);
        q_hook(fs, uid, 0, -1, MOSFS_Q_FORCE);
    } else if (out) {
        *out = ino;
    }
    write_super(fs);
    return r;
}

/* Drop one link of inode ino (its name is already gone). The last link frees it unless it
 * is open: then it stays as an orphan for mosfs_release(). */
/* ---------------------------------------------------------------- quotas */
int mosfs_quota_read(mosfs* fs, mosfs_quota_entry* out, int max) {
    uint32_t b = fs->sb.quota_block;
    if (!b) return 0;
    if (b < fs->sb.data_start || b >= fs->sb.total_blocks) return -MOS_EIO;
    mosfs_quota* q = (mosfs_quota*)balloc_buf(fs);
    if (!q) return -MOS_ENOMEM;
    int r = rd(fs, b, q);
    if (!r && (q->magic != MOSFS_QUOTA_MAGIC || q->count > MOSFS_QUOTA_MAX)) r = -MOS_EIO;
    if (!r && (int)q->count > max) r = -MOS_ERANGE;
    if (!r) {
        memcpy(out, q->e, q->count * sizeof q->e[0]);
        r = (int)q->count;
    }
    bfree_buf(fs, q);
    return r;
}

static int do_quota_write(mosfs* fs, const mosfs_quota_entry* e, int n) {
    if (n < 0 || n > MOSFS_QUOTA_MAX) return -MOS_EINVAL;
    int r = 0;
    if (n == 0) {
        if (fs->sb.quota_block) r = free_block(fs, fs->sb.quota_block);
        fs->sb.quota_block = 0;
        return r ? r : write_super(fs);
    }
    if (!fs->sb.quota_block) {
        uint32_t b;
        if ((r = alloc_block(fs, &b, ALLOC_DATA_NOZERO))) return r;
        fs->sb.quota_block = b;
    }
    mosfs_quota* q = (mosfs_quota*)balloc_buf(fs);
    if (!q) return -MOS_ENOMEM;
    memset(q, 0, BS);
    q->magic = MOSFS_QUOTA_MAGIC;
    q->count = (uint32_t)n;
    memcpy(q->e, e, (size_t)n * sizeof *e);
    r = wr(fs, fs->sb.quota_block, q); /* metadata: journaled with the superblock */
    bfree_buf(fs, q);
    return r ? r : write_super(fs);
}

int mosfs_quota_write(mosfs* fs, const mosfs_quota_entry* e, int n) {
    if (fs->readonly) return -MOS_EROFS;
    tx_begin(fs);
    return tx_end(fs, do_quota_write(fs, e, n));
}

int mosfs_scan_usage(mosfs* fs, void (*fn)(void* ctx, uint32_t uid, uint32_t blocks), void* ctx) {
    uint8_t* buf = (uint8_t*)balloc_buf(fs);
    if (!buf) return -MOS_ENOMEM;
    int r = 0;
    for (uint32_t i = 0; i < fs->sb.inode_table_blocks && !r; i++) {
        if ((r = rd(fs, fs->sb.inode_table_start + i, buf))) break;
        for (uint32_t k = 0; k < MOSFS_INODES_PER_BLOCK; k++) {
            uint32_t ino = i * MOSFS_INODES_PER_BLOCK + k;
            const mosfs_inode* in = (const mosfs_inode*)(buf + k * MOSFS_INODE_SIZE);
            if (ino == 0 || ino >= fs->sb.inode_count || in->mode == 0) continue;
            fn(ctx, in->uid, in->blocks);
        }
    }
    bfree_buf(fs, buf);
    return r;
}

/* ---------------------------------------------------------------- access control lists */
int mosfs_acl_read(mosfs* fs, const mosfs_inode* in, mosfs_acl_entry* out, int max) {
    if (!in->acl) return 0;
    if (in->acl < fs->sb.data_start || in->acl >= fs->sb.total_blocks) return -MOS_EIO;
    mosfs_acl* a = (mosfs_acl*)balloc_buf(fs);
    if (!a) return -MOS_ENOMEM;
    int r = rd(fs, in->acl, a);
    if (!r && (a->magic != MOSFS_ACL_MAGIC || a->count > MOSFS_ACL_MAX)) r = -MOS_EIO;
    if (!r && (int)a->count > max) r = -MOS_ERANGE;
    if (!r) {
        memcpy(out, a->e, a->count * sizeof a->e[0]);
        r = (int)a->count;
    }
    bfree_buf(fs, a);
    return r;
}

static int free_acl(mosfs* fs, mosfs_inode* in) {
    if (!in->acl) return 0;
    int r = ino_free(fs, in, in->acl);
    in->acl = 0;
    return r;
}

static int do_acl_write(mosfs* fs, uint32_t ino_n, uint16_t perm, const mosfs_acl_entry* e, int n) {
    if (n < 0 || n > MOSFS_ACL_MAX) return -MOS_EINVAL;
    mosfs_inode in;
    int r = mosfs_read_inode(fs, ino_n, &in);
    if (r) return r;
    if (in.mode == 0) return -MOS_ENOENT;
    if (n == 0) {
        r = free_acl(fs, &in);
    } else {
        if (!in.acl) {
            uint32_t b;
            if ((r = ino_alloc(fs, &in, &b, ALLOC_DATA_NOZERO, &fs->block_hint, MOSFS_Q_ENFORCE))) return r;
            in.acl = b;
        }
        mosfs_acl* a = (mosfs_acl*)balloc_buf(fs);
        if (!a) return -MOS_ENOMEM;
        memset(a, 0, BS);
        a->magic = MOSFS_ACL_MAGIC;
        a->count = (uint32_t)n;
        memcpy(a->e, e, (size_t)n * sizeof *e);
        r = wr(fs, in.acl, a); /* metadata: journaled with the inode */
        bfree_buf(fs, a);
    }
    if (r) return r;
    in.mode = (uint16_t)((in.mode & ~MOSFS_PERM_MASK) | (perm & MOSFS_PERM_MASK));
    in.ctime = now(fs);
    if ((r = write_inode(fs, ino_n, &in))) return r;
    return write_super(fs);
}

int mosfs_acl_write(mosfs* fs, uint32_t ino, uint16_t perm, const mosfs_acl_entry* e, int n) {
    tx_begin(fs);
    return tx_end(fs, do_acl_write(fs, ino, perm, e, n));
}

static int drop_link(mosfs* fs, uint32_t ino, mosfs_inode* in) {
    int is_dir = (in->mode & MOSFS_TYPE_MASK) == MOSFS_TYPE_DIR;
    if (in->links > 1 && !is_dir) {
        in->links--;
        return write_inode(fs, ino, in);
    }
    if (!is_dir && fs->dev.in_use && fs->dev.in_use(fs->dev.ctx, ino)) {
        in->links = 0;
        in->ctime = now(fs);
        return write_inode(fs, ino, in);
    }
    int r = truncate_inode(fs, in, 0);
    if (!r) r = free_acl(fs, in);
    q_hook(fs, in->uid, 0, -1, MOSFS_Q_FORCE);
    memset(in, 0, sizeof *in);
    if (!r) r = write_inode(fs, ino, in);
    if (!r) r = free_inode(fs, ino);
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
    r = drop_link(fs, ino, &in);
    write_super(fs);
    return r;
}

static int do_release(mosfs* fs, uint32_t ino) {
    mosfs_inode in;
    int r = mosfs_read_inode(fs, ino, &in);
    if (r || in.mode == 0 || in.links != 0) return r; /* free, or still has a name */
    r = truncate_inode(fs, &in, 0);
    if (!r) r = free_acl(fs, &in);
    q_hook(fs, in.uid, 0, -1, MOSFS_Q_FORCE);
    memset(&in, 0, sizeof in);
    if (!r) r = write_inode(fs, ino, &in);
    if (!r) r = free_inode(fs, ino);
    write_super(fs);
    return r;
}

int mosfs_release(mosfs* fs, uint32_t ino) {
    tx_begin(fs);
    return tx_end(fs, do_release(fs, ino));
}

int mosfs_reclaim_orphans(mosfs* fs) {
    uint8_t* buf = (uint8_t*)balloc_buf(fs);
    if (!buf) return -MOS_ENOMEM;
    int freed = 0, r = 0;
    uint32_t blocks = (fs->sb.inode_count + MOSFS_INODES_PER_BLOCK - 1) / MOSFS_INODES_PER_BLOCK;
    for (uint32_t b = 0; b < blocks && !r; b++) {
        if ((r = rd(fs, fs->sb.inode_table_start + b, buf))) break;
        for (uint32_t i = 0; i < MOSFS_INODES_PER_BLOCK; i++) {
            uint32_t ino = b * MOSFS_INODES_PER_BLOCK + i;
            if (ino == 0 || ino >= fs->sb.inode_count) continue;
            const mosfs_inode* in = (const mosfs_inode*)(buf + i * MOSFS_INODE_SIZE);
            if (in->mode == 0 || in->links != 0) continue;
            if ((r = mosfs_release(fs, ino))) break;
            freed++;
        }
    }
    bfree_buf(fs, buf);
    return r ? r : freed;
}

int mosfs_unlink(mosfs* fs, const char* path) {
    tx_begin(fs);
    return tx_end(fs, remove_common(fs, path, 0));
}
int mosfs_rmdir(mosfs* fs, const char* path) {
    tx_begin(fs);
    return tx_end(fs, remove_common(fs, path, 1));
}

static int do_rename(mosfs* fs, const char* from, const char* to);
int mosfs_rename(mosfs* fs, const char* from, const char* to) {
    tx_begin(fs);
    return tx_end(fs, do_rename(fs, from, to));
}

static int do_rename(mosfs* fs, const char* from, const char* to) {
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
    uint64_t dpos;
    if (dir_find(fs, dp, dn, dl, &dst, &dpos) == 0) {
        if (dst == ino) return 0;
        mosfs_inode di;
        if ((r = mosfs_read_inode(fs, dst, &di))) return r;
        int ddir = (di.mode & MOSFS_TYPE_MASK) == MOSFS_TYPE_DIR;
        if (ddir != is_dir) return ddir ? -MOS_EISDIR : -MOS_ENOTDIR;
        if (ddir) {
            r = dir_is_empty(fs, dst);
            if (r < 0) return r;
            if (!r) return -MOS_ENOTEMPTY;
        }
        /* Point the existing entry at the source: needs no space, so it cannot fail half-way
         * and leave neither name (the old code removed the target before adding the entry). */
        if ((r = dir_set_at(fs, dp, dpos, ino, is_dir ? MOS_FT_DIR : MOS_FT_FILE))) return r;
        if ((r = drop_link(fs, dst, &di))) return r;
        if ((r = dir_find(fs, sp, sn, sl, &ino, &spos))) return r;
        r = dir_remove_at(fs, sp, spos);
        write_super(fs);
        return r;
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

/* Check an extent tree node holding file blocks in [lo, hi) and mark what it maps. Returns
 * the blocks it accounts for (mapped data plus node blocks below it). */
static uint32_t walk_ext(checker* c, uint32_t ino, const ext_node* n, uint32_t lo, uint64_t hi) {
    uint32_t total = 0;
    uint64_t end = lo;   /* extents must be sorted and not overlap */
    for (int i = 0; i < n->h.count; i++) {
        const mosfs_extent* e = &n->e[i];
        if (n->h.depth == 0) {
            if (e->len == 0 || e->lblock < end || (uint64_t)e->lblock + e->len > hi) {
                problem(c, "inode %u: bad extent %u+%u", ino, e->lblock, e->len);
                continue;
            }
            end = (uint64_t)e->lblock + e->len;
            if (e->pblock < c->fs->sb.data_start || (uint64_t)e->pblock + e->len > c->fs->sb.total_blocks) {
                problem(c, "inode %u: extent %u+%u outside the volume", ino, e->pblock, e->len);
                continue;
            }
            for (uint32_t j = 0; j < e->len; j++) mark(c, ino, e->pblock + j);
            total += e->len;
            continue;
        }
        uint64_t next = i + 1 < n->h.count ? n->e[i + 1].lblock : hi;
        if (e->len != 0 || (i > 0 && e->lblock < end) || next > hi || (i + 1 < n->h.count && next <= e->lblock)) {
            problem(c, "inode %u: bad extent index entry %u", ino, e->lblock);
            continue;
        }
        end = e->lblock;
        mark(c, ino, e->pblock);
        total++;
        ext_node* child = (ext_node*)balloc_buf(c->fs);
        if (!child) continue;
        if (ext_read_node(c->fs, e->pblock, child, (uint16_t)(n->h.depth - 1)))
            problem(c, "inode %u: bad extent node %u", ino, e->pblock);
        else
            total += walk_ext(c, ino, child, i == 0 ? lo : e->lblock, next);
        bfree_buf(c->fs, child);
    }
    return total;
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
    uint32_t jb = (sb->features & MOSFS_FEATURE_JOURNAL) ? sb->journal_blocks : 0;
    if (sb->inode_table_start + sb->inode_table_blocks + jb != sb->data_start) problem(&c, "superblock: bad layout");
    c.used = (uint8_t*)fs->dev.alloc(sb->total_blocks);
    uint8_t* bm = (uint8_t*)balloc_buf(fs);
    if (!c.used || !bm) return -MOS_ENOMEM;
    if (jb) {
        if (fs->dev.read(fs->dev.ctx, sb->journal_start, bm) || memcmp(bm, MOSFS_JHEADER_MAGIC, 8))
            problem(&c, "journal: bad header");
        else if (fs->journal && ((mosfs_jheader*)bm)->seq > fs->jseq)
            problem(&c, "journal: header sequence ahead of the log");
    }
    memset(c.used, 0, sb->total_blocks);
    for (uint32_t b = 0; b < sb->data_start; b++) c.used[b] = 1;
    if (sb->quota_block) {
        mark(&c, 0, sb->quota_block);
        mosfs_quota* q = (mosfs_quota*)bm;
        if (sb->quota_block < sb->total_blocks &&
            (rd(fs, sb->quota_block, q) || q->magic != MOSFS_QUOTA_MAGIC || q->count > MOSFS_QUOTA_MAX))
            problem(&c, "quota block %u: bad contents", sb->quota_block);
    }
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
        if (is_ext(&in)) {
            ext_node* root = (ext_node*)balloc_buf(fs);
            if (!root) return -MOS_ENOMEM;
            ext_root_load(&in, root);
            if (!(sb->features & MOSFS_FEATURE_EXTENTS)) problem(&c, "inode %u: extents on a volume without them", i);
            if (!ext_root_ok(root)) problem(&c, "inode %u: bad extent tree root", i);
            else n += walk_ext(&c, i, root, 0, (uint64_t)1 << 32);
            bfree_buf(fs, root);
        } else {
            for (int d = 0; d < MOSFS_DIRECT; d++) n += walk_tree(&c, i, in.direct[d], 0);
            n += walk_tree(&c, i, in.indirect, 1);
            n += walk_tree(&c, i, in.dindirect, 2);
            n += walk_tree(&c, i, in.tindirect, 3);
        }
        n += walk_tree(&c, i, in.acl, 0);
        if (in.acl) {
            mosfs_acl_entry e[MOSFS_ACL_MAX];
            if (mosfs_acl_read(fs, &in, e, MOSFS_ACL_MAX) < 0) problem(&c, "inode %u: bad access control list", i);
        }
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
