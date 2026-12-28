// Open-file objects: the common interface behind every file descriptor
// (regular files, directories, devices, pipes, sockets, windows).
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <mos/syscall.h>

namespace fs {

struct File;

// A run of a swap file: file pages [page, page + count) are at device sector `sector` on.
struct SwapExtent {
    uint64_t page, sector, count;
};

struct FileOps {
    int64_t (*read)(File* f, void* buf, size_t n);          // kernel buffer
    int64_t (*write)(File* f, const void* buf, size_t n);
    int64_t (*seek)(File* f, int64_t off, int whence);
    int (*readdir)(File* f, mos_dirent* out, int max);
    int (*stat)(File* f, mos_stat* st);
    int (*ioctl)(File* f, uint64_t req, uint64_t arg);
    void (*close)(File* f);                                  // last reference dropped
    uint32_t (*poll)(File* f);                               // ready MOS_POLL* bits; null: always ready
    int (*fsync)(File* f, bool datasync);                    // make written data durable; null: nothing cached
    void (*unref)(File* f);                                  // a reference dropped, others remain
    // Swap files (proc/swap.cpp); null: not supported. on: map pages 0 .. npages - 1 to runs of
    // sectors of the block device *bd (every page must be allocated), write cached data out
    // and lock the file against opening, writing, truncation, renaming and removal; returns
    // the run count or -errno. off: unlock (the other arguments are unused).
    int (*swap_file)(File* f, bool on, uint64_t npages, void** bd, SwapExtent* out, int max);
    // A counter of the object's wake-ups: it changes whenever data, a connection, room to write
    // or a hang-up arrives, even while the descriptor stays ready (exact EPOLLET); null: only
    // changes of the poll() bits count.
    uint32_t (*poll_seq)(File* f);
    // ftruncate: set the size of a regular file (zeros past the old end); null: -EINVAL.
    // The system call has checked that the file is open for writing.
    int (*truncate)(File* f, uint64_t len);
    // fchmod and futime (times[0] access, times[1] modification; null: both now), with the
    // same permission checks as the path-based calls; null: -EPERM.
    int (*chmod)(File* f, uint32_t mode);
    int (*utime)(File* f, const uint64_t* times);
};

struct File {
    int refs;
    const FileOps* ops;
    void* priv;
    uint64_t offset;
    uint32_t flags;       // MOS_O_*
    uint32_t type;        // MOS_FT_*
    void* cache_dev;      // page cache identity of a regular file (fs/pcache.h); null: none
    uint64_t cache_ino;
};

File* file_new(const FileOps* ops, void* priv, uint32_t flags, uint32_t type);
// Read or write at a position without moving the file offset (pread, pwrite, mmap). Regular
// files are read through a copy of the open file, so a concurrent read() or write() is not
// disturbed; other files are serialised against each other only.
int64_t file_pread(File* f, void* buf, size_t n, uint64_t off);
int64_t file_pwrite(File* f, const void* buf, size_t n, uint64_t off);
void file_ref(File* f);
void file_unref(File* f);

// poll(2): every change that can make a descriptor ready calls poll_notify (the _locked
// form with the scheduler lock held). Waiters share one queue and rescan their set.
void poll_notify();
void poll_notify_locked();
uint64_t poll_generation();
// Sleep until something changed after `gen` was read. Returns 0, or the wake reason
// (1 timeout, 2 interrupted). timeout_ms 0 = none.
int poll_wait(uint64_t gen, uint64_t timeout_ms);

// ioctl requests
constexpr uint64_t IOCTL_TTY_SET_RAW = 0x5401;  // arg: 1 raw (no echo, no line buffering), 0 cooked
constexpr uint64_t IOCTL_TTY_GET_RAW = 0x5402;

} // namespace fs
