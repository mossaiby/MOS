/* MOSFS on-disk format, version 1. Shared by the kernel and host tools.
 *
 * Layout (4 KiB blocks, block numbers relative to the partition start):
 *   block 0                     superblock
 *   [inode_bitmap, +n)          1 bit per inode   (1 = used)
 *   [block_bitmap, +n)          1 bit per block   (1 = used; metadata blocks are marked used)
 *   [inode_table,  +n)          128-byte inodes, 32 per block; inode 0 is reserved, 1 is root
 *   [data_start, total_blocks)  file data, directory data, indirect blocks
 *
 * Files map blocks with 12 direct pointers, one single, one double and one
 * triple indirect block (1024 u32 entries each). Block number 0 means "hole".
 * Directories are files of fixed 64-byte entries; inode 0 marks a free slot.
 * All integers are little endian. */
#ifndef MOS_MOSFS_H
#define MOS_MOSFS_H
#include <stdint.h>

#define MOSFS_MAGIC "MOSFS001"
#define MOSFS_VERSION 1
#define MOSFS_BLOCK_SIZE 4096
#define MOSFS_INODE_SIZE 128
#define MOSFS_INODES_PER_BLOCK (MOSFS_BLOCK_SIZE / MOSFS_INODE_SIZE)
#define MOSFS_DIRECT 12
#define MOSFS_PTRS_PER_BLOCK (MOSFS_BLOCK_SIZE / 4)
#define MOSFS_ROOT_INO 1
#define MOSFS_NAME_MAX 57
#define MOSFS_DIRENT_SIZE 64
#define MOSFS_DIRENTS_PER_BLOCK (MOSFS_BLOCK_SIZE / MOSFS_DIRENT_SIZE)

/* inode mode: type in bits 12-15, permissions in bits 0-8 */
#define MOSFS_TYPE_FILE 0x8000
#define MOSFS_TYPE_DIR 0x4000
#define MOSFS_TYPE_MASK 0xF000
#define MOSFS_PERM_MASK 0x01FF

#define MOSFS_STATE_CLEAN 1
#define MOSFS_STATE_DIRTY 2

typedef struct __attribute__((packed)) {
    char magic[8];
    uint32_t version;
    uint32_t block_size;
    uint32_t total_blocks;
    uint32_t inode_count;
    uint32_t inode_bitmap_start;
    uint32_t inode_bitmap_blocks;
    uint32_t block_bitmap_start;
    uint32_t block_bitmap_blocks;
    uint32_t inode_table_start;
    uint32_t inode_table_blocks;
    uint32_t data_start;
    uint32_t free_blocks;
    uint32_t free_inodes;
    uint32_t root_inode;
    uint32_t state;
    uint32_t mount_count;
    uint64_t created;
    uint64_t last_mount;
    char label[32];
    uint32_t features;       /* reserved: journaling, extents */
    uint32_t journal_start;  /* reserved */
    uint32_t journal_blocks; /* reserved */
    uint8_t reserved[4096 - 132];
} mosfs_super;

typedef struct { /* naturally aligned, no packing needed */
    uint16_t mode;
    uint16_t links;
    uint16_t uid;
    uint16_t gid;
    uint64_t size;
    uint64_t mtime;
    uint64_t ctime;
    uint64_t atime;
    uint32_t flags;
    uint32_t blocks;        /* allocated data + indirect blocks */
    uint32_t direct[MOSFS_DIRECT];
    uint32_t indirect;
    uint32_t dindirect;
    uint32_t tindirect;
    uint32_t generation;
    uint32_t reserved[4];
} mosfs_inode;

typedef struct __attribute__((packed)) {
    uint32_t inode;
    uint8_t type;           /* 1 file, 2 dir (MOS_FT_*) */
    uint8_t name_len;
    char name[MOSFS_NAME_MAX + 1];
} mosfs_dirent;

#ifdef __cplusplus
static_assert(sizeof(mosfs_super) == 4096, "superblock size");
static_assert(sizeof(mosfs_inode) == MOSFS_INODE_SIZE, "inode size");
static_assert(sizeof(mosfs_dirent) == MOSFS_DIRENT_SIZE, "dirent size");
#else
_Static_assert(sizeof(mosfs_super) == 4096, "superblock size");
_Static_assert(sizeof(mosfs_inode) == MOSFS_INODE_SIZE, "inode size");
_Static_assert(sizeof(mosfs_dirent) == MOSFS_DIRENT_SIZE, "dirent size");
#endif

#endif
