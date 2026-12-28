// Threads and the preemptive priority scheduler (per-CPU run queues, SMP-safe).
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "core/list.h"
#include "arch/arch.h"

namespace proc { struct Process; }
namespace arch { struct InterruptFrame; }

namespace sched {

enum class State : uint8_t { Ready, Running, Blocked, Sleeping, Dead };

constexpr int PRIO_LEVELS = 4;    // 0 = highest
constexpr int PRIO_HIGH = 0, PRIO_NORMAL = 1, PRIO_LOW = 2, PRIO_IDLE = 3;
constexpr int TIME_SLICE_TICKS = 10;
constexpr size_t KSTACK_PAGES = 8;   // 32 KiB: the foreign file system drivers nest deep frames

struct WaitQueue {
    List waiters;
};

struct Thread {
    uint64_t rsp;                 // saved kernel stack pointer (switch_context)
    uint64_t kstack_base, kstack_top;
    int tid;
    int priority;
    State state;
    bool user;                    // has a ring-3 context
    int cpu;                      // last CPU
    int rq_cpu = -1;              // run queue the thread is on while Ready
    bool on_cpu = false;          // context live on a CPU (not yet saved by switch_context)
    uint64_t affinity = ~0ull;    // CPUs the thread may run on (bit n = CPU n)
    int slice;
    uint64_t wake_tick;
    uint64_t cpu_ticks;
    int exit_code;
    bool detached;
    proc::Process* process;       // null for pure kernel threads
    WaitQueue* waiting_on;
    ListNode run_link;            // run queue / wait queue
    ListNode sleep_link;          // sleep / timeout list
    ListNode proc_link;           // process thread list
    ListNode all_link;
    uint64_t fs_base;             // user TLS pointer
    int wake_reason;              // 0 normal, 1 timeout, 2 interrupted
    WaitQueue* exit_wq;           // joiners (joinable threads only)
    int owner_pid = 0;            // process that created a joinable thread (kept after exit)
    bool join_claimed = false;    // a joiner is waiting for it (only one may)
    uint64_t futex_key;           // address being waited on (futex)
    // signals (proc/signal.cpp); bit (sig - 1)
    uint64_t sig_blocked = 0;
    uint64_t sig_saved_mask = 0;  // sigsuspend: mask to restore after delivery
    bool sig_suspended = false;
    uint64_t sig_wait_set = 0;    // sigtimedwait: signals it takes even though they are blocked
    volatile bool exit_requested = false; // another thread of the process execs: exit at once
    uint64_t altstack_base = 0;   // sigaltstack: alternate signal stack, size 0 = none
    uint64_t altstack_size = 0;
    arch::InterruptFrame* uframe = nullptr; // user frame of the system call in progress
    bool no_readahead = false;    // reading for a MADV_RANDOM mapping: no file read-ahead
    int64_t restart_nr = -1;      // system call that returned EINTR and may be restarted
    bool trace_step = false;      // ptrace: resumed for one instruction (proc/ptrace.cpp)
    bool trace_exec = false;      // ptrace: execve succeeded, stop with SIGTRAP
    bool watch_step = false;      // ptrace: stepping over a watched access, watchpoints off
    int8_t watch_slot = -1;       // the watchpoint that access hit
    uintptr_t step_at = 0;        // ARMv7: the user address of the breakpoint ending that step
    uint64_t restart_deadline = 0; // its deadline (uptime ms), kept across the restart
    char name[24];
    alignas(16) uint8_t fxstate[arch::FPU_STATE_SIZE];
};

void init();                       // BSP: create idle thread from the boot context
void init_ap(int cpu, uint64_t stack_top); // AP: boot stack becomes this CPU's idle thread
[[noreturn]] void idle_loop();
Thread* current();
void reload_debug(); // the current thread's watchpoints changed (ptrace): reload this CPU's debug registers

Thread* create_kernel_thread(const char* name, void (*fn)(void*), void* arg, int prio = PRIO_NORMAL);
// User thread entering user mode at rip with stack rsp and the first argument register = arg.
Thread* create_user_thread(proc::Process* p, const char* name, uint64_t rip, uint64_t rsp, uint64_t arg);
// User thread resuming a copy of a saved user frame (fork); FPU state and FS base given.
Thread* create_user_thread_from(proc::Process* p, const char* name, const arch::InterruptFrame& f,
                                const uint8_t* fxstate, uint64_t fs_base);
// Load the initial FPU/SSE state into the registers of the running thread (exec, signal handlers).
void fpu_reset();
void start(Thread* t);             // make runnable
[[noreturn]] void exit_current(int code);

void yield();
void schedule();                   // pick next thread (called with interrupts enabled or from IRQ)
void sleep_ms(uint64_t ms);
void on_tick(arch::InterruptFrame* f); // timer hook (every CPU, IRQ context)

// Wait queues. block() must be called with the queue's guarding lock released atomically:
// callers use sched::lock() / unlock() as the guard.
uint64_t lock();                   // returns saved interrupt flags
void unlock(uint64_t flags);
// With sched lock held: block current on wq (releases + reacquires the lock). Timeout 0 = none.
// Returns wake_reason (0 woken, 1 timeout).
int block_locked(WaitQueue* wq, uint64_t timeout_ms = 0);
void wake_one_locked(WaitQueue* wq);
void wake_all_locked(WaitQueue* wq);
void wake_all(WaitQueue* wq);
void wake_thread_locked(Thread* t, int reason);

// CPU affinity: mask of allowed CPUs (restricted to online CPUs). Moves the thread at once
// if it is queued or running elsewhere. Returns 0 or -EINVAL (no allowed online CPU).
int set_affinity(Thread* t, uint64_t mask);
uint64_t online_mask();
struct SchedStats {
    uint64_t steals, balance_moves, migrations;
    int queued[arch::MAX_CPUS]; // per CPU
};
void get_stats(SchedStats* out);

Thread* find_thread(int tid);
Thread* find_thread_locked(int tid); // with the sched lock held
void release_thread(Thread* t);    // free a joined, dead, non-detached thread
int thread_count();
// Debug: number of threads ready per priority
void dump();

} // namespace sched
