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
#include "drivers/block.h"
#include "drivers/rtc.h"
#include "drivers/pci.h"
#include "drivers/virtio.h"
#include "fs/vfs.h"
#include <mos/mosfs.h>

namespace kern {

void subsystems_late_init();  // weak-style hook list: GUI, input, network (core/subsystems.cpp)

static void mount_root() {
    dev::BlockDevice* root = dev::block_find_partition(0x4D);
    if (!root) {
        kprintf("[init] no MOSFS partition (type 0x4D) found; running without a root file system\n");
        return;
    }
    int r = fs::mosfs_mount_device("/", root->name);
    if (r) kprintf("[init] mounting %s failed: %d\n", root->name, r);
}

static void kinit(void*) {
    dev::rtc::init();
    dev::pci::enumerate();     // PCI disks must be known before the root mount
    dev::ata_init();
    dev::ahci_init();
    dev::virtio_blk_init();
    mount_root();
    fs::devfs_init();
    subsystems_late_init();
    if (test_mode()) {
        int failed = ktest_run_all("late");
        fs::sync_all();
        if (failed) panic("%d late kernel test(s) failed", failed);
        kprintf("KTEST-DONE\n");
        qemu_exit(0);
        return;
    }
    kprintf("MOS: boot OK\n");
    const char* argv[] = {"init", nullptr};
    const char* envp[] = {"PATH=/bin", "HOME=/home", "TERM=mos", nullptr};
    proc::SpawnArgs a{};
    a.argv = argv;
    a.envp = envp;
    int pid = proc::spawn_path("/bin/init", a);
    if (pid < 0) {
        kprintf("[init] cannot start /bin/init (%d)\n", pid);
        return;
    }
    int status;
    proc::wait(pid, &status, 0);
    kprintf("[init] init exited with status %d\n", status);
    fs::sync_all();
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
