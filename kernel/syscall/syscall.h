// System call dispatcher and registration. Each subsystem registers its calls.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <mos/syscall.h>

namespace sys {

using SyscallFn = int64_t (*)(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);
void register_syscall(int num, SyscallFn fn);
void init();                 // per CPU: SYSCALL MSRs; first call also installs handlers

void register_process_syscalls();
void register_fs_syscalls();
void register_gui_syscalls();
void register_net_syscalls();

// Helpers for syscall implementations: copy a NULL-terminated user string vector
// (argv/envp) into one kmalloc'd block. Returns nullptr-terminated array or error.
int copy_string_vector(uint64_t uvec, char*** out, int max_count, size_t max_bytes);

} // namespace sys
