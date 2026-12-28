// Scheduler, synchronisation, SMP and user-mode integration tests ("late" stage).
#include "core/ktest.h"
#include "core/time.h"
#include "sched/sched.h"
#include "sched/sync.h"
#include "proc/process.h"
#include "arch/arch.h"
#include "mos_common.h"


namespace {

sched::Mutex g_mu;
volatile long g_count;
volatile int g_done;
volatile uint64_t g_cpu_mask;
sched::Semaphore g_sem(0);

void counter_thread(void*) {
    for (int i = 0; i < 5000; i++) {
        g_mu.lock();
        long v = g_count;
        if ((i & 63) == 0) sched::yield(); // provoke contention while holding the lock
        g_count = v + 1;
        g_mu.unlock();
        __atomic_or_fetch(&g_cpu_mask, 1ull << arch::this_cpu()->id, __ATOMIC_RELAXED);
    }
    __atomic_add_fetch(&g_done, 1, __ATOMIC_SEQ_CST);
    g_sem.up();
}

} // namespace

KTEST("late", sched_mutex_threads) {
    g_count = 0;
    g_done = 0;
    g_cpu_mask = 0;
    for (int i = 0; i < 8; i++) sched::start(sched::create_kernel_thread("ktest-counter", counter_thread, nullptr));
    for (int i = 0; i < 8; i++) KEXPECT(g_sem.down_timeout(20000));
    KEXPECT(g_done == 8);
    KEXPECT(g_count == 8 * 5000); // no lost updates: mutual exclusion holds
    // Informational only: threads that yield while holding the mutex form a convoy, so this
    // workload is serialised and may legitimately stay on one CPU. CPU spreading is checked
    // by sched_per_cpu_balance_and_affinity with independent CPU-bound threads.
    int cpus = 0;
    for (uint64_t m = g_cpu_mask; m; m &= m - 1) cpus++;
    kern::kprintf("  threads ran on %d CPU(s)\n", cpus);
    return true;
}

namespace {
sched::Semaphore g_short_sem(0), g_short_gate(0);
void short_thread(void*) {
    g_short_sem.up();
    g_short_gate.down();
}

// Runs n short-lived threads, all alive at once (so every batch needs n stacks at the same
// time), and waits until the reaper has returned their stacks.
bool run_short_threads(int n) {
    uint64_t before = mm::kstack_stats().in_use;
    for (int i = 0; i < n; i++) sched::start(sched::create_kernel_thread("ktest-short", short_thread, nullptr));
    for (int i = 0; i < n; i++)
        if (!g_short_sem.down_timeout(5000)) return false;
    for (int i = 0; i < n; i++) g_short_gate.up();
    for (int i = 0; i < 500 && mm::kstack_stats().in_use > before; i++) sched::sleep_ms(10);
    return mm::kstack_stats().in_use <= before;
}
} // namespace

// Freed kernel stacks' address ranges are reused (after a TLB shootdown), so creating and
// reaping threads does not consume the stack range.
KTEST("late", kernel_stack_reuse) {
    KEXPECT(run_short_threads(64));
    mm::KstackStats a = mm::kstack_stats();
    KEXPECT(run_short_threads(64));
    KEXPECT(run_short_threads(64));
    mm::KstackStats b = mm::kstack_stats();
    kern::kprintf("  stack range %lu KiB -> %lu KiB, reused %lu -> %lu, cached %lu -> %lu, in use %lu -> %lu\n",
                  a.span / 1024, b.span / 1024, a.reused, b.reused, a.cached, b.cached, a.in_use, b.in_use);
    KEXPECT(b.reused >= a.reused + 128 - 16);  // a few stacks of other threads may be reaped late
    // other threads may start meanwhile: allow a few new ranges, not 128
    KEXPECT(b.span - a.span <= 16 * (sched::KSTACK_PAGES + 1) * mm::PAGE_SIZE);
    return true;
}

KTEST("late", sched_sleep) {
    uint64_t t0 = kern::uptime_ms();
    sched::sleep_ms(30);
    uint64_t dt = kern::uptime_ms() - t0;
    KEXPECT(dt >= 30 && dt < 200);
    return true;
}

