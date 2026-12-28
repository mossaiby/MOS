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
#if defined(__arm__)
// ARMv7: 2 GiB of user space. Image at 4 MiB (+16 MiB ASLR) up to 256 MiB, mmap from 256 MiB
// (+64 MiB), thread stacks from 1.5 GiB (+16 MiB), the main stack below 2 GiB (-16 MiB).
constexpr uint64_t USER_STACK_TOP = 0x7FFFE000ull;
constexpr uint64_t USER_STACK_SIZE = 8ull << 20;          // grows on demand up to 8 MiB
constexpr uint64_t USER_STACK_INITIAL = 64 * 1024;
constexpr uint64_t USER_MMAP_BASE = 0x10000000ull;
constexpr uint64_t USER_THREAD_STACKS = 0x60000000ull;
constexpr uint64_t ASLR_STACK_PAGES = 1ull << 12, ASLR_MMAP_PAGES = 1ull << 14, ASLR_TSTACK_PAGES = 1ull << 12;
constexpr uint64_t USER_IMAGE_BASE = 0x400000, ASLR_IMAGE_PAGES = 1ull << 12;
constexpr uint64_t USER_IMAGE_LIMIT = USER_MMAP_BASE;     // an image ends below the mmap area
#else
constexpr uint64_t USER_STACK_TOP = 0x00007FFFFFFFE000ull;
constexpr uint64_t USER_STACK_SIZE = 8ull << 20;          // grows on demand up to 8 MiB
constexpr uint64_t USER_STACK_INITIAL = 64 * 1024;
constexpr uint64_t USER_MMAP_BASE = 0x0000100000000000ull;
constexpr uint64_t USER_THREAD_STACKS = 0x0000600000000000ull;
// ASLR (per exec): the stack top moves down by up to 2^18 pages (1 GiB), the mmap and
// thread-stack bases move up by up to 2^28 / 2^24 pages, and a PIE program image moves too.
constexpr uint64_t ASLR_STACK_PAGES = 1ull << 18, ASLR_MMAP_PAGES = 1ull << 28, ASLR_TSTACK_PAGES = 1ull << 24;
// A PIE program image (ET_DYN) starts at 4 MiB plus up to 2^24 pages (64 GiB); ET_EXEC images
// stay at their link address.
constexpr uint64_t USER_IMAGE_BASE = 0x400000, ASLR_IMAGE_PAGES = 1ull << 24;
constexpr uint64_t USER_IMAGE_LIMIT = 0x00007F0000000000ull;
#endif
extern bool g_aslr;  // default on

struct Process {
    int pid;
    int ppid;
    int pgid, sid;               // process group and session (scheduler lock)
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
    uint64_t fd_cloexec;         // bit fd: close on exec (fd_lock)
    char cwd[256];
    Cred cred;                   // users and groups (cred.h)
    uint64_t mmap_next;
    uint64_t thread_stack_next;
    uint64_t stack_top;          // randomised main-thread stack top
    uint64_t image_end;          // end of loaded ELF segments
    uint64_t image_bias;         // where a PIE image went, minus its link address (0: ET_EXEC)
    uint64_t cpu_ticks;
    ListNode all_link;
    // signals (signal.cpp); protected by the scheduler lock
    mos_sigaction sigact[MOS_NSIG];
    mos_siginfo siginfo[MOS_NSIG]; // standard signals: the last generation's information
    uint64_t sig_pending;        // bit (sig - 1)
    mos_siginfo rtq[MOS_SIGQUEUE_MAX]; // real-time signals, queued in arrival order
    int rtq_n;
    int term_signal;             // signal that terminated the process (0: normal exit)
    // job control (signal.cpp); scheduler lock
    volatile bool stopped;       // threads park in deliver_signals until SIGCONT or SIGKILL
    int stop_signal;
    bool report_stop, report_cont; // not yet collected by the parent's waitpid
    sched::WaitQueue stop_wq;
    // ptrace (ptrace.cpp); scheduler lock
    int tracer;                  // pid of the tracing process (0: not traced)
    bool trace_stopped;          // one thread is in a trace stop; the others park
    bool trace_resumed;          // the tracer let it go, delivering trace_resume_sig
    bool report_trace;           // trace stop not yet collected by the tracer's waitpid
    bool report_trace_exit;      // exited; the tracer (not the parent) has not been told
    int trace_sig, trace_resume_sig;
    int trace_access;            // tracer accesses to the address space in progress
    mos_siginfo trace_info;      // why it stopped
    sched::Thread* trace_thread; // the stopped thread and its user frame
    arch::InterruptFrame* trace_frame;
    mos_watch watch[MOS_WATCH_SLOTS]; // hardware watchpoints set by the tracer
    bool watch_on;               // any of them in use (loaded on a switch to one of its threads)
    // ITIMER_REAL in ticks (0: disarmed)
    uint64_t alarm_at, alarm_interval;
    struct FileMap* filemaps;    // MAP_SHARED writable file mappings (filemap_lock)
    sched::Mutex filemap_lock;
    struct Vma* vmas;            // mmap regions in address order (vma_lock)
    kern::IrqSpinlock vma_lock;
    uint64_t vma_gen;            // bumped when a region shrinks, goes or changes protection
    // execve from a multi-threaded process: the other threads are told to exit (scheduler lock)
    bool exec_busy;
    sched::WaitQueue exec_wq;    // the exec'ing thread waits here for the others to go
};

