/* MOSFS on-disk format, version 1. Shared by the kernel and host tools.
 *
 * Layout (4 KiB blocks, block numbers relative to the partition start):
 *   block 0                     superblock
 *   [inode_bitmap, +n)          1 bit per inode   (1 = used)
 *   [block_bitmap, +n)          1 bit per block   (1 = used; metadata blocks are marked used)
 *   [inode_table,  +n)          128-byte inodes, 32 per block; inode 0 is reserved, 1 is root
 *   [journal_start, +n)         metadata journal (features & MOSFS_FEATURE_JOURNAL), see below
 *   [data_start, total_blocks)  file data, directory data, indirect blocks
 *
 * An inode's acl field names a block holding its access control list (mosfs_acl; the
 * owner, mask and other entries are the mode bits), counted in its blocks.
 *
 * Files map blocks with 12 direct pointers, one single, one double and one
 * triple indirect block (1024 u32 entries each). Block number 0 means "hole".
 * On volumes with MOSFS_FEATURE_EXTENTS, regular files created there carry
 * MOSFS_INODE_EXTENTS and map blocks with an extent tree instead: its root (a
 * mosfs_ext_header and 4 entries) fills the 15 pointer slots; other nodes are
 * blocks (header and 340 entries). Leaves (depth 0) hold extents sorted by file
 * block; index nodes hold (first file block, child block, 0) entries, where the
 * first entry also covers anything before its key. Unmapped ranges are holes.
 * Directories are files of fixed 64-byte entries; inode 0 marks a free slot.
 * All integers are little endian.
 *
 * Journal (physical block journal of metadata, write-ahead):
 *   journal block 0            mosfs_jheader: sequence number expected at log position 0
 *   journal blocks 1..n-1      log: transactions laid out back to back from position 0:
 *                                [mosfs_jdesc][copy of block tags[0]]..[copy of tags[count-1]][mosfs_jcommit]
 * Every file-system operation is one transaction covering the superblock, bitmaps, inode
 * table, directory and indirect blocks it modifies. File contents are written in place
 * before the commit (ordered mode). Mount replays transactions with consecutive sequence
 * numbers and valid checksums starting at position 0; a checkpoint (all home blocks on
 * disk) resets the log by advancing the header's sequence number. */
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

/* inode mode: type in bits 12-15, permissions in bits 0-11; uid/gid: owner */
#define MOSFS_TYPE_FILE 0x8000
#define MOSFS_TYPE_DIR 0x4000
#define MOSFS_TYPE_MASK 0xF000
#define MOSFS_PERM_MASK 0x0FFF /* rwxrwxrwx + sticky (01000), setgid (02000), setuid (04000) */

#define MOSFS_STATE_CLEAN 1
#define MOSFS_STATE_DIRTY 2

#define MOSFS_FEATURE_JOURNAL 0x1
#define MOSFS_FEATURE_EXTENTS 0x2

/* inode flags */
#define MOSFS_INODE_EXTENTS 0x1  /* blocks mapped by an extent tree */

#define MOSFS_JHEADER_MAGIC "MOSJRNL1"
#define MOSFS_JDESC_MAGIC "MOSJDESC"
#define MOSFS_JCOMMIT_MAGIC "MOSJCMIT"
#define MOSFS_JDESC_TAGS ((MOSFS_BLOCK_SIZE - 24) / 4)

typedef struct {
    char magic[8];
    uint64_t seq;            /* sequence number of the transaction at log position 0 */
    uint32_t blocks;         /* journal size including this header */
    uint32_t reserved[1019];
} mosfs_jheader;

typedef struct {
    char magic[8];
    uint64_t seq;
    uint32_t count;          /* blocks in this transaction */
    uint32_t data_crc;       /* CRC-32 of the logged block copies */
    uint32_t tags[MOSFS_JDESC_TAGS]; /* home block numbers */
} mosfs_jdesc;

