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
    int (*chmod)(Mount* m, const char* rel, uint32_t mode);
    int (*chown)(Mount* m, const char* rel, uint32_t uid, uint32_t gid);   // ~0u keeps a value
    int (*access)(Mount* m, const char* rel, int want, bool real);         // MOS_R_OK|W_OK|X_OK
    int (*acl_get)(Mount* m, const char* rel, mos_acl_entry* out, int max); // entries or -errno
    int (*acl_set)(Mount* m, const char* rel, const mos_acl_entry* e, int n);
    int (*quota)(Mount* m, int op, mos_quota* q, int n); // MOS_QUOTA_*; NULL: no quotas
    int (*utime)(Mount* m, const char* rel, const uint64_t* times); // [atime, mtime]; null: now
};

// Kernel-internal open flag: check execute instead of read permission (program loading).
constexpr uint32_t O_EXEC_CHECK = 0x40000000;

struct Mount {
    char prefix[64];      // "/" or "/dev" ...
    const FsOps* ops;
    void* priv;
    char type[16];        // "mosfs", "ext4", "proc" ... (/proc/mounts)
    bool readonly;
};

int mount(const char* prefix, const FsOps* ops, void* priv, const char* type = "unknown", bool readonly = false);
int mount_count();
const Mount* mount_at(int i);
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
int chmod(const char* path, uint32_t mode);
int chown(const char* path, uint32_t uid, uint32_t gid);
int utime(const char* path, const uint64_t* times); // times[0] access, [1] modification; null: now
int access(const char* path, int want, bool real); // permission check for the caller
int acl_get(const char* path, mos_acl_entry* out, int max); // -EOPNOTSUPP without ACL support
int acl_set(const char* path, const mos_acl_entry* e, int n);
int quotactl(const char* path, int op, mos_quota* q, int n); // -EOPNOTSUPP without quotas
void sync_all();
// Read an executable for loading: requires execute permission; returns its stat.
int read_exec_file(const char* path, uint8_t** data, size_t* len, mos_stat* st);
// Read a whole file into a kmalloc'd buffer (caller frees). Returns 0 or -errno.
int read_whole_file(const char* path, uint8_t** data, size_t* len);
// Write a whole file (create/truncate). Returns 0 or -errno.
int write_whole_file(const char* path, const void* data, size_t len);

void devfs_init();                                  // mounts /dev
void procfs_init();                                 // mounts /proc
int mosfs_mount_device(const char* prefix, const char* blockdev); // mounts a MOSFS volume
struct mosfs_cache_stats {
    uint32_t dirty;          // dirty blocks in the write-back cache
    int journal;
    uint64_t hits, misses, flushes, block_writes, device_writes;
    uint64_t commits, checkpoints, replayed;
    uint64_t readaheads, readahead_blocks; // read-ahead device reads and the blocks they fetched
    uint64_t ra_waits, ra_taken, ra_background; // read-ahead requests a reader waited for, read
                                                // itself, or found done without waiting
    uint64_t fsyncs, fsync_kept;           // fsync calls; dirty blocks of other changes they left
};
int mosfs_cache_info(int volume, mosfs_cache_stats* out); // volume 0 = root
int pipe_create(File** read_end, File** write_end);

// Foreign file systems (FAT, ext2/3/4, NTFS; fsx_vfs.cpp)
}
namespace dev { struct BlockDevice; }
namespace fs {
int fsx_mount_device(const char* prefix, dev::BlockDevice* bd, bool readonly);
int fsx_automount();                  // every recognised partition at /mnt/<device>; returns the count
void fsx_shutdown(); // unmount the foreign volumes cleanly (power off)
int fsx_volume_count();
const char* fsx_volume_prefix(int i);
const char* fsx_volume_type(int i);
bool fsx_volume_readonly(int i);

} // namespace fs
