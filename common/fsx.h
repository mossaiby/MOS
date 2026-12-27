/* Foreign file systems (FAT12/16/32, ext2/3/4, NTFS): portable drivers shared by the
 * kernel and the host tests, behind one inode-based interface.
 *
 * A driver works on a fsx_dev (512-byte sectors). Inodes are 64-bit numbers chosen by the
 * driver (FAT: position of the directory entry, ext: inode number, NTFS: MFT record).
 * Names are UTF-8. The generic part (fsx.c) walks paths and splits parent/name. */
#ifndef MOS_FSX_H
#define MOS_FSX_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct fsx_dev {
    void* ctx;
    int (*read)(void* ctx, uint64_t sector, uint32_t count, void* buf);
    int (*write)(void* ctx, uint64_t sector, uint32_t count, const void* buf);
    uint64_t (*now)(void* ctx); /* Unix time (UTC), may be null */
    void* (*alloc)(size_t n);
    void (*free)(void* p);
    uint64_t sectors;           /* size of the volume */
    /* 1 while ino is open: a file that loses its last name keeps its data until release() */
    int (*in_use)(void* ctx, uint64_t ino); /* may be null */
} fsx_dev;

/* mode bits: Unix (S_IFDIR 0040000, S_IFREG 0100000, S_IFLNK 0120000, permissions) */
#define FSX_IFMT  0170000u
#define FSX_IFDIR 0040000u
#define FSX_IFREG 0100000u
#define FSX_IFLNK 0120000u

typedef struct fsx_stat {
    uint64_t ino, size, blocks; /* blocks: 512-byte units allocated */
    uint32_t mode, uid, gid, links;
    uint64_t atime, mtime, ctime;
} fsx_stat;

/* setattr mask */
#define FSX_SET_MODE  1u
#define FSX_SET_UID   2u
#define FSX_SET_GID   4u
#define FSX_SET_MTIME 8u
#define FSX_SET_ATIME 16u

#define FSX_NAME_MAX 255
typedef struct fsx_dirent {
    uint64_t ino;
    uint32_t mode; /* FSX_IFDIR / FSX_IFREG / FSX_IFLNK (type only) */
    char name[FSX_NAME_MAX * 3 + 1]; /* UTF-8 */
} fsx_dirent;

typedef struct fsx_statfs {
    uint64_t blocks, free_blocks, files, free_files;
    uint32_t block_size;
    char label[64];
    char type[16];
} fsx_statfs;

/* mount flags */
#define FSX_RDONLY 1

/* POSIX access control lists (ext): tags and permissions as MOS_ACL_* and MOS_R_OK.. (and Linux) */
typedef struct fsx_acl_entry {
    uint16_t tag, perm;
    uint32_t id; /* named USER and GROUP entries */
} fsx_acl_entry;
#define FSX_ACL_USER_OBJ  0x01
#define FSX_ACL_USER      0x02
#define FSX_ACL_GROUP_OBJ 0x04
#define FSX_ACL_GROUP     0x08
#define FSX_ACL_MASK      0x10
#define FSX_ACL_OTHER     0x20
#define FSX_ACL_MAX       35

typedef struct fsx_ops {
    const char* name;
    int (*probe)(fsx_dev* d);                    /* 1: this driver recognises the volume */
    int (*mount)(fsx_dev* d, int flags, void** fs, uint64_t* root);
    int (*unmount)(void* fs);                    /* syncs, then frees everything */
    int (*sync)(void* fs);
    int (*lookup)(void* fs, uint64_t dir, const char* name, size_t len, uint64_t* ino);
    int (*getattr)(void* fs, uint64_t ino, fsx_stat* st);
    int (*setattr)(void* fs, uint64_t ino, const fsx_stat* st, unsigned mask);
    int64_t (*read)(void* fs, uint64_t ino, uint64_t off, void* buf, size_t n);
    int64_t (*write)(void* fs, uint64_t ino, uint64_t off, const void* buf, size_t n);
    int (*truncate)(void* fs, uint64_t ino, uint64_t size);
    /* one entry per call: 1 = got one, 0 = end, <0 error. Skips "." and "..". */
    int (*readdir)(void* fs, uint64_t dir, uint64_t* cookie, fsx_dirent* out);
    int (*create)(void* fs, uint64_t dir, const char* name, size_t len, uint32_t mode, uint64_t* ino);
    int (*remove)(void* fs, uint64_t dir, const char* name, size_t len, int is_dir);
    int (*rename)(void* fs, uint64_t sdir, const char* sname, size_t slen, uint64_t ddir, const char* dname,
                  size_t dlen);
    int (*readlink)(void* fs, uint64_t ino, char* buf, size_t n); /* may be null; returns length */
    int (*statfs)(void* fs, fsx_statfs* out);
    int (*release)(void* fs, uint64_t ino); /* last close: frees a file that has no name left */
    /* may be null. The file's whole access ACL in canonical order (USER_OBJ, USER.., GROUP_OBJ,
     * GROUP.., MASK, OTHER), 0 when it has none, or -errno. */
    int (*acl_get)(void* fs, uint64_t ino, fsx_acl_entry* out, int max);
    /* replaces the ACL (canonical order; n = 0 removes it) and sets the permission bits mode & 07777 */
    int (*acl_set)(void* fs, uint64_t ino, uint32_t mode, const fsx_acl_entry* e, int n);
} fsx_ops;

