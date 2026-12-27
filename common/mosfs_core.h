/* Portable MOSFS implementation (no kernel dependencies).
 * Used by the kernel driver (kernel/fs/mosfs_vfs.cpp), the host tool (tools/mosfs)
 * and the host unit tests. Not thread-safe: callers serialise access per volume.
 * All functions return 0 / a count on success and a negative MOS_E* code on error.
 *
 * Journaling: on volumes with MOSFS_FEATURE_JOURNAL every mutating call is one
 * transaction (see include/mos/mosfs.h). The device may cache writes (write-back) if it
 * writes dirty blocks to disk in the order they were written, except that a block written
 * with write_data() keeps the position of its first unflushed write; sync() must write
 * everything. Without sync() the device is assumed to be write-through. */
#ifndef MOS_MOSFS_CORE_H
#define MOS_MOSFS_CORE_H
#include <stddef.h>
#include <stdint.h>
#include <mos/mosfs.h>
#include <mos/syscall.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void* ctx;
    int (*read)(void* ctx, uint32_t block, void* buf);
    int (*write)(void* ctx, uint32_t block, const void* buf);
    uint64_t (*now)(void* ctx);           /* seconds since the Unix epoch */
    void* (*alloc)(size_t n);
    void (*free)(void* p);
    /* optional: file contents (default: write); write all cached blocks to disk */
    int (*write_data)(void* ctx, uint32_t block, const void* buf);
    int (*sync)(void* ctx);
    /* optional: is the inode open? Removing its last name then keeps it as an orphan
     * (links 0, data kept) until mosfs_release() once it is closed. */
    int (*in_use)(void* ctx, uint32_t ino);
    /* optional: blocks [block, block+count) of a file will be read soon; the device may read
     * them into its cache in one request (blocks it already holds must stay as they are) */
    void (*readahead)(void* ctx, uint32_t block, uint32_t count);
} mosfs_dev;

typedef struct {
    uint32_t count, max;
    uint32_t* blocks;        /* home block numbers */
    uint8_t* data;           /* max * MOSFS_BLOCK_SIZE */
    int depth;               /* nesting of mutating calls */
} mosfs_tx;

typedef struct {
    mosfs_dev dev;
    mosfs_super sb;
    uint32_t block_hint, inode_hint;
    int readonly;
    /* journal state */
    int journal;             /* MOSFS_FEATURE_JOURNAL active */
    mosfs_tx tx;
    uint64_t jseq;           /* sequence number of the next transaction */
    uint32_t jpos;           /* next free log position */
    uint8_t* freed;          /* blocks freed since the last sync: not reused until durable */
    uint32_t freed_count;
    uint64_t commits, replayed, checkpoints;
    /* read-ahead: the inode read last, the file block after that read, and how far
     * read-ahead has been asked for */
    uint32_t ra_ino, ra_next, ra_until;
    /* quotas: quota() is asked before a block or inode is charged to a user (delta > 0,
     * MOSFS_Q_ENFORCE: may refuse with -EDQUOT; MOSFS_Q_CHECK: only asks) and told when one is
     * charged without asking or given back (MOSFS_Q_FORCE). NULL: no quotas (host tools).
     * New inodes get the owner new_uid/new_gid. */
    int (*quota)(void* qctx, uint32_t uid, int32_t blocks, int32_t inodes, int mode);
    void* qctx;
    uint32_t new_uid, new_gid;
} mosfs;

enum { MOSFS_Q_ENFORCE = 0, MOSFS_Q_CHECK = 1, MOSFS_Q_FORCE = 2 };

typedef struct {
    uint32_t total_blocks, free_blocks, inode_count, free_inodes;
    char label[32];
} mosfs_statfs;

/* journal_blocks: 0 = default size (about 1/64 of the volume, 64..2048 blocks), -1 = none. */
int mosfs_format_ex(const mosfs_dev* dev, uint32_t total_blocks, uint32_t inode_count, const char* label,
                    int journal_blocks);
int mosfs_format(const mosfs_dev* dev, uint32_t total_blocks, uint32_t inode_count, const char* label);
/* features: MOSFS_FEATURE_EXTENTS or 0 (the other calls enable extents) */
int mosfs_format_opts(const mosfs_dev* dev, uint32_t total_blocks, uint32_t inode_count, const char* label,
                      int journal_blocks, uint32_t features);
int mosfs_mount(mosfs* fs, const mosfs_dev* dev);      /* replays the journal */
/* Make everything durable: device sync, journal checkpoint. With mark_clean the superblock
 * is marked clean (until the next modification). */
int mosfs_sync(mosfs* fs, int mark_clean);
int mosfs_unmount(mosfs* fs);                          /* mosfs_sync(fs, 1) + release memory */

int mosfs_read_inode(mosfs* fs, uint32_t ino, mosfs_inode* out);
int mosfs_write_inode(mosfs* fs, uint32_t ino, const mosfs_inode* in);

int mosfs_lookup(mosfs* fs, const char* path, uint32_t* ino);
/* mode = MOSFS_TYPE_FILE|DIR | permissions */
int mosfs_create(mosfs* fs, const char* path, uint16_t mode, uint32_t* ino);
int64_t mosfs_read(mosfs* fs, uint32_t ino, uint64_t off, void* buf, size_t n);
int64_t mosfs_write(mosfs* fs, uint32_t ino, uint64_t off, const void* buf, size_t n);
int mosfs_truncate(mosfs* fs, uint32_t ino, uint64_t size);
/* The volume block holding file block fb of the inode (0: a hole). */
int mosfs_bmap(mosfs* fs, mosfs_inode* in, uint32_t fb, uint32_t* block);
int mosfs_unlink(mosfs* fs, const char* path);
int mosfs_rmdir(mosfs* fs, const char* path);
int mosfs_rename(mosfs* fs, const char* from, const char* to);
/* Free an orphan (an inode without names, see mosfs_dev.in_use); no-op if it has links. */
int mosfs_release(mosfs* fs, uint32_t ino);
/* Free every orphan, e.g. left by a crash while files were open. Returns the count freed. */
int mosfs_reclaim_orphans(mosfs* fs);
/* Iterate a directory: *cookie starts at 0. Returns 1 with an entry, 0 at the end. */
/* Access control list (mosfs.h): entries, 0 without one, or -errno. */
int mosfs_acl_read(mosfs* fs, const mosfs_inode* in, mosfs_acl_entry* out, int max);
/* Replace the list (n = 0 removes it) and the permission bits of the mode, in one transaction. */
int mosfs_acl_write(mosfs* fs, uint32_t ino, uint16_t perm, const mosfs_acl_entry* e, int n);
/* Per-user limits (mosfs.h): entries, 0 without any, or -errno. */
int mosfs_quota_read(mosfs* fs, mosfs_quota_entry* out, int max);
/* Replace the limits (n = 0 removes the quota block). */
int mosfs_quota_write(mosfs* fs, const mosfs_quota_entry* e, int n);
/* Call fn for every inode in use with its owner and allocated blocks. */
int mosfs_scan_usage(mosfs* fs, void (*fn)(void* ctx, uint32_t uid, uint32_t blocks), void* ctx);
int mosfs_readdir(mosfs* fs, uint32_t dir_ino, uint32_t* cookie, mosfs_dirent* out);
int mosfs_statfs_get(mosfs* fs, mosfs_statfs* out);
/* Consistency check. report() receives one line per problem. Returns the problem count. */
int mosfs_check(mosfs* fs, void (*report)(void* ctx, const char* msg), void* ctx);

#ifdef __cplusplus
}
#endif
#endif
