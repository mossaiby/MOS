// Open-file objects: the common interface behind every file descriptor
// (regular files, directories, devices, pipes, sockets, windows).
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <mos/syscall.h>

namespace fs {

struct File;

struct FileOps {
    int64_t (*read)(File* f, void* buf, size_t n);          // kernel buffer
    int64_t (*write)(File* f, const void* buf, size_t n);
    int64_t (*seek)(File* f, int64_t off, int whence);
    int (*readdir)(File* f, mos_dirent* out, int max);
    int (*stat)(File* f, mos_stat* st);
    int (*ioctl)(File* f, uint64_t req, uint64_t arg);
    void (*close)(File* f);                                  // last reference dropped
};

struct File {
    int refs;
    const FileOps* ops;
    void* priv;
    uint64_t offset;
    uint32_t flags;       // MOS_O_*
    uint32_t type;        // MOS_FT_*
};

File* file_new(const FileOps* ops, void* priv, uint32_t flags, uint32_t type);
void file_ref(File* f);
void file_unref(File* f);

// ioctl requests
constexpr uint64_t IOCTL_TTY_SET_RAW = 0x5401;  // arg: 1 raw (no echo, no line buffering), 0 cooked
constexpr uint64_t IOCTL_TTY_GET_RAW = 0x5402;

} // namespace fs
