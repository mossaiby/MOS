// Threads and the preemptive priority scheduler (global run queue, SMP-safe).
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "core/list.h"

namespace proc { struct Process; }
namespace arch { struct InterruptFrame; }

namespace sched {

enum class State : uint8_t { Ready, Running, Blocked, Sleeping, Dead };

constexpr int PRIO_LEVELS = 4;    // 0 = highest
constexpr int PRIO_HIGH = 0, PRIO_NORMAL = 1, PRIO_LOW = 2, PRIO_IDLE = 3;
constexpr int TIME_SLICE_TICKS = 10;
constexpr size_t KSTACK_PAGES = 4;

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
    uint64_t futex_key;           // address being waited on (futex)
    // signals (proc/signal.cpp); bit (sig - 1)
    uint64_t sig_blocked = 0;
    uint64_t sig_saved_mask = 0;  // sigsuspend: mask to restore after delivery
    bool sig_suspended = false;
    arch::InterruptFrame* uframe = nullptr; // user frame of the system call in progress
    char name[24];
    alignas(16) uint8_t fxstate[512];
};

void init();                       // BSP: create idle thread from the boot context
void init_ap(int cpu, uint64_t stack_top); // AP: boot stack becomes this CPU's idle thread
[[noreturn]] void idle_loop();
Thread* current();

Thread* create_kernel_thread(const char* name, void (*fn)(void*), void* arg, int prio = PRIO_NORMAL);
// User thread entering ring 3 at rip with stack rsp, rdi = arg.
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

Thread* find_thread(int tid);
void release_thread(Thread* t);    // free a joined, dead, non-detached thread
int thread_count();
// Debug: number of threads ready per priority
void dump();

} // namespace sched