// MAP_SHARED file mappings (filemap.cpp). Their pages come from the page cache (fs/pcache.h),
// one frame for every mapping and for read()/write(); dirty pages go back to the file on
// msync, munmap, exec and exit, and every few seconds from kpaged (swap.cpp).
int filemap_add(Process* p, uint64_t va, uint64_t len, fs::File* f, uint64_t off); // takes a file ref
int filemap_sync(Process* p, uint64_t va, uint64_t len);   // write back dirty pages in the range
void filemap_remove(Process* p, uint64_t va, uint64_t len); // write back, then forget the range
void filemap_release_all(Process* p);                       // exit / exec
int filemap_copy(Process* child, Process* parent);          // fork (shared pages stay shared)
void filemap_discard(Process* p);                           // forget without writing back
// kpaged: p's dirty pages changed at least expire_ms before now (0: all), the others counted in
// *young; p's threads may run.
uint64_t filemap_writeback(Process* p, uint64_t now, uint64_t expire_ms, uint64_t* young);
extern uint64_t g_bg_written;           // pages filemap_writeback wrote

// mmap regions (vma.cpp). Their pages are filled on first touch (demand paging): zeroed, or
// read from the file. flags: mm::PTE_USER (readable: not PROT_NONE), mm::PTE_WRITE and mm::PTE_NX. maywrite: mprotect may add write
// access (not to a shared mapping of a file opened read-only).
int vma_add(Process* p, uint64_t va, uint64_t len, uint64_t flags, fs::File* f, uint64_t off, bool shared,
            bool maywrite);                                 // takes a file ref
