// Preemptive priority round-robin scheduler with per-CPU run queues.
//
// Each CPU has its own queue per priority level. Placement: a ready thread goes to
// its last CPU unless another allowed CPU is less loaded (load = queued + running).
// Picking keeps priorities strict machine-wide: a CPU first takes higher-priority work
// queued anywhere, then its own queue, then steals from the busiest CPU when idle.
// Every BALANCE_TICKS each CPU pulls one thread from a CPU with at least two more
// queued threads. Threads carry an affinity mask.
//
// Locking (all locks are taken with interrupts disabled):
//  - Each run queue has its own lock. A CPU holds its run-queue lock across
//    switch_context; the thread that runs next releases it (finish_switch). Timer
//    ticks, preemption, yields, balancing and stealing take only run-queue locks, so
//    CPUs schedule without touching a shared lock. A CPU holds at most one run-queue
//    lock and only try-locks a second one (stealing, balancing), so they cannot
//    deadlock.
//  - g_lock (sched::lock) protects wait queues, the sleep list, the thread list and
//    the Blocked/Sleeping/Dead transitions. Order: g_lock before a run-queue lock.
//    A thread that blocks drops g_lock before switching and takes it back after.
//  - Thread::on_cpu is set while a thread's context is live on a CPU. A thread woken
//    or preempted onto a queue is not picked until its old CPU has saved its context
//    and cleared on_cpu; that CPU then kicks the queue's CPU.
#include "sched/sched.h"
#include "proc/process.h"
#include "arch/arch.h"
#include "arch/sigframe.h"
#include "core/spinlock.h"
#include "core/time.h"
#include "core/log.h"
#include "core/new.h"
#include "mm/mm.h"
#include "mos_common.h"

extern "C" void switch_context(uint64_t* save, uint64_t next);
extern "C" uint64_t boot_stack_top[];

namespace sched {

static kern::Spinlock g_lock;
struct RunQueue {
    kern::Spinlock lock;
    List q[PRIO_LEVELS];
    int queued;
};
static RunQueue g_rqs[arch::MAX_CPUS];
static constexpr int BALANCE_TICKS = 50;
static uint64_t g_steals, g_balance_moves, g_migrations;
static List g_sleepers;          // sorted by wake_tick
static uint64_t g_next_wake = ~0ull; // wake_tick of the first sleeper
static List g_all;
static List g_reap;              // dead threads awaiting stack release
static WaitQueue g_reaper_wq;
static int g_next_tid = 1;
static int g_nthreads;
alignas(16) static uint8_t g_fx_template[arch::FPU_STATE_SIZE];
static Thread* g_prev[arch::MAX_CPUS]; // thread switched away from, for finish_switch
static bool g_debug_on[arch::MAX_CPUS]; // a process's watchpoints are in this CPU's debug registers

// The debug registers for thread t about to run on cpu: its process's watchpoints, unless it
// is stepping over a watched access (interrupts disabled).
static void load_debug(int cpu, Thread* t) {
    proc::Process* p = t->user ? t->process : nullptr;
    if (p && p->watch_on && !t->watch_step) {
        arch::debug_load(p->watch);
        g_debug_on[cpu] = true;
#if defined(__arm__)
    } else if (p && t->watch_step && t->step_at) { // ARMv7: a breakpoint stands in for the single step
        if (g_debug_on[cpu]) arch::debug_load(nullptr);
        arch::debug_load_step(t->step_at);
        g_debug_on[cpu] = true;
#endif
    } else if (g_debug_on[cpu]) {
        arch::debug_load(nullptr);
        g_debug_on[cpu] = false;
    }
}

void reload_debug() {
    uint64_t f = arch::irq_save();
    load_debug(arch::this_cpu()->id, current());
    arch::irq_restore(f);
}

Thread* current() { return arch::this_cpu()->current; }

uint64_t lock() {
    uint64_t f = arch::irq_save();
    g_lock.lock();
    return f;
}
void unlock(uint64_t f) {
    g_lock.unlock();
    arch::irq_restore(f);
}

static void count(uint64_t& c) { __atomic_fetch_add(&c, 1, __ATOMIC_RELAXED); }
static int queued_of(int cpu) { return __atomic_load_n(&g_rqs[cpu].queued, __ATOMIC_RELAXED); }
static bool on_cpu(const Thread* t) { return __atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE); }

