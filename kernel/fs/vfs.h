// Virtual file system: path resolution and mount points.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <mos/syscall.h>

namespace fs {

struct File;

// Normalise `path` (absolute, or relative to `cwd`) into `out`, resolving "." and "..".
int path_resolve(const char* cwd, const char* path, char* out, size_t n);
// Read a whole file into a kmalloc'd buffer (caller frees). Returns 0 or -errno.
int read_whole_file(const char* path, uint8_t** data, size_t* len);

} // namespace fs
