// Virtual file system: mount table and path-based operations.
// Each mounted file system implements FsOps on paths relative to its mount point.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <mos/syscall.h>

namespace fs {

struct File;
struct Mount;

struct FsOps {
    int (*open)(Mount* m, const char* rel, uint32_t flags, uint32_t mode, File** out);
    int (*stat)(Mount* m, const char* rel, mos_stat* st);
    int (*mkdir)(Mount* m, const char* rel, uint32_t mode);
    int (*unlink)(Mount* m, const char* rel);
    int (*rmdir)(Mount* m, const char* rel);
    int (*rename)(Mount* m, const char* from, const char* to);
    int (*truncate)(Mount* m, const char* rel, uint64_t len);
    int (*sync)(Mount* m);
};

struct Mount {
    char prefix[64];      // "/" or "/dev" ...
    const FsOps* ops;
    void* priv;
};

int mount(const char* prefix, const FsOps* ops, void* priv);
// Normalise `path` (absolute, or relative to `cwd`) into `out`, resolving "." and "..".
int path_resolve(const char* cwd, const char* path, char* out, size_t n);

// All paths below are absolute and normalised.
int open(const char* path, uint32_t flags, uint32_t mode, File** out);
int stat(const char* path, mos_stat* st);
int mkdir(const char* path, uint32_t mode);
int unlink(const char* path);
int rmdir(const char* path);
int rename(const char* from, const char* to);
int truncate(const char* path, uint64_t len);
void sync_all();
// Read a whole file into a kmalloc'd buffer (caller frees). Returns 0 or -errno.
int read_whole_file(const char* path, uint8_t** data, size_t* len);
// Write a whole file (create/truncate). Returns 0 or -errno.
int write_whole_file(const char* path, const void* data, size_t len);

void devfs_init();                                  // mounts /dev
int mosfs_mount_device(const char* prefix, const char* blockdev); // mounts a MOSFS volume
struct mosfs_cache_stats {
    uint32_t dirty;          // dirty blocks in the write-back cache
    int journal;
    uint64_t hits, misses, flushes, block_writes, device_writes;
    uint64_t commits, checkpoints, replayed;
};
int mosfs_cache_info(int volume, mosfs_cache_stats* out); // volume 0 = root
int pipe_create(File** read_end, File** write_end);

} // namespace fs