KTEST("late", sched_semaphore_timeout) {
    sched::Semaphore s(0);
    uint64_t t0 = kern::uptime_ms();
    KEXPECT(!s.down_timeout(20));
    KEXPECT(kern::uptime_ms() - t0 >= 20);
    s.up();
    KEXPECT(s.down_timeout(10));
    return true;
}

namespace {
sched::Mutex g_cv_mu;
sched::CondVar g_cv;
volatile int g_cv_stage;
void cv_thread(void*) {
    g_cv_mu.lock();
    while (g_cv_stage != 1) g_cv.wait(g_cv_mu);
    g_cv_stage = 2;
    g_cv.broadcast();
    g_cv_mu.unlock();
}
} // namespace

KTEST("late", sched_condvar) {
    g_cv_stage = 0;
    sched::start(sched::create_kernel_thread("ktest-cv", cv_thread, nullptr));
    sched::sleep_ms(5);
    g_cv_mu.lock();
    g_cv_stage = 1;
    g_cv.broadcast();
    while (g_cv_stage != 2) g_cv.wait(g_cv_mu);
    g_cv_mu.unlock();
    return true;
}

KTEST("late", user_process_from_disk) {
    const char* argv[] = {"utest", "hello", nullptr};
    const char* envp[] = {"MOS_TEST=1", "PATH=/bin", nullptr};
    proc::SpawnArgs a{};
    a.argv = argv;
    a.envp = envp;
    uint64_t free_before = mm::free_page_count();
    int pid = proc::spawn_path("/bin/utest", a);
    KEXPECT(pid > 0);
    int status = -1;
    int r = 0;
    for (int i = 0; i < 3000 && r == 0; i++) {
        r = proc::wait(pid, &status, MOS_WNOHANG);
        if (r == 0) sched::sleep_ms(10);
    }
    if (r == 0) {
        kern::kprintf("  utest timed out; threads:\n");
        sched::dump();
        proc::kill(pid);
        return false;
    }
    KEXPECT(r == pid);
    kern::kprintf("  utest exited with status %d\n", status);
    KEXPECT(status == 0);
    sched::sleep_ms(20); // let the reaper return kernel stacks
    int64_t leaked = (int64_t)free_before - (int64_t)mm::free_page_count();
    kern::kprintf("  pages not returned after process exit: %ld\n", leaked);
    KEXPECT(leaked < 64);
    return true;
}

