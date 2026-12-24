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
// Raw copies for ranges already checked with user_range_ok (SMAP-aware). They still fail
// with -EFAULT if the memory went away since the check (another thread unmapped it).
int user_memcpy(void* dst, const void* src, size_t n);
int user_read_u32(const volatile uint32_t* p, uint32_t* out);
} // namespace sys