// A CPU that is halted in its idle loop is woken with a reschedule IPI when work is
// queued for it (or when a higher-priority thread is queued for a busy CPU).
static bool g_resched_pending[arch::MAX_CPUS];
static void reschedule(bool holding_g);

static bool cpu_usable(int i) {
    arch::Cpu& c = arch::g_cpus[i];
    return c.idle && (i == 0 || c.online);
}
static bool allowed(const Thread* t, int cpu) {
    return (__atomic_load_n(&t->affinity, __ATOMIC_RELAXED) >> cpu) & 1;
}
static int cpu_load(int i) {
    arch::Cpu& c = arch::g_cpus[i];
    Thread* cur = __atomic_load_n(&c.current, __ATOMIC_RELAXED);
    return queued_of(i) + (cur && cur != c.idle ? 1 : 0);
}

uint64_t online_mask() {
    uint64_t m = 0;
    for (int i = 0; i < arch::MAX_CPUS; i++)
        if (cpu_usable(i)) m |= 1ull << i;
    return m;
}

static int choose_cpu(const Thread* t) {
    int prev = t->cpu, best = -1, best_load = 1 << 30;
    for (int i = 0; i < arch::MAX_CPUS; i++) {
        if (!cpu_usable(i) || !allowed(t, i)) continue;
        int l = cpu_load(i);
        if (l < best_load) { best = i; best_load = l; }
    }
    if (best < 0) return arch::this_cpu()->id; // affinity names no online CPU (cannot happen via set_affinity)
    if (prev >= 0 && prev < arch::MAX_CPUS && cpu_usable(prev) && allowed(t, prev) && cpu_load(prev) <= best_load)
        return prev; // stay where the caches are warm
    return best;
}

static void kick_cpu(int cpu) {
    if (cpu == arch::this_cpu()->id) return;
    if (__atomic_exchange_n(&g_resched_pending[cpu], true, __ATOMIC_ACQ_REL)) return;
    arch::send_resched_ipi(cpu);
}

// With the thread's run-queue lock held.
static void rq_remove_locked(Thread* t) {
    RunQueue& rq = g_rqs[t->rq_cpu];
    rq.q[t->priority].remove(&t->run_link);
    __atomic_store_n(&rq.queued, rq.queued - 1, __ATOMIC_RELAXED);
    __atomic_store_n(&t->rq_cpu, -1, __ATOMIC_RELAXED);
}

static void rq_add_locked(int cpu, Thread* t) {
    RunQueue& rq = g_rqs[cpu];
    rq.q[t->priority].push_back(&t->run_link);
    __atomic_store_n(&rq.queued, rq.queued + 1, __ATOMIC_RELAXED);
    __atomic_store_n(&t->rq_cpu, cpu, __ATOMIC_RELAXED);
}

// Makes t Ready on the best CPU's queue. The caller holds no run-queue lock.
static void enqueue(Thread* t) {
    t->state = State::Ready;
    int cpu = choose_cpu(t);
    if (cpu != t->cpu && t->cpu >= 0) count(g_migrations);
    g_rqs[cpu].lock.lock();
    rq_add_locked(cpu, t);
    g_rqs[cpu].lock.unlock();
    arch::Cpu& c = arch::g_cpus[cpu];
    Thread* cur = __atomic_load_n(&c.current, __ATOMIC_RELAXED);
    if (cur == c.idle || (cur && t->priority < cur->priority)) kick_cpu(cpu);
}

