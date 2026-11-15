/* Portable MOSFS implementation (no kernel dependencies).
 * Used by the kernel driver (kernel/fs/mosfs_vfs.cpp), the host tool (tools/mosfs)
 * and the host unit tests. Not thread-safe: callers serialise access per volume.
 * All functions return 0 / a count on success and a negative MOS_E* code on error. */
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
} mosfs_dev;

typedef struct {
    mosfs_dev dev;
    mosfs_super sb;
    uint32_t block_hint, inode_hint;
    int readonly;
} mosfs;

typedef struct {
    uint32_t total_blocks, free_blocks, inode_count, free_inodes;
    char label[32];
} mosfs_statfs;

int mosfs_format(const mosfs_dev* dev, uint32_t total_blocks, uint32_t inode_count, const char* label);
int mosfs_mount(mosfs* fs, const mosfs_dev* dev);
int mosfs_unmount(mosfs* fs);

int mosfs_read_inode(mosfs* fs, uint32_t ino, mosfs_inode* out);
int mosfs_write_inode(mosfs* fs, uint32_t ino, const mosfs_inode* in);

int mosfs_lookup(mosfs* fs, const char* path, uint32_t* ino);
/* mode = MOSFS_TYPE_FILE|DIR | permissions */
int mosfs_create(mosfs* fs, const char* path, uint16_t mode, uint32_t* ino);
int64_t mosfs_read(mosfs* fs, uint32_t ino, uint64_t off, void* buf, size_t n);
int64_t mosfs_write(mosfs* fs, uint32_t ino, uint64_t off, const void* buf, size_t n);
int mosfs_truncate(mosfs* fs, uint32_t ino, uint64_t size);
int mosfs_unlink(mosfs* fs, const char* path);
int mosfs_rmdir(mosfs* fs, const char* path);
int mosfs_rename(mosfs* fs, const char* from, const char* to);
/* Iterate a directory: *cookie starts at 0. Returns 1 with an entry, 0 at the end. */
int mosfs_readdir(mosfs* fs, uint32_t dir_ino, uint32_t* cookie, mosfs_dirent* out);
int mosfs_statfs_get(mosfs* fs, mosfs_statfs* out);
/* Consistency check. report() receives one line per problem. Returns the problem count. */
int mosfs_check(mosfs* fs, void (*report)(void* ctx, const char* msg), void* ctx);

#ifdef __cplusplus
}
#endif
#endif