KTEST("late", user_fault_kills_process) {
    // A tiny ELF whose code dereferences a kernel address: must be killed, kernel survives.
#if defined(__aarch64__)
    static const uint8_t code[] = {0xE0, 0xFF, 0xFF, 0xD2,   // movz x0, #0xffff, lsl #48
                                   0x00, 0x00, 0x40, 0xF9,   // ldr x0, [x0]
                                   0x00, 0x00, 0x00, 0x14};  // b .
    constexpr uint16_t machine = 183;                        // EM_AARCH64
#elif defined(__arm__)
    static const uint8_t code[] = {0x0F, 0x02, 0xA0, 0xE3,   // mov r0, #0xF0000000 (kernel image)
                                   0x00, 0x00, 0x90, 0xE5,   // ldr r0, [r0]
                                   0xFE, 0xFF, 0xFF, 0xEA};  // b .
    constexpr uint16_t machine = 40;                         // EM_ARM
#else
    static const uint8_t code[] = {0x48, 0xB8, 0, 0, 0, 0, 0, 0x80, 0xFF, 0xFF, // mov rax, 0xFFFF800000000000
                                   0x48, 0x8B, 0x00,                          // mov rax, [rax]
                                   0xEB, 0xFE};                               // jmp $
    constexpr uint16_t machine = 62;                         // EM_X86_64
#endif
    static uint8_t elf[4096];
    memset(elf, 0, sizeof elf);
#if defined(__arm__)
    // ELF32 header and program header
    memcpy(elf, "\x7f" "ELF\x01\x01\x01", 7);
    *(uint16_t*)(elf + 16) = 2;      // ET_EXEC
    *(uint16_t*)(elf + 18) = machine;
    *(uint32_t*)(elf + 20) = 1;
    *(uint32_t*)(elf + 24) = 0x401000; // entry
    *(uint32_t*)(elf + 28) = 52;     // phoff
    *(uint32_t*)(elf + 36) = 0x05000400; // EABI5, hard float
    *(uint16_t*)(elf + 40) = 52;
    *(uint16_t*)(elf + 42) = 32;
    *(uint16_t*)(elf + 44) = 1;
    uint8_t* ph = elf + 52;
    *(uint32_t*)(ph + 0) = 1;        // PT_LOAD
    *(uint32_t*)(ph + 4) = 0x100;    // offset
    *(uint32_t*)(ph + 8) = 0x401000; // vaddr
    *(uint32_t*)(ph + 16) = sizeof code;
    *(uint32_t*)(ph + 20) = sizeof code;
    *(uint32_t*)(ph + 24) = 5;       // R+X
#else
    // ELF header
    memcpy(elf, "\x7f" "ELF\x02\x01\x01", 7);
    *(uint16_t*)(elf + 16) = 2;      // ET_EXEC
    *(uint16_t*)(elf + 18) = machine;
    *(uint32_t*)(elf + 20) = 1;
    *(uint64_t*)(elf + 24) = 0x401000; // entry
    *(uint64_t*)(elf + 32) = 64;     // phoff
    *(uint16_t*)(elf + 52) = 64;
    *(uint16_t*)(elf + 54) = 56;
    *(uint16_t*)(elf + 56) = 1;
    // program header
    uint8_t* ph = elf + 64;
    *(uint32_t*)(ph + 0) = 1;        // PT_LOAD
    *(uint32_t*)(ph + 4) = 5;        // R+X
    *(uint64_t*)(ph + 8) = 0x1000;   // offset (code placed at file offset 0x1000? use 0x100)
    *(uint64_t*)(ph + 8) = 0x100;
    *(uint64_t*)(ph + 16) = 0x401000;
    *(uint64_t*)(ph + 32) = sizeof code;
    *(uint64_t*)(ph + 40) = sizeof code;
#endif
    memcpy(elf + 0x100, code, sizeof code);
    proc::SpawnArgs a{};
    const char* argv[] = {"fault", nullptr};
    a.argv = argv;
    int pid = proc::spawn_image("faulter", elf, sizeof elf, a);
    KEXPECT(pid > 0);
    int status = 0;
    KEXPECT(proc::wait(pid, &status, 0) == pid);
    KEXPECT(status == 128 + MOS_SIGSEGV);
    return true;
}

// Run a program from disk and wait (with a watchdog) for its exit status.
static bool run_program(const char* path, const char* const* argv, int* status, int timeout_ms) {
    const char* envp[] = {"PATH=/bin", nullptr};
    proc::SpawnArgs a{};
    a.argv = argv;
    a.envp = envp;
    int pid = proc::spawn_path(path, a);
    if (pid <= 0) return false;
    for (int t = 0; t < timeout_ms; t += 10) {
        int r = proc::wait(pid, status, MOS_WNOHANG);
        if (r == pid) return true;
        sched::sleep_ms(10);
    }
    kern::kprintf("  %s timed out\n", path);
    sched::dump();
    proc::kill(pid);
    return false;
}

KTEST("late", user_cxx_runtime) {
    const char* argv[] = {"cxxtest", nullptr};
    int status = -1;
    KEXPECT(run_program("/bin/cxxtest", argv, &status, 30000));
    kern::kprintf("  cxxtest exited with status %d\n", status);
    KEXPECT(status == 0);
    return true;
}

KTEST("late", user_fork_exec_signals) {
    const char* argv[] = {"ptest", nullptr};
    int status = -1;
    // ~60 s on the emulated Pi (its OOM test fills and copies 1 GiB): leave room
    KEXPECT(run_program("/bin/ptest", argv, &status, 180000));
    kern::kprintf("  ptest exited with status %d\n", status);
    KEXPECT(status == 0);
    return true;
}
