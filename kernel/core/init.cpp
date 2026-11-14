// Late kernel initialisation (after memory, interrupts and the timer are up).
#include "core/log.h"
#include "core/kernel.h"
#include "core/ktest.h"
#include "arch/x86_64/cpu.h"

namespace kern {

[[noreturn]] void kernel_main_late() {
    kprintf("MOS: boot OK\n");
    if (test_mode()) {
        kprintf("KTEST-DONE\n");
        qemu_exit(0);
    }
    for (;;) arch::hlt();
}

} // namespace kern
