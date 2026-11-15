// Preemptive priority round-robin scheduler with a single global run queue.
//
// Locking: g_lock (raw spinlock, taken with interrupts disabled) protects run
// queues, wait queues, the sleep list and thread states. It is held across
// switch_context and released by the thread that runs next (sched_finish_switch),
// so a thread can never be picked by another CPU before its context is saved.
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
static List g_rq[PRIO_LEVELS];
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

// Idle CPUs halt until an interrupt arrives. When work becomes ready, one idle CPU (other
// than this one) is woken with a reschedule IPI instead of waiting for its next timer tick.
static bool g_resched_pending[arch::MAX_CPUS];

static void kick_idle_cpu_locked() {
    int self = arch::this_cpu()->id;
    for (int i = 0; i < arch::g_cpu_count && i < arch::MAX_CPUS; i++) {
        arch::Cpu& c = arch::g_cpus[i];
        if (i == self || !c.online || !c.idle || c.current != c.idle) continue;
        if (g_resched_pending[i]) return;   // already on its way to pick up work
        g_resched_pending[i] = true;
        arch::lapic_send_ipi(c.apic_id, arch::VEC_IPI_RESCHED);
        return;
    }
}

static void enqueue_locked(Thread* t) {
    t->state = State::Ready;
    g_rq[t->priority].push_back(&t->run_link);
    kick_idle_cpu_locked();
}

static Thread* pick_locked() {
    for (int p = 0; p < PRIO_LEVELS; p++) {
        ListNode* n = g_rq[p].pop_front();
        if (n) return container_of(n, Thread, run_link);
    }
    return nullptr;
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
    bool work = false;
    for (int p = 0; p < PRIO_LEVELS; p++) work |= !g_rq[p].empty();
    if (c->current == c->idle && work) reschedule_locked();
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
    }
    bool resched = false;
    if (cur == c->idle) {
        for (int p = 0; p < PRIO_LEVELS; p++) resched |= !g_rq[p].empty();
    } else if (--cur->slice <= 0) {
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
    for (auto& q : g_rq) q.init();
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
    for (;;) {
        arch::sti();
        arch::hlt();
    }
}

Thread* find_thread(int tid) {
    uint64_t f = lock();
    Thread* r = nullptr;
    list_for_each(n, g_all) {
        Thread* t = container_of(n, Thread, all_link);
        if (t->tid == tid) { r = t; break; }
    }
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