static int best_queued_prio(int cpu) {
    for (int p = 0; p < PRIO_LEVELS; p++)
        if (!g_rqs[cpu].q[p].empty()) return p;
    return PRIO_LEVELS;
}

// May `me` take t? Not while t's context is still live on another CPU.
static bool takeable(const Thread* t, int me) {
    return allowed(t, me) && (!on_cpu(t) || t == arch::this_cpu()->current);
}

// First thread on (cpu, prio) that `me` may take, removed from its queue. The caller
// holds cpu's run-queue lock.
static Thread* take_from(int cpu, int prio, int me, bool from_tail) {
    List& l = g_rqs[cpu].q[prio];
    if (from_tail) {
        for (ListNode* n = l.head.prev; n != &l.head; n = n->prev) {
            Thread* t = container_of(n, Thread, run_link);
            if (takeable(t, me)) { rq_remove_locked(t); return t; }
        }
    } else {
        list_for_each(n, l) {
            Thread* t = container_of(n, Thread, run_link);
            if (takeable(t, me)) { rq_remove_locked(t); return t; }
        }
    }
    return nullptr;
}

// Steal from another CPU's queue if its lock is free (never waits: we hold our own).
static Thread* steal(int cpu, int pmin, int pmax, int me, bool from_tail) {
    if (!queued_of(cpu) || !g_rqs[cpu].lock.try_lock()) return nullptr;
    Thread* t = nullptr;
    for (int p = pmin; p < pmax && !t; p++) t = take_from(cpu, p, me, from_tail);
    g_rqs[cpu].lock.unlock();
    if (t) count(g_steals);
    return t;
}

// With our own run-queue lock held.
static Thread* pick_locked() {
    int me = arch::this_cpu()->id;
    int own = best_queued_prio(me);
    // strict priority across CPUs: higher-priority work queued elsewhere comes first
    for (int i = 0; i < arch::MAX_CPUS && own > 0; i++) {
        if (i == me) continue;
        if (Thread* t = steal(i, 0, own, me, false)) return t;
    }
    if (own < PRIO_LEVELS)
        if (Thread* t = take_from(me, own, me, false)) return t;
    // nothing here: steal from the busiest CPU
    int busiest = -1, most = 0;
    for (int i = 0; i < arch::MAX_CPUS; i++)
        if (i != me && queued_of(i) > most) { most = queued_of(i); busiest = i; }
    if (busiest < 0) return nullptr;
    return steal(busiest, 0, PRIO_LEVELS, me, true);
}

static bool work_for(int me) {
    for (int i = 0; i < arch::MAX_CPUS; i++)
        if (queued_of(i)) return true; // ours, or perhaps stealable
    (void)me;
    return false;
}

// Periodic balancing: pull one thread from a CPU with at least two more queued threads.
static void balance(int me) {
    int busiest = -1, most = queued_of(me) + 1;
    for (int i = 0; i < arch::MAX_CPUS; i++)
        if (i != me && queued_of(i) > most) { most = queued_of(i); busiest = i; }
    if (busiest < 0) return;
    RunQueue& rq = g_rqs[me];
    rq.lock.lock();
    if (g_rqs[busiest].lock.try_lock()) {
        Thread* t = nullptr;
        for (int p = PRIO_LEVELS - 1; p >= 0 && !t; p--) t = take_from(busiest, p, me, true);
        g_rqs[busiest].lock.unlock();
        if (t) {
            rq_add_locked(me, t);
            count(g_balance_moves);
        }
    }
    rq.lock.unlock();
}

