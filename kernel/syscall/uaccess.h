// Safe access to user memory from system calls (current process only).
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace sys {
bool user_range_ok(uint64_t addr, size_t n, bool write);
int copy_from_user(void* dst, const void* usrc, size_t n);   // 0 or -EFAULT
int copy_to_user(void* udst, const void* src, size_t n);     // 0 or -EFAULT
// Copies a NUL-terminated string; returns its length, -EFAULT or -ENAMETOOLONG.
int64_t strncpy_from_user(char* dst, const char* usrc, size_t max);
} // namespace sys
