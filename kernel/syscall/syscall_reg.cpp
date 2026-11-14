// Registration hooks for subsystems whose system calls are added in later phases.
#include "syscall/syscall.h"

namespace sys {
void register_fd_syscalls();
void register_fs_syscalls() { register_fd_syscalls(); }
void register_gui_syscalls() {}
void register_net_syscalls() {}
} // namespace sys