int set_affinity(Thread* t, uint64_t mask) {
    mask &= online_mask();
    if (!mask) return -MOS_EINVAL;
    uint64_t f = arch::irq_save();
    __atomic_store_n(&t->affinity, mask, __ATOMIC_RELAXED);
    // queued on a CPU it may no longer use: move it
    for (;;) {
        int q = __atomic_load_n(&t->rq_cpu, __ATOMIC_RELAXED);
        if (q < 0) break;
        g_rqs[q].lock.lock();
        if (t->rq_cpu != q) { g_rqs[q].lock.unlock(); continue; }
        bool move = !allowed(t, q);
        if (move) rq_remove_locked(t);
        g_rqs[q].lock.unlock();
        if (move) enqueue(t);
        break;
    }
    if (t == current()) {
        if (!allowed(t, t->cpu)) {
            t->slice = 0;
            reschedule(false);
        }
    } else if (t->state == State::Running && !allowed(t, t->cpu)) {
        kick_cpu(t->cpu); // its CPU reschedules and re-places it
    }
    arch::irq_restore(f);
    return 0;
}

void get_stats(SchedStats* out) {
    out->steals = __atomic_load_n(&g_steals, __ATOMIC_RELAXED);
    out->balance_moves = __atomic_load_n(&g_balance_moves, __ATOMIC_RELAXED);
    out->migrations = __atomic_load_n(&g_migrations, __ATOMIC_RELAXED);
    static_assert(sizeof out->queued / sizeof out->queued[0] == arch::MAX_CPUS);
    for (int i = 0; i < arch::MAX_CPUS; i++) out->queued[i] = queued_of(i);
}

// Runs in the thread that has just been switched to, interrupts disabled, with this
// CPU's run-queue lock held; releases it.
static void finish_switch() {
    arch::Cpu* c = arch::this_cpu();
    Thread* prev = g_prev[c->id];
    g_prev[c->id] = nullptr;
    bool dead = false;
    int kick = -1;
    if (prev) {
        dead = prev->state == State::Dead;
        // woken or preempted onto another CPU's queue while still live here
        int q = __atomic_load_n(&prev->rq_cpu, __ATOMIC_RELAXED);
        if (!dead && q >= 0 && q != c->id) kick = q;
        __atomic_store_n(&prev->on_cpu, false, __ATOMIC_RELEASE); // context saved
    }
    g_rqs[c->id].lock.unlock();
    if (kick >= 0) kick_cpu(kick);
    if (dead) {
        g_lock.lock();
        g_reap.push_back(&prev->run_link);
        wake_one_locked(&g_reaper_wq);
        g_lock.unlock();
    }
}

extern "C" void sched_finish_switch() {
    finish_switch();
    arch::sti();
}

// Core switch, interrupts disabled. holding_g: the caller holds g_lock (it has just
// made the current thread Blocked, Sleeping or Dead); it is dropped while switching
// and held again on return.
static void reschedule(bool holding_g) {
    arch::Cpu* c = arch::this_cpu();
    Thread* cur = c->current;
    bool requeue = cur->state == State::Running;
    if (holding_g) g_lock.unlock();
    // Strict priority between levels, round robin within a level.
    if (requeue) {
        if (cur != c->idle) enqueue(cur);
        else cur->state = State::Ready;
    }
    RunQueue& rq = g_rqs[c->id];
    rq.lock.lock();
    Thread* next = pick_locked();
    if (!next) next = c->idle;
    if (next == cur) {
        cur->state = State::Running;
        rq.lock.unlock();
        if (holding_g) g_lock.lock();
        return;
    }
    next->state = State::Running;
    next->cpu = c->id;
    next->slice = TIME_SLICE_TICKS;
    __atomic_store_n(&next->on_cpu, true, __ATOMIC_RELAXED);
    __atomic_store_n(&c->current, next, __ATOMIC_RELAXED);
    arch::thread_set_kernel_stack(c, next->kstack_top);
    if (next->process) mm::switch_space(next->process->as);
    else mm::switch_space(mm::kernel_space());
    if (cur->user) {
        arch::fpu_save(cur->fxstate);
        cur->fs_base = arch::tls_read();
    }
    if (next->user) {
        arch::fpu_restore(next->fxstate);
        arch::tls_write(next->fs_base);
    }
    load_debug(c->id, next);
    g_prev[c->id] = cur;
    switch_context(&cur->rsp, next->rsp);
    finish_switch();
    if (holding_g) g_lock.lock();
}

