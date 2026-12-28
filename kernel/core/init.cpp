// Late kernel initialisation (after memory, interrupts and the timer are up).
#include "core/log.h"
#include "core/kernel.h"
#include "core/ktest.h"
#include "arch/arch.h"
#include "drivers/devices.h"
#include "sched/sched.h"
#include "proc/process.h"
#include "syscall/syscall.h"
#include "drivers/console.h"
#include "drivers/block.h"
#include "drivers/rtc.h"
#include "drivers/pci.h"
#include "drivers/virtio.h"
#include "drivers/usb.h"
#include "mm/mm.h"
#include "mos_common.h"
#include "fs/vfs.h"
#include "gui/fbcon.h"
#include "ipc/ipc.h"
#include <mos/mosfs.h>

namespace kern {

void subsystems_late_init();  // weak-style hook list: GUI, input, network (core/subsystems.cpp)

// The loader's in-memory copy of the boot disk's MOSFS partition (UEFI, BOOT.CFG ramdisk=1):
// used when no driver found the boot disk itself. Changes are lost at power-off.
static int rd_read(dev::BlockDevice* d, uint64_t lba, uint32_t count, void* buf) {
    memcpy(buf, (uint8_t*)d->priv + lba * 512, (size_t)count * 512);
    return 0;
}
static int rd_write(dev::BlockDevice* d, uint64_t lba, uint32_t count, const void* buf) {
    memcpy((uint8_t*)d->priv + lba * 512, buf, (size_t)count * 512);
    return 0;
}
static dev::BlockDevice g_ramdisk;

static dev::BlockDevice* ramdisk_root() {
    if (!g_bootinfo.ramdisk_size) return nullptr;
    memcpy(g_ramdisk.name, "rd0", 4);
    g_ramdisk.sectors = g_bootinfo.ramdisk_size / 512;
    g_ramdisk.part_type = 0x4D;
    g_ramdisk.read = rd_read;
    g_ramdisk.write = rd_write;
    g_ramdisk.priv = mm::phys_to_virt(g_bootinfo.ramdisk_addr);
    dev::block_register(&g_ramdisk);
    kprintf("[init] boot disk not accessible: using the loader's RAM copy of the root file system "
            "(changes are not saved)\n");
    return &g_ramdisk;
}

static void mount_root() {
    dev::BlockDevice* root = dev::block_find_partition(0x4D);
    if (!root) root = ramdisk_root();
    if (!root) {
        kprintf("[init] no MOSFS partition (type 0x4D) found; running without a root file system\n");
        return;
    }
    kprintf("[init] root file system on %s\n", root->name);
    int r = fs::mosfs_mount_device("/", root->name);
    if (r) kprintf("[init] mounting %s failed: %d\n", root->name, r);
    else if (root != &g_ramdisk && g_bootinfo.ramdisk_size) { // the loader's copy was not needed
        mm::pmm_add_region(g_bootinfo.ramdisk_addr, g_bootinfo.ramdisk_size);
        LOG("init", "released the unused RAM disk (%lu MiB)", g_bootinfo.ramdisk_size >> 20);
        g_bootinfo.ramdisk_size = 0;
    }
}

// The boot splash: the bar creeps on while /bin/init starts the window system; if nobody
// has taken the screen after 15 s (a text-only system), the console shows the log.
static void splash_watch(void*) {
    for (int i = 0; i < 150 && gui::fbcon_splash_active(); i++) {
        sched::sleep_ms(100);
        gui::fbcon_progress_tick();
    }
    ipc::splash_finish();
}

static void kinit(void*) {
    dev::rtc::init();
    dev::probe_storage();       // disks must be known before the root mount
    gui::fbcon_progress(40, 50);
    mount_root();
    fs::devfs_init();
    fs::procfs_init();
    arch::power_button_init(sys::power_button_pressed);
    gui::fbcon_progress(50, 65);
    fs::fsx_automount();       // FAT, ext and NTFS partitions at /mnt/<device>
    gui::fbcon_progress(65, 80);
    subsystems_late_init();
    gui::fbcon_progress(80, 90);
    proc::background_start();   // kpaged: page-out ahead of need, MAP_SHARED write-back
    if (test_mode()) {
        int failed = ktest_run_all("late");
        proc::background_stop();
        fs::sync_all();
        fs::fsx_shutdown();
        dev::devices_shutdown();
        if (failed) panic("%d late kernel test(s) failed", failed);
        kprintf("KTEST-DONE\n");
        qemu_exit(0);
        return;
    }
    kprintf("MOS: boot OK\n");
    gui::fbcon_progress(90, 100);
    if (gui::fbcon_splash_active()) sched::start(sched::create_kernel_thread("splash", splash_watch, nullptr));
    const char* argv[] = {"init", nullptr};
    const char* envp[] = {"PATH=/bin:/usr/bin", "HOME=/home", "TERM=mos", nullptr};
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
    ipc::splash_finish();
    kprintf("[init] init exited with status %d\n", status);
    proc::background_stop();
    fs::sync_all();
    fs::fsx_shutdown();
    dev::devices_shutdown();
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
