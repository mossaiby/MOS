// SMEP/SMAP enforcement, ASLR and scheduler placement tests.
#include "core/ktest.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "mm/mm.h"
#include "proc/process.h"
#include "sched/sched.h"
#include "core/time.h"
#include "mos_common.h"

extern "C" char smap_probe_insn[], smap_probe_done[];

// Reads *p; if the read faults (and the fixup is armed) returns 0xBAD.
__attribute__((noinline)) static uint64_t probe_read(const volatile uint64_t* p) {
    uint64_t v = 0xBAD;
    asm volatile(".globl smap_probe_insn\nsmap_probe_insn:\n\tmov (%1), %0\n.globl smap_probe_done\nsmap_probe_done:"
                 : "+r"(v)
                 : "r"(p)
                 : "memory");
    return v;
}

KTEST("late", smep_smap_enforced) {
    if (!arch::g_smap_enabled && !arch::g_smep_enabled) {
        kern::kprintf("  CPU has neither SMEP nor SMAP: skipped\n");
        return true;
    }
    uint64_t cr4 = arch::read_cr4();
    KEXPECT(!arch::g_smep_enabled || (cr4 & (1ull << 20)));
    KEXPECT(!arch::g_smap_enabled || (cr4 & (1ull << 21)));
    // a user page in the (otherwise empty) lower half of the kernel address space
    constexpr uint64_t VA = 0x10000000;
    uint64_t pa = mm::alloc_page();
    KEXPECT(pa && mm::map_page(mm::kernel_space(), VA, pa, mm::PTE_USER | mm::PTE_WRITE));
    uint8_t* k = mm::phys_to_virt<uint8_t>(pa);
    k[0] = 0xC3;                         // ret
    *(uint64_t*)(k + 8) = 0x1234567890ull;
    if (arch::g_smap_enabled) {
        arch::g_fixup = {(uint64_t)smap_probe_insn, (uint64_t)smap_probe_done, 0};
        uint64_t denied = probe_read((volatile uint64_t*)(VA + 8));
        arch::user_access_begin();
        uint64_t allowed = probe_read((volatile uint64_t*)(VA + 8));
        arch::user_access_end();
        int hits = arch::g_fixup.hits;
        arch::g_fixup = {0, 0, 0};
        kern::kprintf("  SMAP: without stac %lx, with stac %lx\n", denied, allowed);
        KEXPECT(denied == 0xBAD && allowed == 0x1234567890ull && hits == 1);
    }
    if (arch::g_smep_enabled) {
        arch::g_fixup = {VA, 0, 0};
        ((void (*)())VA)();              // instruction fetch from a user page: must fault
        int hits = arch::g_fixup.hits;
        arch::g_fixup = {0, 0, 0};
        kern::kprintf("  SMEP: execution of a user page faulted %d time(s)\n", hits);
        KEXPECT(hits == 1);
    }
    mm::unmap_page(mm::kernel_space(), VA);
    mm::free_page(pa);
    return true;
}

KTEST("late", aslr_layouts_differ) {
    if (!proc::g_aslr) return true;
    uint64_t stacks[4], mmaps[4], tstacks[4];
    int pids[4];
    for (int i = 0; i < 4; i++) {
        const char* argv[] = {"true", nullptr};
        proc::SpawnArgs a{};
        a.argv = argv;
        pids[i] = proc::spawn_path("/bin/echo", a);
        KEXPECT(pids[i] > 0);
        proc::Process* p = proc::find(pids[i]); // stays allocated until we wait for it
        KEXPECT(p);
        stacks[i] = p->stack_top;
        mmaps[i] = p->mmap_next;
        tstacks[i] = p->thread_stack_next;
    }
    for (int i = 0; i < 4; i++) {
        int st;
        proc::wait(pids[i], &st, 0);
    }
    int distinct = 0;
    for (int i = 0; i < 4; i++) {
        KEXPECT(stacks[i] % mm::PAGE_SIZE == 0 && stacks[i] <= proc::USER_STACK_TOP &&
                stacks[i] > proc::USER_STACK_TOP - proc::ASLR_STACK_PAGES * mm::PAGE_SIZE);
        KEXPECT(mmaps[i] >= proc::USER_MMAP_BASE && mmaps[i] < proc::USER_THREAD_STACKS);
        KEXPECT(tstacks[i] >= proc::USER_THREAD_STACKS && tstacks[i] < proc::USER_STACK_TOP - (2ull << 30));
        bool unique = true;
        for (int j = 0; j < i; j++) unique &= stacks[j] != stacks[i] && mmaps[j] != mmaps[i];
        distinct += unique;
    }
    kern::kprintf("  stack tops %lx %lx %lx %lx\n", stacks[0], stacks[1], stacks[2], stacks[3]);
    KEXPECT(distinct == 4);
    return true;
}