void schedule() {
    uint64_t f = arch::irq_save();
    reschedule(false);
    arch::irq_restore(f);
}

void yield() {
    uint64_t f = arch::irq_save();
    current()->slice = 0;
    reschedule(false);
    arch::irq_restore(f);
}

static Thread* alloc_thread(const char* name, int prio) {
    void* mem = mm::kmalloc_aligned(sizeof(Thread), 16);
    if (!mem) return nullptr;
    Thread* t = new (mem) Thread();
    strlcpy(t->name, name, sizeof t->name);
    t->priority = prio < 0 ? 0 : prio >= PRIO_LEVELS ? PRIO_LEVELS - 1 : prio;
    t->kstack_top = mm::alloc_kernel_stack(KSTACK_PAGES, &t->kstack_base);
    memcpy(t->fxstate, g_fx_template, arch::FPU_STATE_SIZE);
    t->detached = true;
    uint64_t f = lock();
    t->tid = g_next_tid++;
    g_all.push_back(&t->all_link);
    g_nthreads++;
    unlock(f);
    return t;
}

Thread* create_kernel_thread(const char* name, void (*fn)(void*), void* arg, int prio) {
    Thread* t = alloc_thread(name, prio);
    if (!t) return nullptr;
    t->rsp = arch::thread_init_kernel(t->kstack_top, fn, arg);
    return t;
}

Thread* create_user_thread(proc::Process* p, const char* name, uint64_t rip, uint64_t rsp, uint64_t arg) {
    Thread* t = alloc_thread(name, PRIO_NORMAL);
    if (!t) return nullptr;
    t->user = true;
    t->process = p;
    arch::InterruptFrame* fr;
    t->rsp = arch::thread_init_user(t->kstack_top, &fr);
    arch::frame_init_user(fr, rip, rsp, arg);
    return t;
}

Thread* create_user_thread_from(proc::Process* p, const char* name, const arch::InterruptFrame& frame,
                                const uint8_t* fxstate, uint64_t fs_base) {
    Thread* t = create_user_thread(p, name, arch::frame_pc(&frame), arch::frame_sp(&frame), 0);
    if (!t) return nullptr;
    auto* fr = arch::thread_user_frame(t->kstack_top);
    *fr = frame;
    arch::frame_sanitize_user(fr);
    memcpy(t->fxstate, fxstate, arch::FPU_STATE_SIZE);
    t->fs_base = fs_base;
    return t;
}

void fpu_reset() { arch::fpu_restore(g_fx_template); }

void start(Thread* t) {
    uint64_t f = arch::irq_save();
    enqueue(t);
    arch::irq_restore(f);
}

static void update_next_wake_locked() {
    ListNode* n = g_sleepers.front();
    __atomic_store_n(&g_next_wake, n ? container_of(n, Thread, sleep_link)->wake_tick : ~0ull, __ATOMIC_RELAXED);
}

void wake_thread_locked(Thread* t, int reason) {
    if (t->state != State::Blocked && t->state != State::Sleeping) return;
    if (t->state == State::Blocked && t->waiting_on) {
        t->waiting_on->waiters.remove(&t->run_link);
        t->waiting_on = nullptr;
    }
    if (t->sleep_link.linked()) {
        g_sleepers.remove(&t->sleep_link);
        update_next_wake_locked();
    }
    t->wake_reason = reason;
    enqueue(t);
}

static void add_sleeper_locked(Thread* t, uint64_t wake) {
    t->wake_tick = wake;
    bool linked = false;
    list_for_each(n, g_sleepers) {
        if (container_of(n, Thread, sleep_link)->wake_tick > wake) {
            g_sleepers.insert_before(n, &t->sleep_link);
            linked = true;
            break;
        }
    }
    if (!linked) g_sleepers.push_back(&t->sleep_link);
    update_next_wake_locked();
}