extern const fsx_ops fsx_fat_ops;
extern const fsx_ops fsx_ext_ops;
extern const fsx_ops fsx_ntfs_ops;

/* The first driver that recognises the volume, or null. */
const fsx_ops* fsx_probe(fsx_dev* d);
const fsx_ops* fsx_by_name(const char* name); /* "vfat", "fat", "ext2/3/4", "ntfs" */

/* A mounted volume and path-based helpers (absolute paths inside the volume). */
typedef struct fsx_volume {
    const fsx_ops* ops;
    void* fs;
    uint64_t root;
    int readonly;
} fsx_volume;

int fsx_mount(fsx_volume* v, const fsx_ops* ops, fsx_dev* d, int flags); /* ops null: probe */
int fsx_unmount(fsx_volume* v);
int fsx_lookup(fsx_volume* v, const char* path, uint64_t* ino);
/* Resolve the parent of path; *name / *len point at the last component inside path. */
int fsx_parent(fsx_volume* v, const char* path, uint64_t* dir, const char** name, size_t* len);
int fsx_create(fsx_volume* v, const char* path, uint32_t mode, uint64_t* ino);
int fsx_remove(fsx_volume* v, const char* path, int is_dir);
int fsx_rename(fsx_volume* v, const char* from, const char* to);

/* ---- block cache shared by the drivers: fixed-size units (unit = bsize bytes at
 * sector unit * bsize / 512), LRU, write-back. Runs of missing units are read in one
 * request (read-ahead for metadata, straight into the caller's buffer for bulk data). */
typedef struct fsx_cache fsx_cache;
fsx_cache* fsx_cache_new(fsx_dev* d, uint32_t bsize, uint32_t nunits);
void fsx_cache_free(fsx_cache* c); /* does not flush */
int fsx_cache_flush(fsx_cache* c);
/* byte ranges inside the volume, any alignment (metadata) */
int fsx_cread(fsx_cache* c, uint64_t byte, void* buf, size_t n);
int fsx_cwrite(fsx_cache* c, uint64_t byte, const void* buf, size_t n);
/* whole units (file data): reads use cached copies where present, the rest goes straight
 * to the device; writes go straight to the device and refresh cached copies */
int fsx_cread_units(fsx_cache* c, uint64_t unit, uint32_t count, void* buf);
int fsx_cwrite_units(fsx_cache* c, uint64_t unit, uint32_t count, const void* buf);
int fsx_czero(fsx_cache* c, uint64_t byte, uint64_t n); /* write zeros */
/* drop cached copies of units (after freeing them) */
void fsx_cache_forget(fsx_cache* c, uint64_t unit, uint32_t count);

/* ---- helpers shared by the drivers */
uint64_t fsx_now(fsx_dev* d);
/* UTF-16LE <-> UTF-8. Return the output length (bytes / code units), or -1 if it does not fit. */
int fsx_utf16_to_utf8(const uint16_t* in, size_t n, char* out, size_t cap);
int fsx_utf8_to_utf16(const char* in, size_t n, uint16_t* out, size_t cap);
uint16_t fsx_upcase16(uint16_t c); /* simple case folding (ASCII, Latin-1, Greek, Cyrillic) */
int fsx_name_eq_nocase(const char* a, size_t alen, const char* b, size_t blen); /* UTF-8, folded */
/* days-from-civil and back, for FAT/NTFS timestamps */
int64_t fsx_days_from_civil(int64_t y, unsigned m, unsigned d);
void fsx_civil_from_days(int64_t z, int* y, unsigned* m, unsigned* d);
/* LZNT1 (NTFS compression): decoded length, or -1 on corrupt input */
int fsx_lznt1_decompress(const uint8_t* in, size_t inlen, uint8_t* out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