typedef struct {
    char magic[8];
    uint64_t seq;
    uint32_t count;
    uint32_t data_crc;
    uint32_t desc_crc;       /* CRC-32 of the descriptor block */
    uint32_t reserved[1017];
} mosfs_jcommit;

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
    uint32_t features;       /* MOSFS_FEATURE_* */
    uint32_t journal_start;  /* first journal block (the header) */
    uint32_t journal_blocks; /* journal size, 0 without MOSFS_FEATURE_JOURNAL */
    uint32_t quota_block;    /* block of the per-user limits (mosfs_quota), 0: none */
    uint8_t reserved[4096 - 136];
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
    uint32_t acl;           /* block of the access control list, 0: none */
    uint32_t reserved[3];
} mosfs_inode;

/* Extent tree nodes */
#define MOSFS_EXT_MAGIC 0xE7A1
#define MOSFS_EXT_ROOT 4        /* entries in the inode */
#define MOSFS_EXT_PER_BLOCK 340 /* entries in a node block */
typedef struct {
    uint16_t magic;
    uint16_t count;         /* entries used */
    uint16_t max;           /* MOSFS_EXT_ROOT or MOSFS_EXT_PER_BLOCK */
    uint16_t depth;         /* 0: leaf */
    uint32_t reserved;
} mosfs_ext_header;
typedef struct {
    uint32_t lblock;        /* first file block */
    uint32_t pblock;        /* first disk block (index: the child node) */
    uint32_t len;           /* blocks (index: 0) */
} mosfs_extent;

/* Access control list block: the owning group's entry, then named users and groups (tags and
 * permissions as MOS_ACL_* in mos/syscall.h); the rest of the block is zero. */
#define MOSFS_ACL_MAGIC 0x314C4341u /* "ACL1" */
#define MOSFS_ACL_MAX 32
typedef struct {
    uint16_t tag;
    uint16_t perm;
    uint32_t id;
} mosfs_acl_entry;
typedef struct {
    uint32_t magic;
    uint32_t count;
    mosfs_acl_entry e[MOSFS_ACL_MAX];
} mosfs_acl;

/* Quota block: per-user limits on blocks and inodes (0: no limit). Usage is not stored: it
 * is counted from the inode table at mount. */
#define MOSFS_QUOTA_MAGIC 0x31544F51u /* "QOT1" */
#define MOSFS_QUOTA_MAX 255
typedef struct {
    uint32_t uid;
    uint32_t block_limit;
    uint32_t inode_limit;
    uint32_t reserved;
} mosfs_quota_entry;
typedef struct {
    uint32_t magic;
    uint32_t count;
    mosfs_quota_entry e[MOSFS_QUOTA_MAX];
    uint8_t pad[8];
} mosfs_quota;

typedef struct __attribute__((packed)) {
    uint32_t inode;
    uint8_t type;           /* 1 file, 2 dir (MOS_FT_*) */
    uint8_t name_len;
    char name[MOSFS_NAME_MAX + 1];
} mosfs_dirent;

#ifdef __cplusplus
static_assert(sizeof(mosfs_super) == 4096, "superblock size");
static_assert(sizeof(mosfs_inode) == MOSFS_INODE_SIZE, "inode size");
static_assert(sizeof(mosfs_quota) == 4096, "quota block size");
static_assert(sizeof(mosfs_dirent) == MOSFS_DIRENT_SIZE, "dirent size");
static_assert(sizeof(mosfs_jheader) == 4096 && sizeof(mosfs_jdesc) <= 4096 && sizeof(mosfs_jcommit) == 4096,
              "journal block sizes");
#else
_Static_assert(sizeof(mosfs_super) == 4096, "superblock size");
_Static_assert(sizeof(mosfs_inode) == MOSFS_INODE_SIZE, "inode size");
_Static_assert(sizeof(mosfs_dirent) == MOSFS_DIRENT_SIZE, "dirent size");
_Static_assert(sizeof(mosfs_jheader) == 4096 && sizeof(mosfs_jdesc) <= 4096 && sizeof(mosfs_jcommit) == 4096,
               "journal block sizes");
#endif

#endif