void sleep_ms(uint64_t ms) {
    uint64_t f = lock();
    Thread* t = current();
    t->state = State::Sleeping;
    add_sleeper_locked(t, kern::ticks() + ms * kern::TIMER_HZ / 1000 + 1);
    reschedule(true);
    unlock(f);
}

int block_locked(WaitQueue* wq, uint64_t timeout_ms) {
    Thread* t = current();
    t->state = State::Blocked;
    t->waiting_on = wq;
    t->wake_reason = 0;
    wq->waiters.push_back(&t->run_link);
    if (timeout_ms) add_sleeper_locked(t, kern::ticks() + timeout_ms * kern::TIMER_HZ / 1000 + 1);
    reschedule(true);
    return t->wake_reason;
}

void wake_one_locked(WaitQueue* wq) {
    ListNode* n = wq->waiters.front();
    if (n) wake_thread_locked(container_of(n, Thread, run_link), 0);
}

void wake_all_locked(WaitQueue* wq) {
    while (ListNode* n = wq->waiters.front()) wake_thread_locked(container_of(n, Thread, run_link), 0);
}

void wake_all(WaitQueue* wq) {
    uint64_t f = lock();
    wake_all_locked(wq);
    unlock(f);
}

static void resched_ipi(arch::InterruptFrame*) {
    arch::Cpu* c = arch::this_cpu();
    __atomic_store_n(&g_resched_pending[c->id], false, __ATOMIC_RELEASE);
    Thread* cur = c->current;
    bool go;
    if (cur == c->idle) go = work_for(c->id);
    else go = !allowed(cur, c->id) || best_queued_prio(c->id) < cur->priority;
    if (go) reschedule(false);
}

void on_tick(arch::InterruptFrame* frame) {
    arch::Cpu* c = arch::this_cpu();
    Thread* cur = c->current;
    if (!cur) return;
    cur->cpu_ticks++;
    if (cur == c->idle) c->idle_ticks++;
    else c->busy_ticks++;
    // A process being killed: terminate its threads when they are interrupted in user mode.
    if (arch::frame_from_user(frame) && cur->process && proc::must_exit(cur)) {
        exit_current(-1);
    }
    if (c->id == 0) {
        uint64_t now = kern::ticks();
        if (now >= __atomic_load_n(&g_next_wake, __ATOMIC_RELAXED) ||
            now >= __atomic_load_n(&proc::g_next_timer, __ATOMIC_RELAXED)) {
            g_lock.lock();
            while (ListNode* n = g_sleepers.front()) {
                Thread* t = container_of(n, Thread, sleep_link);
                if (t->wake_tick > now) break;
                wake_thread_locked(t, t->state == State::Blocked ? 1 : 0);
            }
            if (now >= proc::g_next_timer) proc::timers_expire_locked(now);
            g_lock.unlock();
        }
    }
    if ((c->idle_ticks + c->busy_ticks + (uint64_t)c->id * 7) % BALANCE_TICKS == 0) balance(c->id);
    bool resched = false;
    if (cur == c->idle) {
        resched = work_for(c->id);
    } else if (--cur->slice <= 0 || !allowed(cur, c->id)) {
        resched = true;
    }
    if (resched) reschedule(false);
}

[[noreturn]] void exit_current(int code) {
    Thread* t = current();
    t->exit_code = code;
    if (t->process) proc::on_thread_exit(t); // may tear down the address space
    uint64_t f = lock();
    (void)f;
    t->state = State::Dead;
    if (t->exit_wq) wake_all_locked(t->exit_wq);
    reschedule(true);
    kern::panic("dead thread %d rescheduled", t->tid);
}

extern "C" void sched_thread_exit_trampoline(int code) { exit_current(code); }