int vma_remove(Process* p, uint64_t va, uint64_t len);      // 0 or -MOS_ENOMEM (a split found no memory)
void vma_release_all(Process* p);                           // exit / exec
int vma_copy(Process* child, Process* parent);              // fork
// A not-present page: 1 filled, 0 not inside a region, -1 failed (no access, no memory, a
// read error). p need not be the caller (ptrace).
int vma_fault(Process* p, uint64_t addr, bool write);
bool vma_write_ok(Process* p, uint64_t addr);                // false: inside a region without write access
bool vma_covers(Process* p, uint64_t va, uint64_t len);     // the whole range lies in regions
int vma_protect(Process* p, uint64_t va, uint64_t len, uint64_t flags); // 0, -MOS_ENOMEM, -MOS_EACCES
struct VmaInfo {
    uint64_t va, len, flags;
    bool file, shared;
};
int vma_list(Process* p, VmaInfo* out, int max);
int vma_advise(Process* p, uint64_t va, uint64_t len, int advice); // MOS_MADV_NORMAL/RANDOM/SEQUENTIAL            // a snapshot, in address order
// Free memory until more than `want` pages above the user reserve are free: drop cached
// pages, write pages to swap space, then kill the largest process. False: still short, or
// me was the one killed.
bool oom_recover(Process* me, uint64_t want = 16);
extern uint64_t g_oom_kills; // processes the OOM killer chose (/proc/meminfo: OomKills)                            // process.cpp
bool vma_swappable_locked(Process* p, uint64_t va);         // vma_lock held: not a shared file page
int list_pids_locked(int* out, int max);                    // ascending (scheduler lock held)
// Swap space (swap.cpp)
int swap_in(Process* p, uint64_t va);   // 1 read back, 0 not swapped out, -1 failed
uint64_t swap_reclaim(uint64_t want);   // pages written out and freed
void swap_barrier();                    // exit/exec: after unhooking p->as, before freeing it
void swap_stats(uint64_t* total, uint64_t* used);
// The i-th swap area in use (MOS_SWAP_LIST, /proc/swaps); false past them.
bool swap_area(int i, mos_swaparea* out);
uint64_t swapped_pages(mm::AddressSpace* as);             // swap entries of as
// kpaged, a kernel thread: pages out while free memory is under the low watermark (to the
// high one), and writes dirty MAP_SHARED pages back every few seconds
void background_start();
void background_stop();    // shutdown: no more page-outs or write-backs once this returns
struct BackgroundStats {
    uint64_t low, high;    // watermarks (pages)
    uint64_t pageouts;     // pages kpaged wrote to swap space
    uint64_t written;      // pages kpaged wrote back to files
    uint64_t dirty;        // dirty MAP_SHARED pages not yet old enough (last pass)
    uint64_t dirty_limit;  // beyond this many, kpaged writes them all at once
    uint64_t limit_passes; // passes that did
};
void background_stats(BackgroundStats* out);
int64_t swapctl(uint64_t op, uint64_t arg, uint64_t out); // SYS_SWAPCTL

void init();
Process* current();          // process of the running thread (null for kernel threads)
Process* find(int pid);      // caller must not hold the sched lock

struct SpawnArgs {
    const char* const* argv;  // kernel copies, NULL-terminated
    const char* const* envp;
    fs::File* stdio[3];       // optional; inherited from parent if null
    int ppid;
    bool detach;
    uint32_t flags;           // MOS_SPAWN_PGROUP / FOREGROUND / SETSID / CTTY / INHERIT
    int pgid;                 // with MOS_SPAWN_PGROUP (0: new group)
    const mos_stat* image;    // set by spawn_path: owner/mode for setuid/setgid images
};

// Create a process from an ELF image in memory. Returns pid or -errno.
int spawn_image(const char* name, const uint8_t* elf, size_t len, const SpawnArgs& args);
// Load path from the file system and spawn it.
int spawn_path(const char* path, const SpawnArgs& args);

// pid -1: any child, 0: any in the caller's process group, < -1: any in group -pid.
// *status = exit code (128 + signal when killed); *wstatus = POSIX wait status, which also
// describes stops and continues. Returns pid, 0 (WNOHANG), -ECHILD or -EINTR.
int wait(int pid, int* status, int flags, int* wstatus = nullptr);
int kill(int pid);                            // SIGKILL
// fork(): duplicate the calling process (copy-on-write); the child resumes from `frame`
// with rax = 0. Returns the child's pid.
int fork(arch::InterruptFrame* frame);
// execve(): replace the image of the calling process. Other threads of the process exit
// first (once the new image has loaded). On success the frame is rewritten to enter the new
// program and 0 is returned.
int exec(const char* path, const char* const* argv, const char* const* envp, arch::InterruptFrame* frame);
void on_thread_exit(sched::Thread* t);        // called by sched::exit_current
[[noreturn]] void exit_process(int code);     // terminate all threads of the current process

int fd_alloc(Process* p, fs::File* f, int min_fd = 0, bool cloexec = false);
fs::File* fd_get(Process* p, int fd);         // takes a reference
int fd_close(Process* p, int fd);

int list(mos_procinfo* out, int max);
int count();