namespace {
volatile uint64_t g_cpu_ticks[64];
volatile int g_spinners_done;
volatile int g_pinned_bad;
void spinner(void*) {
    uint64_t end = kern::uptime_ms() + 300;
    while (kern::uptime_ms() < end) __atomic_add_fetch(&g_cpu_ticks[arch::this_cpu()->id], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_spinners_done, 1, __ATOMIC_SEQ_CST);
}
void pinned(void* arg) {
    int want = (int)(uintptr_t)arg;
    uint64_t end = kern::uptime_ms() + 100;
    while (kern::uptime_ms() < end) {
        if (arch::this_cpu()->id != want) g_pinned_bad = g_pinned_bad + 1;
        sched::yield();
    }
    __atomic_add_fetch(&g_spinners_done, 1, __ATOMIC_SEQ_CST);
}
} // namespace

KTEST("late", sched_per_cpu_balance_and_affinity) {
    int cpus = 0;
    for (uint64_t m = sched::online_mask(); m; m &= m - 1) cpus++;
    if (cpus < 2) {
        kern::kprintf("  1 CPU: skipped\n");
        return true;
    }
    // 2 busy threads per CPU spread over all CPUs
    g_spinners_done = 0;
    for (auto& t : g_cpu_ticks) t = 0;
    int n = 2 * cpus;
    for (int i = 0; i < n; i++) sched::start(sched::create_kernel_thread("spin", spinner, nullptr, sched::PRIO_LOW));
    for (int i = 0; i < 300 && g_spinners_done < n; i++) sched::sleep_ms(10);
    KEXPECT(g_spinners_done == n);
    uint64_t total = 0, least = ~0ull;
    for (int i = 0; i < cpus; i++) {
        total += g_cpu_ticks[i];
        if (g_cpu_ticks[i] < least) least = g_cpu_ticks[i];
    }
    kern::kprintf("  share of the least used CPU: %lu%%\n", total ? least * 100 / total : 0);
    KEXPECT(total && least * 100 / total >= (uint64_t)(100 / cpus / 3)); // every CPU did a fair part of the work
    // affinity: each pinned thread only ever runs on its CPU, even while yielding
    g_spinners_done = 0;
    g_pinned_bad = 0;
    for (int c = 0; c < cpus; c++) {
        sched::Thread* t = sched::create_kernel_thread("pinned", pinned, (void*)(uintptr_t)c);
        KEXPECT(sched::set_affinity(t, 1ull << c) == 0);
        sched::start(t);
    }
    for (int i = 0; i < 300 && g_spinners_done < cpus; i++) sched::sleep_ms(10);
    KEXPECT(g_spinners_done == cpus && g_pinned_bad == 0);
    // moving the running test thread itself
    sched::Thread* me = sched::current();
    uint64_t old = me->affinity;
    for (int c = cpus - 1; c >= 0; c--) {
        KEXPECT(sched::set_affinity(me, 1ull << c) == 0);
        KEXPECT(arch::this_cpu()->id == c);
    }
    KEXPECT(sched::set_affinity(me, 0) == -MOS_EINVAL);
    sched::set_affinity(me, old);
    sched::SchedStats s;
    sched::get_stats(&s);
    kern::kprintf("  steals %lu, balance moves %lu, migrations %lu\n", s.steals, s.balance_moves, s.migrations);
    return true;
}