// Frees the kernel stacks of dead threads (cannot be done on the dying stack).
static void reaper(void*) {
    for (;;) {
        uint64_t f = lock();
        while (g_reap.empty()) block_locked(&g_reaper_wq);
        Thread* t = container_of(g_reap.pop_front(), Thread, run_link);
        bool free_struct = t->detached;
        if (free_struct) {
            g_all.remove(&t->all_link);
            g_nthreads--;
        }
        unlock(f);
        mm::free_kernel_stack(t->kstack_base, KSTACK_PAGES);
        t->kstack_base = 0;
        if (free_struct) {
            if (t->exit_wq) mm::kfree(t->exit_wq);
            mm::kfree(t);
        }
    }
}

// Release a joined (non-detached) dead thread.
void release_thread(Thread* t) {
    uint64_t f = lock();
    g_all.remove(&t->all_link);
    g_nthreads--;
    unlock(f);
    if (t->exit_wq) mm::kfree(t->exit_wq);
    mm::kfree(t);
}

static Thread* make_idle(int cpu, uint64_t stack_top) {
    void* mem = mm::kmalloc_aligned(sizeof(Thread), 16);
    Thread* t = new (mem) Thread();
    kern::ksnprintf(t->name, sizeof t->name, "idle%d", cpu);
    t->priority = PRIO_IDLE;
    t->state = State::Running;
    t->kstack_top = stack_top;
    t->cpu = cpu;
    t->on_cpu = true;
    t->detached = true;
    uint64_t f = lock();
    t->tid = g_next_tid++;
    g_all.push_back(&t->all_link);
    g_nthreads++;
    unlock(f);
    arch::Cpu* c = arch::this_cpu();
    c->idle = c->current = t;
    arch::thread_set_kernel_stack(c, stack_top);
    return t;
}

void init() {
    for (auto& rq : g_rqs)
        for (auto& q : rq.q) q.init();
    g_sleepers.init();
    g_all.init();
    g_reap.init();
    g_reaper_wq.waiters.init();
    arch::fpu_init_template(g_fx_template);
    make_idle(0, (uint64_t)boot_stack_top);
    kern::timer_tick_hook(on_tick);
    arch::set_resched_handler(resched_ipi);
    start(create_kernel_thread("reaper", reaper, nullptr, PRIO_HIGH));
    LOG("sched", "scheduler initialised (%d priority levels, %d ms slice)", PRIO_LEVELS, TIME_SLICE_TICKS);
}

void init_ap(int cpu, uint64_t stack_top) { make_idle(cpu, stack_top); }

[[noreturn]] void idle_loop() {
    int me = arch::this_cpu()->id;
    for (;;) {
        arch::cli();
        if (__atomic_load_n(&g_rqs[me].queued, __ATOMIC_RELAXED)) { // queued for us after an IRQ
            arch::sti();
            schedule();
            continue;
        }
        arch::idle_wait(); // no wake-up lost between the check and the wait
    }
}

Thread* find_thread_locked(int tid) {
    list_for_each(n, g_all) {
        Thread* t = container_of(n, Thread, all_link);
        if (t->tid == tid) return t;
    }
    return nullptr;
}

Thread* find_thread(int tid) {
    uint64_t f = lock();
    Thread* r = find_thread_locked(tid);
    unlock(f);
    return r;
}

int thread_count() { return g_nthreads; }

void dump() {
    uint64_t f = lock();
    list_for_each(n, g_all) {
        Thread* t = container_of(n, Thread, all_link);
        kern::kprintf("  tid %3d %-16s prio %d state %d cpu %d ticks %lu", t->tid, t->name, t->priority,
                      (int)t->state, t->cpu, t->cpu_ticks);
        if (t->user && t->kstack_base) {
            auto* fr = arch::thread_user_frame(t->kstack_top);
            kern::kprintf(" user pc %lx sp %lx", arch::frame_pc(fr), arch::frame_sp(fr));
        }
        kern::kprintf("\n");
    }
    unlock(f);
}

} // namespace sched
