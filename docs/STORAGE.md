# Storage and MOSFS

## Stack

```
syscalls (open/read/write/stat/mkdir/...)  ->  VFS (kernel/fs/vfs.cpp: mount table, path resolution)
   ├── "/"    MOSFS volume (kernel/fs/mosfs_vfs.cpp: locking, 4 MiB write-back block cache, File objects)
   │            └── common/mosfs_core.c (portable MOSFS implementation with journal, also used by the host tool)
   │                   └── block device hd0p1 / sdap1 / vdap1 (MBR partition, type 0x4D) -> IDE, AHCI or virtio-blk
   └── "/dev" devfs (console, null, zero)
pipes and PTYs are anonymous File objects with the same interface
```

The VFS is path based: each mount implements `open/stat/mkdir/unlink/rmdir/
rename/truncate/sync` on paths relative to the mount point; open files are
`fs::File` objects (`read/write/seek/readdir/stat/ioctl/close`) with
reference counts shared by file descriptors.

## MOSFS on-disk format (version 1)

Defined in `include/mos/mosfs.h`. Block size 4096.

| Region | Contents |
|---|---|
| block 0 | superblock: magic `MOSFS001`, geometry, free counts, state (clean/dirty), label, `features`, journal location |
| inode bitmap | one bit per inode |
| block bitmap | one bit per block (metadata blocks marked used) |
| inode table | 128-byte inodes (32 per block): mode (type + 12 permission bits incl. setuid/setgid/sticky), owner uid/gid, ...; inode 1 is the root directory |
| journal | `features & MOSFS_FEATURE_JOURNAL`: header block + log (default 1/64 of the volume, 64..2048 blocks) |
| data | file data, directory data, indirect blocks, extent tree nodes |

Inode: mode (type + rwx bits), links, uid/gid, size, m/c/a time, block count,
either block pointers (12 direct + single + double + triple indirect; max file
size ≈ 4 TiB of addressing, limited to 32-bit block numbers) or an extent tree
(below), generation, flags, the access control list block (0: none), reserved words.
Directories are files of 64-byte entries (inode, type, name length, name ≤ 57
bytes). Holes read as zeros; new blocks are zeroed on allocation.

**Extents** (`features & MOSFS_FEATURE_EXTENTS`, on by default since phase 23): a
regular file created on such a volume maps its blocks with extents {first file
block, first disk block, length} and has `MOSFS_INODE_EXTENTS` in its flags.
The 60 bytes of pointer space in the inode hold the tree's root: a header
(magic, count, max, depth) and up to 4 entries. Deeper trees use one block per
node: a header and up to 340 entries; index entries hold {first file block,
child block}. Leaves are sorted and never overlap; adjacent extents merge, and
full nodes split (the root moves into a new block when it splits, so the tree
grows from the top, at most 4 levels). New blocks are placed right after the
file's previous block when that block is free, so a file written in order is one
extent no matter how long. Truncation frees whole extents and empty nodes and
pulls the root back into the inode. Directories and files from older volumes keep
block pointers; both kinds live side by side. `mosfs_check` walks the trees
(ordering, overlap, ranges, node headers) like the pointer blocks. `mosfs mkfs`
formats with extents; `mosfs_format_opts(..., 0)` makes a volume without them.

**Access control lists**: a file with named users or groups has one ACL block
(journaled like other metadata and counted in the inode's block count): magic
`ACL1`, a count and up to 32 entries {tag, perm, id}, holding the owning group's
permissions followed by named users and named groups, each sorted by id. The
owner, mask and other permissions stay in the mode bits (the group bits are the
mask while named entries exist), so `chmod` changes the mask as on POSIX systems.
The block is freed with the inode, and `mosfs_check` validates it.

On ext2/3/4 the list is the `system.posix_acl_access` extended attribute in the
Linux on-disk format (version 1; 4-byte entries for the owner, owning group, mask
and others, 8-byte ones with an id for named users and groups). It is kept in the
inode's extra space when it fits and otherwise in an attribute block (with the
entry and block hashes and, with `metadata_csum`, the block checksum); a block
shared by several inodes is copied first, and other attributes are kept. A list
with no named entries is removed, as Linux does, and `chmod` updates the owner,
mask and other entries.

**Quotas**: the superblock's `quota_block` (0: none) names one block with magic
`QOT1`, a count and up to 255 entries {uid, block limit, inode limit}, written
with the journal. Usage is not stored: the kernel counts each limited user's
inodes and blocks from the inode table at mount and then follows every
allocation and free through the core's quota hook (`mosfs.quota`), which may
refuse a data block, an index block before a write or a new inode with
`EDQUOT`. Blocks needed to finish a change already under way (extent node
splits) are charged without asking, so a tree is never left half split. Host
tools set no hook, so they are never limited. `mosfs_check` marks the block in
use and validates it.

**Consistency**: `mosfs_check` verifies the layout and the journal header,
recomputes the block and inode bitmaps from all reachable inodes (detecting
doubly used blocks, out-of-range pointers, wrong block counts, directory
entries pointing to free inodes) and compares free counts with the superblock.
The kernel runs it after mounting a volume that was not cleanly shut down or
whose journal had to be replayed.

## Journal (metadata write-ahead log)

A physical block journal, implemented in the portable core so the kernel, the
host tool and the host tests share it.

