// User processes: address space, threads, file descriptors, parent/child relations.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "core/list.h"
#include "sched/sched.h"
#include "sched/sync.h"
#include "mm/mm.h"
#include "proc/cred.h"
#include <mos/syscall.h>

namespace fs { struct File; }
namespace arch { struct InterruptFrame; }

namespace proc {

constexpr int MAX_FDS = 64;
constexpr uint64_t USER_STACK_TOP = 0x00007FFFFFFFE000ull;
constexpr uint64_t USER_STACK_SIZE = 8ull << 20;          // grows on demand up to 8 MiB
constexpr uint64_t USER_STACK_INITIAL = 64 * 1024;
constexpr uint64_t USER_MMAP_BASE = 0x0000100000000000ull;
constexpr uint64_t USER_THREAD_STACKS = 0x0000600000000000ull;
// ASLR (per exec): the stack top moves down by up to 2^18 pages (1 GiB), the mmap and
// thread-stack bases move up by up to 2^28 / 2^24 pages. The ELF image itself is static
// (ET_EXEC at its link address) and is not randomised.
constexpr uint64_t ASLR_STACK_PAGES = 1ull << 18, ASLR_MMAP_PAGES = 1ull << 28, ASLR_TSTACK_PAGES = 1ull << 24;
extern bool g_aslr;  // default on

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
    Cred cred;                   // users and groups (cred.h)
    uint64_t mmap_next;
    uint64_t thread_stack_next;
    uint64_t stack_top;          // randomised main-thread stack top
    uint64_t image_end;          // end of loaded ELF segments
    uint64_t cpu_ticks;
    ListNode all_link;
    // signals (signal.cpp); protected by the scheduler lock
    mos_sigaction sigact[MOS_NSIG];
    mos_siginfo siginfo[MOS_NSIG];
    uint64_t sig_pending;        // bit (sig - 1)
    int term_signal;             // signal that terminated the process (0: normal exit)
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
    const mos_stat* image;    // set by spawn_path: owner/mode for setuid/setgid images
};

// Create a process from an ELF image in memory. Returns pid or -errno.
int spawn_image(const char* name, const uint8_t* elf, size_t len, const SpawnArgs& args);
// Load path from the file system and spawn it.
int spawn_path(const char* path, const SpawnArgs& args);

// pid -1: any child. *status = exit code (128 + signal when killed); *term_signal = the
// terminating signal or 0. Returns pid, 0 (WNOHANG), -ECHILD or -EINTR.
int wait(int pid, int* status, int flags, int* term_signal = nullptr);
int kill(int pid);                            // SIGKILL
// fork(): duplicate the calling process (copy-on-write); the child resumes from `frame`
// with rax = 0. Returns the child's pid.
int fork(arch::InterruptFrame* frame);
// execve(): replace the image of the (single-threaded) calling process. On success the
// frame is rewritten to enter the new program and 0 is returned.
int exec(const char* path, const char* const* argv, const char* const* envp, arch::InterruptFrame* frame);
void on_thread_exit(sched::Thread* t);        // called by sched::exit_current
[[noreturn]] void exit_process(int code);     // terminate all threads of the current process

int fd_alloc(Process* p, fs::File* f, int min_fd = 0);
fs::File* fd_get(Process* p, int fd);         // takes a reference
int fd_close(Process* p, int fd);

int list(mos_procinfo* out, int max);
int count();

// Demand paging for user stacks and copy-on-write; returns true if the fault was handled.
bool handle_user_page_fault(uint64_t addr, uint64_t err);

// ---- signals (signal.cpp)
void signals_init();
int send_signal(int pid, int sig, int code);  // kill(2): sig 0 = existence check
void signal_current(int sig);                 // e.g. SIGPIPE for the calling process
// True if the current thread should abandon a blocking wait (killed, or a deliverable signal).
bool interrupted();
void deliver_signals(arch::InterruptFrame* user_frame); // before returning to user mode
int sys_sigaction(int sig, uint64_t uact, uint64_t uold);
int sys_sigprocmask(int how, uint64_t uset, uint64_t uold);
int sys_sigpending(uint64_t uset);
int sys_sigsuspend(uint64_t mask);
int64_t sys_sigreturn(arch::InterruptFrame* frame);

// internal (scheduler lock held)
Process* find_locked(int pid);
void kill_locked(Process* p, int code);
void post_signal_locked(Process* p, int sig, const mos_siginfo* info);

} // namespace proc
