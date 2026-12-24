// Preemptive priority round-robin scheduler with per-CPU run queues.
//
// Each CPU has its own queue per priority level. Placement: a ready thread goes to
// its last CPU unless another allowed CPU is less loaded (load = queued + running).
// Picking keeps priorities strict machine-wide: a CPU first takes higher-priority work
// queued anywhere, then its own queue, then steals from the busiest CPU when idle.
// Every BALANCE_TICKS each CPU pulls one thread from a CPU with at least two more
// queued threads. Threads carry an affinity mask.
//
// Locking: g_lock (raw spinlock, taken with interrupts disabled) protects run
// queues, wait queues, the sleep list and thread states. It is held across
// switch_context and released by the thread that runs next (sched_finish_switch),
// so a thread can never be picked by another CPU before its context is saved.
// (Splitting it per CPU is future work; the per-CPU queues give locality, affinity
// and balancing, not lock scalability.)
#include "sched/sched.h"
#include "proc/process.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/acpi.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/apic.h"
#include "core/spinlock.h"
#include "core/time.h"
#include "core/log.h"
#include "core/new.h"
#include "mm/mm.h"
#include "mos_common.h"

extern "C" void switch_context(uint64_t* save, uint64_t next);
extern "C" void kthread_trampoline();
extern "C" void uthread_trampoline();
extern "C" void fx_save(void*);
extern "C" void fx_restore(const void*);
extern "C" uint64_t boot_stack_top[];