- **Transactions**: every mutating call (`create`, `write`, `truncate`,
  `unlink`, `rmdir`, `rename`, `write_inode`, the mount-count update) is one
  transaction. Metadata writes (superblock, bitmaps, inode table, directory
  blocks, indirect blocks) go to an in-memory transaction buffer (up to 128
  blocks; reads see it). Larger operations are split into several transactions.
- **Commit**: descriptor block (sequence number, home block numbers, CRC-32 of
  the copies), the block copies, commit block (sequence, CRC-32s of data and
  descriptor), then the blocks are written to their home locations.
- **Ordered data**: file contents are written in place, never journaled,
  before the commit of the operation that makes them reachable, so a recovered
  file never shows stale or foreign data. Newly allocated data blocks that are
  overwritten completely are not zeroed first.
- **Block reuse**: a block freed by a transaction is not reallocated until the
  next sync made the free durable; otherwise a crash could resurrect a deleted
  file whose blocks already hold another file's data. When only such blocks are
  left, allocation forces a sync.
- **Checkpoint**: when the log is full (and at every sync) the device is
  synced, so every home location is on disk, and the header's sequence number
  advances, which empties the log.
- **Recovery** (`mosfs_mount`): starting at log position 0, replay every
  transaction whose descriptor and commit carry the expected consecutive
  sequence number and valid checksums; stop at the first torn or uncommitted
  one. Replay is idempotent. Then checkpoint.
- Volumes without the feature bit (`mosfs_format_ex(..., -1)`) still work.

## Write-back block cache (kernel)

1024 blocks (4 MiB) per volume, LRU, hashed. Dirty blocks carry a stamp and are
always written to disk in stamp order: a metadata write takes a new stamp, a
file-data write keeps the stamp of its first unflushed write. That one rule
gives the journal what it needs: home blocks reach the disk after their commit
block, and file data before the commit that exposes it. Flushing happens on
journal checkpoints, when no clean block is left for eviction, every 5 s in the
`fsflush` kernel thread, at `poweroff` and at shutdown (`fs::sync_all`, which
also marks the superblock clean). Consecutive blocks are merged into device
writes of up to 64 KiB. A crash loses at most the last few seconds of work,
never consistency.

**Read-ahead**: the core tracks one sequential reader per volume. When a read
continues where the previous one on the same file stopped (or starts at offset 0),
it asks the device layer, through the optional `readahead(block, count)` hook,
to fetch the blocks up to 32 file blocks ahead, in disk runs coalesced from the
extent tree, at most 64 blocks per request; the window is renewed when the
reader gets within half a window of its end. Scattered reads get no read-ahead.
The kernel's hook is asynchronous: it queues the missing blocks in requests of
up to 32 blocks (128 KiB), four per volume, skipping blocks already cached (which
may be newer than the disk) or already requested and using at most half the
cache, and the `mosfs-ra` thread reads them while the reader goes on with cached
blocks. A reader that needs a block of a request the thread has not started
reads it itself; one the thread is reading, it waits for. Finished requests
enter the cache under the volume lock, taken by the thread when it is free and
otherwise by the next caller; blocks written while their request was pending
are skipped, so an older disk read never replaces them.

## Host tool

`build/<cfg>/host/mosfs` (also `sdk/bin/mosfs`): `mkfs`, `info`, `ls`, `cat`,
`put`, `get`, `mkdir`, `rm`, `import` (recursive), `check`; `--offset BYTES`
addresses the partition inside a full disk image; `chmod IMG MODE PATH` and
`chown IMG UID:GID PATH` set permissions (new files are 0755 if they are ELF
executables or `#!` scripts, else 0644; directories 0755; owner root). The build
writes `/etc/shadow` (0600), `/root` (0700), `/home/user` (1000:100, 0750), `/tmp`
(1777) and the setuid-root `su`/`passwd` (`mosinstall` uses
`--offset 8388608`). The build creates the root file system from `sysroot/`
plus all programs and checks it. Opening an image replays its journal, so
`mosfs check` also recovers a disk after a crash.

## Limitations

- Disk queues: up to 8 requests in flight on virtio-blk and AHCI (NCQ); IDE runs one
  command per channel. DMA goes straight to cache/caller buffers; bounce buffers are only a fallback.
- `fsync`/`fdatasync` on a MOSFS file write the cache in stamp order up to the file's last
  change (its data, the journal commits of its metadata and every block written before them)
  without a checkpoint; changes made later to other files stay cached. On a directory they
  write the whole cache. On FAT, ext2/3/4 and NTFS they flush the file's volume. `fdatasync`
  does no less than `fsync`, and dirty pages of `MAP_SHARED` mappings need `msync` first. Pipes and sockets give `EINVAL`, devices succeed.
  `O_SYNC` does not exist: otherwise durability is the 5 s flush interval.
- File data is not journaled (ordered mode): an interrupted overwrite of existing
  file contents can leave a mix of old and new data in that file.
- A file that is unlinked while open loses its blocks immediately.
- Permissions are Unix mode bits plus ACLs on MOSFS and ext2/3/4 (not on FAT/NTFS; only
  `cp -p` copies them; no default ACLs, so new files do not inherit a directory's list); inode uid/gid are 16-bit.
- No hard-link creation call; `rename` across mounts returns `EXDEV`.
