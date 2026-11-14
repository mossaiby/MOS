// Late kernel initialisation (after memory, interrupts and the timer are up).
#include "core/log.h"
#include "core/kernel.h"
#include "core/ktest.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "sched/sched.h"
#include "proc/process.h"
#include "syscall/syscall.h"
#include "drivers/console.h"

namespace kern {

static void kinit(void*) {
    if (test_mode()) {
        int failed = ktest_run_all("late");
        if (failed) panic("%d late kernel test(s) failed", failed);
        kprintf("KTEST-DONE\n");
        qemu_exit(0);
        return;
    }
    kprintf("MOS: boot OK\n");
}

[[noreturn]] void kernel_main_late() {
    sched::init();
    proc::init();
    sys::init();
    dev::console::init();
    arch::smp_init();
    sched::start(sched::create_kernel_thread("kinit", kinit, nullptr));
    sched::idle_loop();
}

} // namespace kern