namespace sched {

static kern::Spinlock g_lock;
struct RunQueue {
    List q[PRIO_LEVELS];
    int queued;
};
static RunQueue g_rqs[arch::MAX_CPUS];
static constexpr int BALANCE_TICKS = 50;
static uint64_t g_steals, g_balance_moves, g_migrations;
static List g_sleepers;          // sorted by wake_tick
static List g_all;
static List g_reap;              // dead threads awaiting stack release
static WaitQueue g_reaper_wq;
static int g_next_tid = 1;
static int g_nthreads;
static uint8_t g_fx_template[512] __attribute__((aligned(16)));
static Thread* g_prev_dead[arch::MAX_CPUS];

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

// A CPU that is halted in its idle loop is woken with a reschedule IPI when work is
// queued for it (or when a higher-priority thread is queued for a busy CPU).
static bool g_resched_pending[arch::MAX_CPUS];
static void reschedule_locked();

static bool cpu_usable(int i) {
    arch::Cpu& c = arch::g_cpus[i];
    return c.idle && (i == 0 || c.online);
}
static bool allowed(const Thread* t, int cpu) { return (t->affinity >> cpu) & 1; }
static int cpu_load(int i) {
    arch::Cpu& c = arch::g_cpus[i];
    return g_rqs[i].queued + (c.current && c.current != c.idle ? 1 : 0);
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

static void kick_cpu_locked(int cpu) {
    if (cpu == arch::this_cpu()->id || g_resched_pending[cpu]) return;
    g_resched_pending[cpu] = true;
    arch::lapic_send_ipi(arch::g_cpus[cpu].apic_id, arch::VEC_IPI_RESCHED);
}

static void rq_remove_locked(Thread* t) {
    g_rqs[t->rq_cpu].q[t->priority].remove(&t->run_link);
    g_rqs[t->rq_cpu].queued--;
    t->rq_cpu = -1;
}

static void enqueue_locked(Thread* t) {
    t->state = State::Ready;
    int cpu = choose_cpu(t);
    if (cpu != t->cpu && t->cpu >= 0) g_migrations++;
    g_rqs[cpu].q[t->priority].push_back(&t->run_link);
    g_rqs[cpu].queued++;
    t->rq_cpu = cpu;
    arch::Cpu& c = arch::g_cpus[cpu];
    if (c.current == c.idle || (c.current && t->priority < c.current->priority)) kick_cpu_locked(cpu);
}

static int best_queued_prio(int cpu) {
    for (int p = 0; p < PRIO_LEVELS; p++)
        if (!g_rqs[cpu].q[p].empty()) return p;
    return PRIO_LEVELS;
}

// First thread on (cpu, prio) allowed on `me`, removed from its queue.
static Thread* take_from(int cpu, int prio, int me, bool from_tail) {
    List& l = g_rqs[cpu].q[prio];
    if (from_tail) {
        for (ListNode* n = l.head.prev; n != &l.head; n = n->prev) {
            Thread* t = container_of(n, Thread, run_link);
            if (allowed(t, me)) { rq_remove_locked(t); return t; }
        }
    } else {
        list_for_each(n, l) {
            Thread* t = container_of(n, Thread, run_link);
            if (allowed(t, me)) { rq_remove_locked(t); return t; }
        }
    }
    return nullptr;
}

static Thread* pick_locked() {
    int me = arch::this_cpu()->id;
    int own = best_queued_prio(me);
    // strict priority across CPUs: higher-priority work queued elsewhere comes first
    for (int p = 0; p < own; p++)
        for (int i = 0; i < arch::MAX_CPUS; i++) {
            if (i == me || !g_rqs[i].queued) continue;
            if (Thread* t = take_from(i, p, me, false)) { g_steals++; return t; }
        }
    if (own < PRIO_LEVELS) return take_from(me, own, me, false);
    // nothing here: steal from the busiest CPU
    int busiest = -1, most = 0;
    for (int i = 0; i < arch::MAX_CPUS; i++)
        if (i != me && g_rqs[i].queued > most) { most = g_rqs[i].queued; busiest = i; }
    if (busiest < 0) return nullptr;
    for (int p = 0; p < PRIO_LEVELS; p++)
        if (Thread* t = take_from(busiest, p, me, true)) { g_steals++; return t; }
    return nullptr;
}

static bool work_for_locked(int me) {
    if (g_rqs[me].queued) return true;
    for (int i = 0; i < arch::MAX_CPUS; i++)
        if (i != me && g_rqs[i].queued) return true; // may be stealable
    return false;
}

// Periodic balancing: pull one thread from a CPU with at least two more queued threads.
static void balance_locked(int me) {
    int busiest = -1, most = g_rqs[me].queued + 1;
    for (int i = 0; i < arch::MAX_CPUS; i++)
        if (i != me && g_rqs[i].queued > most) { most = g_rqs[i].queued; busiest = i; }
    if (busiest < 0) return;
    for (int p = PRIO_LEVELS - 1; p >= 0; p--) {
        if (Thread* t = take_from(busiest, p, me, true)) {
            g_rqs[me].q[t->priority].push_back(&t->run_link);
            g_rqs[me].queued++;
            t->rq_cpu = me;
            g_balance_moves++;
            return;
        }
    }
}

int set_affinity(Thread* t, uint64_t mask) {
    uint64_t f = lock();
    mask &= online_mask();
    if (!mask) { unlock(f); return -MOS_EINVAL; }
    t->affinity = mask;
    if (t->state == State::Ready && t->rq_cpu >= 0 && !allowed(t, t->rq_cpu)) {
        rq_remove_locked(t);
        enqueue_locked(t);
    } else if (t->state == State::Running && !allowed(t, t->cpu)) {
        if (t == current()) {
            t->slice = 0;
            reschedule_locked();
        } else {
            kick_cpu_locked(t->cpu); // its CPU reschedules and re-places it
        }
    }
    unlock(f);
    return 0;
}

void get_stats(SchedStats* out) {
    uint64_t f = lock();
    out->steals = g_steals;
    out->balance_moves = g_balance_moves;
    out->migrations = g_migrations;
    static_assert(sizeof out->queued / sizeof out->queued[0] == arch::MAX_CPUS);
    for (int i = 0; i < arch::MAX_CPUS; i++) out->queued[i] = g_rqs[i].queued;
    unlock(f);
}

// Runs in the context of the thread that has just been switched to, lock held.
static void post_switch_locked() {
    arch::Cpu* c = arch::this_cpu();
    if (Thread* d = g_prev_dead[c->id]) {
        g_prev_dead[c->id] = nullptr;
        g_reap.push_back(&d->run_link);
        wake_one_locked(&g_reaper_wq);
    }
}

extern "C" void sched_finish_switch() {
    post_switch_locked();
    g_lock.unlock();
    arch::sti();
}

// Core switch. Lock held, interrupts disabled. Returns with lock held.
static void reschedule_locked() {
    arch::Cpu* c = arch::this_cpu();
    Thread* cur = c->current;
    // Strict priority between levels, round robin within a level.
    if (cur->state == State::Running) {
        if (cur != c->idle) enqueue_locked(cur);
        else cur->state = State::Ready;
    }
    Thread* next = pick_locked();
    if (!next) next = c->idle;
    if (next == cur) {
        cur->state = State::Running;
        return;
    }
    next->state = State::Running;
    next->cpu = c->id;
    next->slice = TIME_SLICE_TICKS;
    c->current = next;
    c->kernel_rsp = next->kstack_top;
    arch::tss_set_kernel_stack(c->tables.tss, next->kstack_top);
    if (next->process) mm::switch_space(next->process->as);
    else mm::switch_space(mm::kernel_space());
    if (cur->user) {
        fx_save(cur->fxstate);
        cur->fs_base = arch::rdmsr(arch::MSR_FS_BASE);
    }
    if (next->user) {
        fx_restore(next->fxstate);
        arch::wrmsr(arch::MSR_FS_BASE, next->fs_base);
    }
    if (cur->state == State::Dead) g_prev_dead[c->id] = cur;
    switch_context(&cur->rsp, next->rsp);
    post_switch_locked();
}

void schedule() {
    uint64_t f = lock();
    reschedule_locked();
    unlock(f);
}

void yield() {
    uint64_t f = lock();
    current()->slice = 0;
    reschedule_locked();
    unlock(f);
}

static Thread* alloc_thread(const char* name, int prio) {
    void* mem = mm::kmalloc_aligned(sizeof(Thread), 16);
    if (!mem) return nullptr;
    Thread* t = new (mem) Thread();
    strlcpy(t->name, name, sizeof t->name);
    t->priority = prio < 0 ? 0 : prio >= PRIO_LEVELS ? PRIO_LEVELS - 1 : prio;
    t->kstack_top = mm::alloc_kernel_stack(KSTACK_PAGES, &t->kstack_base);
    memcpy(t->fxstate, g_fx_template, 512);
    t->detached = true;
    uint64_t f = lock();
    t->tid = g_next_tid++;
    g_all.push_back(&t->all_link);
    g_nthreads++;
    unlock(f);
    return t;
}

static void push(uint64_t*& sp, uint64_t v) { *--sp = v; }

Thread* create_kernel_thread(const char* name, void (*fn)(void*), void* arg, int prio) {
    Thread* t = alloc_thread(name, prio);
    if (!t) return nullptr;
    uint64_t* sp = (uint64_t*)t->kstack_top;
    push(sp, 0);                       // alignment / fake return
    push(sp, (uint64_t)kthread_trampoline);
    push(sp, 0);                       // rbx
    push(sp, 0);                       // rbp
    push(sp, (uint64_t)fn);            // r12
    push(sp, (uint64_t)arg);           // r13
    push(sp, 0);                       // r14
    push(sp, 0);                       // r15
    t->rsp = (uint64_t)sp;
    return t;
}

Thread* create_user_thread(proc::Process* p, const char* name, uint64_t rip, uint64_t rsp, uint64_t arg) {
    Thread* t = alloc_thread(name, PRIO_NORMAL);
    if (!t) return nullptr;
    t->user = true;
    t->process = p;
    auto* fr = (arch::InterruptFrame*)(t->kstack_top - sizeof(arch::InterruptFrame));
    memset(fr, 0, sizeof *fr);
    fr->rip = rip;
    fr->cs = arch::USER_CS;
    fr->rflags = 0x202;
    fr->rsp = rsp;
    fr->ss = arch::USER_DS;
    fr->rdi = arg;
    uint64_t* sp = (uint64_t*)fr;
    push(sp, (uint64_t)uthread_trampoline);
    for (int i = 0; i < 6; i++) push(sp, 0);
    t->rsp = (uint64_t)sp;
    return t;
}

Thread* create_user_thread_from(proc::Process* p, const char* name, const arch::InterruptFrame& frame,
                                const uint8_t* fxstate, uint64_t fs_base) {
    Thread* t = create_user_thread(p, name, frame.rip, frame.rsp, 0);
    if (!t) return nullptr;
    auto* fr = (arch::InterruptFrame*)(t->kstack_top - sizeof(arch::InterruptFrame));
    *fr = frame;
    fr->cs = arch::USER_CS;
    fr->ss = arch::USER_DS;
    fr->rflags = (frame.rflags & 0x40DD5) | 0x202;
    memcpy(t->fxstate, fxstate, 512);
    t->fs_base = fs_base;
    return t;
}

void fpu_reset() { fx_restore(g_fx_template); }

void start(Thread* t) {
    uint64_t f = lock();
    enqueue_locked(t);
    unlock(f);
}

void wake_thread_locked(Thread* t, int reason) {
    if (t->state != State::Blocked && t->state != State::Sleeping) return;
    if (t->state == State::Blocked && t->waiting_on) {
        t->waiting_on->waiters.remove(&t->run_link);
        t->waiting_on = nullptr;
    }
    if (t->sleep_link.linked()) g_sleepers.remove(&t->sleep_link);
    t->wake_reason = reason;
    enqueue_locked(t);
}

static void add_sleeper_locked(Thread* t, uint64_t wake) {
    t->wake_tick = wake;
    list_for_each(n, g_sleepers) {
        if (container_of(n, Thread, sleep_link)->wake_tick > wake) {
            g_sleepers.insert_before(n, &t->sleep_link);
            return;
        }
    }
    g_sleepers.push_back(&t->sleep_link);
}

void sleep_ms(uint64_t ms) {
    uint64_t f = lock();
    Thread* t = current();
    t->state = State::Sleeping;
    add_sleeper_locked(t, kern::ticks() + ms * kern::TIMER_HZ / 1000 + 1);
    reschedule_locked();
    unlock(f);
}

int block_locked(WaitQueue* wq, uint64_t timeout_ms) {
    Thread* t = current();
    t->state = State::Blocked;
    t->waiting_on = wq;
    t->wake_reason = 0;
    wq->waiters.push_back(&t->run_link);
    if (timeout_ms) add_sleeper_locked(t, kern::ticks() + timeout_ms * kern::TIMER_HZ / 1000 + 1);
    reschedule_locked();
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
    g_lock.lock();
    g_resched_pending[c->id] = false;
    Thread* cur = c->current;
    bool go = false;
    if (cur == c->idle) go = work_for_locked(c->id);
    else go = !allowed(cur, c->id) || best_queued_prio(c->id) < cur->priority;
    if (go) reschedule_locked();
    g_lock.unlock();
}

void on_tick(arch::InterruptFrame* frame) {
    arch::Cpu* c = arch::this_cpu();
    Thread* cur = c->current;
    if (!cur) return;
    cur->cpu_ticks++;
    if (cur == c->idle) c->idle_ticks++;
    else c->busy_ticks++;
    // A process being killed: terminate its threads when they are interrupted in user mode.
    if ((frame->cs & 3) && cur->process && cur->process->killed) {
        exit_current(-1);
    }
    g_lock.lock();
    if (c->id == 0) {
        uint64_t now = kern::ticks();
        while (ListNode* n = g_sleepers.front()) {
            Thread* t = container_of(n, Thread, sleep_link);
            if (t->wake_tick > now) break;
            wake_thread_locked(t, t->state == State::Blocked ? 1 : 0);
        }
        if (now >= proc::g_next_timer) proc::timers_expire_locked(now);
    }
    if ((c->idle_ticks + c->busy_ticks + (uint64_t)c->id * 7) % BALANCE_TICKS == 0) balance_locked(c->id);
    bool resched = false;
    if (cur == c->idle) {
        resched = work_for_locked(c->id);
    } else if (--cur->slice <= 0 || !allowed(cur, c->id)) {
        resched = true;
    }
    if (resched) reschedule_locked();
    g_lock.unlock();
}

[[noreturn]] void exit_current(int code) {
    Thread* t = current();
    t->exit_code = code;
    if (t->process) proc::on_thread_exit(t); // may tear down the address space
    uint64_t f = lock();
    (void)f;
    t->state = State::Dead;
    if (t->exit_wq) wake_all_locked(t->exit_wq);
    reschedule_locked();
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
    t->detached = true;
    uint64_t f = lock();
    t->tid = g_next_tid++;
    g_all.push_back(&t->all_link);
    g_nthreads++;
    unlock(f);
    arch::Cpu* c = arch::this_cpu();
    c->idle = c->current = t;
    c->kernel_rsp = stack_top;
    arch::tss_set_kernel_stack(c->tables.tss, stack_top);
    return t;
}

void init() {
    for (auto& rq : g_rqs)
        for (auto& q : rq.q) q.init();
    g_sleepers.init();
    g_all.init();
    g_reap.init();
    g_reaper_wq.waiters.init();
    asm volatile("fninit");
    fx_save(g_fx_template);
    *(uint32_t*)(g_fx_template + 24) = 0x1F80; // MXCSR default
    make_idle(0, (uint64_t)boot_stack_top);
    kern::timer_tick_hook(on_tick);
    arch::set_handler(arch::VEC_IPI_RESCHED, resched_ipi);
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
        asm volatile("sti; hlt" ::: "memory"); // no wake-up lost between the check and hlt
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
            auto* fr = (arch::InterruptFrame*)(t->kstack_top - sizeof(arch::InterruptFrame));
            kern::kprintf(" user rip %lx rsp %lx", fr->rip, fr->rsp);
        }
        kern::kprintf("\n");
    }
    unlock(f);
}

} // namespace sched
