# Storage and MOSFS

## Stack

```
syscalls (open/read/write/stat/mkdir/...)  ->  VFS (kernel/fs/vfs.cpp: mount table, path resolution)
   ├── "/"    MOSFS volume (kernel/fs/mosfs_vfs.cpp: locking, 4 MiB write-through block cache, File objects)
   │            └── common/mosfs_core.c (portable MOSFS implementation, also used by the host tool)
   │                   └── block device hd0p1 (MBR partition, type 0x4D) -> ATA PIO driver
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
| block 0 | superblock: magic `MOSFS001`, geometry, free counts, state (clean/dirty), label, reserved journal fields |
| inode bitmap | one bit per inode |
| block bitmap | one bit per block (metadata blocks marked used) |
| inode table | 128-byte inodes (32 per block); inode 1 is the root directory |
| data | file data, directory data, indirect blocks |

Inode: mode (type + rwx bits), links, uid/gid, size, m/c/a time, block count,
12 direct + single + double + triple indirect pointers (max file size ≈ 4 TiB
of addressing, limited to 32-bit block numbers), generation, reserved words.
Directories are files of 64-byte entries (inode, type, name length, name ≤ 57
bytes). Holes read as zeros; new blocks are zeroed on allocation.

**Consistency**: `mosfs_check` verifies the layout, recomputes the block and
inode bitmaps from all reachable inodes (detecting doubly used blocks,
out-of-range pointers, wrong block counts, directory entries pointing to free
inodes) and compares free counts with the superblock. The kernel runs it when
mounting a volume that was not cleanly unmounted (`state` field).

**Extensibility**: superblock fields `features`, `journal_start`,
`journal_blocks` and inode `generation`/`reserved` are reserved for a
write-ahead metadata journal and extent-based allocation.

## Host tool

`build/<cfg>/host/mosfs` (also `sdk/bin/mosfs`): `mkfs`, `info`, `ls`, `cat`,
`put`, `get`, `mkdir`, `rm`, `import` (recursive), `check`; `--offset BYTES`
addresses the partition inside a full disk image (`mosinstall` uses
`--offset 8388608`). The build creates the root file system from `sysroot/`
plus all programs and checks it.

## Limitations

- ATA uses PIO with polling (bus-master DMA planned); one request at a time per channel.
- Write-through cache: every metadata update hits the disk; no journal yet.
- A file that is unlinked while open loses its blocks immediately.
- No permissions enforcement (single user); mode bits are stored and shown.
- No hard-link creation call; `rename` across mounts returns `EXDEV`.
