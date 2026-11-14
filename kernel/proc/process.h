// User processes: address space, threads, file descriptors, parent/child relations.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "core/list.h"
#include "sched/sched.h"
#include "sched/sync.h"
#include "mm/mm.h"
#include <mos/syscall.h>

namespace fs { struct File; }

namespace proc {

constexpr int MAX_FDS = 64;
constexpr uint64_t USER_STACK_TOP = 0x00007FFFFFFFE000ull;
constexpr uint64_t USER_STACK_SIZE = 8ull << 20;          // grows on demand up to 8 MiB
constexpr uint64_t USER_STACK_INITIAL = 64 * 1024;
constexpr uint64_t USER_MMAP_BASE = 0x0000100000000000ull;
constexpr uint64_t USER_THREAD_STACKS = 0x0000600000000000ull;

struct Process {
    int pid;
    int ppid;
    char name[32];
    mm::AddressSpace* as;
    List threads;
    int live_threads;
    volatile bool killed;
    bool zombie;
    bool detached;          // nobody will wait for it
    int exit_code;
    sched::WaitQueue child_wq;   // parent waits here for child exits
    sched::Mutex fd_lock;
    fs::File* fds[MAX_FDS];
    char cwd[256];
    uint64_t mmap_next;
    uint64_t thread_stack_next;
    uint64_t image_end;          // end of loaded ELF segments
    uint64_t cpu_ticks;
    ListNode all_link;
};

void init();
Process* current();          // process of the running thread (null for kernel threads)
Process* find(int pid);      // caller must not hold the sched lock

struct SpawnArgs {
    const char* const* argv;  // kernel copies, NULL-terminated
    const char* const* envp;
    fs::File* stdio[3];       // optional; inherited from parent if null
    int ppid;
    bool detach;
};

// Create a process from an ELF image in memory. Returns pid or -errno.
int spawn_image(const char* name, const uint8_t* elf, size_t len, const SpawnArgs& args);
// Load path from the file system and spawn it.
int spawn_path(const char* path, const SpawnArgs& args);

int wait(int pid, int* status, int flags);  // pid -1: any child
int kill(int pid);
void on_thread_exit(sched::Thread* t);        // called by sched::exit_current
[[noreturn]] void exit_process(int code);     // terminate all threads of the current process

int fd_alloc(Process* p, fs::File* f, int min_fd = 0);
fs::File* fd_get(Process* p, int fd);         // takes a reference
int fd_close(Process* p, int fd);

int list(mos_procinfo* out, int max);
int count();

// Demand paging for user stacks; returns true if the fault was handled.
bool handle_user_page_fault(uint64_t addr, uint64_t err);

} // namespace proc