// /proc: a consistent copy of one process (false: no such pid).
struct Snapshot {
    mos_procinfo info;
    int pgid, sid;
    Cred cred;
    char cwd[256];
    int fds;                  // open descriptors
    uint64_t sig_pending, sig_blocked; // blocked: of the first thread
    int exit_code;
};
bool snapshot(int pid, Snapshot* out);
// Text like Linux's /proc/<pid>/maps (runs of present pages with the same rights) into a
// kmalloc'd buffer; returns its length or -errno.
int64_t maps_text(int pid, char** out);

// Demand paging for user stacks and copy-on-write; returns true if the fault was handled.
bool handle_user_page_fault(uint64_t addr, uint64_t err);
// Resolve a copy-on-write write fault at addr (flushes other CPUs when needed).
bool resolve_cow(Process* p, uint64_t addr);

// ---- signals (signal.cpp)
void signals_init();
// kill(2): sig 0 = existence check; pid 0 = own group, -1 = everyone, < -1 = group -pid
int send_signal(int pid, int sig, int code);
void signal_current(int sig);                 // e.g. SIGPIPE for the calling process
// True if thread t must terminate: its process is being killed, or another thread execs.
inline bool must_exit(sched::Thread* t) { return (t->process && t->process->killed) || t->exit_requested; }
// True if the current thread should abandon a blocking wait (killed, or a deliverable signal).
bool interrupted();
void deliver_signals(arch::InterruptFrame* user_frame); // before returning to user mode
int sys_sigaction(int sig, uint64_t uact, uint64_t uold);
int sys_sigaltstack(arch::InterruptFrame* frame, uint64_t unew, uint64_t uold);
int sys_sigprocmask(int how, uint64_t uset, uint64_t uold);
int sys_sigpending(uint64_t uset);
int sys_sigsuspend(uint64_t mask);
int sys_sigqueue(int pid, int sig, uint64_t value);
int sys_sigtimedwait(uint64_t uset, uint64_t uinfo, int64_t timeout_ms);
int64_t sys_sigreturn(arch::InterruptFrame* frame);

// ---- ptrace (ptrace.cpp)
int64_t sys_ptrace(int64_t req, int pid, uint64_t addr, uint64_t data);
// Enter a trace stop with signal sig (traced process, interrupts enabled); returns the signal
// the tracer wants delivered (0: none), or sig if the process is not traced or must exit.
int trace_stop(arch::InterruptFrame* fr, int sig, const mos_siginfo* info);
// System call dispatcher: a single step over a system call ended, or execve succeeded.
void trace_syscall_exit(arch::InterruptFrame* fr);
// A synchronous fault: true if it was consumed by the tracer (the thread continues), false
// to deliver *sig as usual.
bool trace_fault(arch::InterruptFrame* fr, int* sig, const mos_siginfo* info);
void trace_exit_locked(Process* p);              // p exits: release its tracees, tell its tracer
bool traced_by_unprivileged(Process* p);         // exec ignores setuid/setgid bits then
void trace_wait_access(Process* p);              // before the address space goes away

// internal (scheduler lock held)
Process* find_locked(int pid);
void kill_locked(Process* p, int code);
// false: a real-time signal found the queue full (MOS_SIGQUEUE_MAX)
bool post_signal_locked(Process* p, int sig, const mos_siginfo* info);
void signal_group_locked(int pgid, int sig);  // kernel-generated (terminal): no permission check

// ---- process groups, sessions, timers (jobs.cpp)
int setpgid(int pid, int pgid);
int getpgid(int pid);
int setsid();
int getsid(int pid);
bool group_in_session_locked(int pgid, int sid); // some member (zombies count) exists
bool group_orphaned_locked(int pgid);            // nobody outside it could continue its members
void session_ended_locked(int sid);              // the leader exited: hang up stopped jobs
// Terminal access from a background group: 0 = allowed, -EINTR = the group was sent `sig`
// (the call restarts once it is continued), -EIO = refused.
int tty_background_locked(int tty_sid, int tty_pgid, int sig);
int set_itimer(const mos_itimer* set, mos_itimer* old);
extern uint64_t g_next_timer;                    // tick of the earliest armed timer
void timers_expire_locked(uint64_t now);
List& all_locked();

} // namespace proc
