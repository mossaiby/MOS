// System call dispatcher and registration. Each subsystem registers its calls.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <mos/syscall.h>

namespace arch { struct InterruptFrame; }

namespace sys {

extern uint64_t g_enomem_retries; // ENOMEM calls run again after reclaim

using SyscallFn = int64_t (*)(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);
void register_syscall(int num, SyscallFn fn);
void init();                 // per CPU: SYSCALL MSRs; first call also installs handlers

// Restarting interrupted calls (EINTR without a handler, or with an SA_RESTART handler).
bool restarts_after_handler(int64_t nr);
void rewind_syscall(arch::InterruptFrame* f, int64_t nr); // the user re-executes the instruction
// Absolute deadline (uptime ms) of a timed call; unchanged when the call is restarted.
uint64_t restart_deadline(uint64_t timeout_ms);

void register_process_syscalls();
void register_fs_syscalls();
void register_gui_syscalls();
void register_net_syscalls();
void register_epoll_syscalls();
// Orderly end of the system: flush file systems and disks, then power off (the test harness's
// exit code `code`) or reset. Used by poweroff/reboot and by the ACPI power button.
[[noreturn]] void system_halt(bool reboot, uint32_t code);
// ACPI power button: SIGTERM to every process, a moment to exit, then power off.
void power_button_pressed();

// Helpers for syscall implementations: copy a NULL-terminated user string vector
// (argv/envp) into one kmalloc'd block. Returns nullptr-terminated array or error.
int copy_string_vector(uint64_t uvec, char*** out, int max_count, size_t max_bytes);

} // namespace sys
