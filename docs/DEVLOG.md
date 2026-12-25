# Development Log

## 2026-11-15

**Environment.** Windows 11, WSL2 Ubuntu 26.04: GCC 16, Clang 22, NASM 3.01,
QEMU 10.2.1, GDB. Decided on host GCC in freestanding mode + own linker
scripts instead of building a cross compiler (identical code generation for a
freestanding x86-64 target, reproducible, no extra downloads).

**Phase 1 — boot.** MBR loads a 63-sector stage 2; stage 2 enables A20, reads
E820, loads the kernel through a bounce buffer using unreal mode (re-entered
after every BIOS call because SeaBIOS resets segment caches), sets VBE
1024×768×32, builds identity + direct + higher-half page tables and enters
long mode. NASM shortened `jmp near` to a short jump and moved the stage 2
signature; fixed with explicit padding. First boot worked.

**Phase 2 — memory and interrupts.** PMM bitmap, 4-level VMM with a shared
kernel half, boundary-tag heap, IDT with 256 stubs, ACPI MADT, LAPIC/IOAPIC,
APIC timer calibrated against PIT channel 2. Added the KTEST framework and the
QEMU test runner (`isa-debug-exit`). All tests passed on the first run.

**Phase 3 — processes.** Scheduler with the lock held across context
switches; SMP trampoline; SYSCALL entry that builds an interrupt frame and
returns with `iretq`; ELF loader; libc. Bugs found by the tests:
(1) GCC rewrote `calloc` (malloc + memset) into a call to `calloc` itself —
libc is now compiled with `-fno-builtin -fno-tree-loop-distribute-patterns`;
(2) static TLS used the wrong block alignment (must be the PT_TLS alignment);
(3) processes spawned by kernel threads were freed before `wait` could reap them.

**Phase 4 — storage.** MOSFS designed as a portable C core shared by the
kernel and the host tool, so it is unit-tested on the host first (28 tests
passed before the kernel ever mounted it). ATA PIO driver, block cache, VFS,
pipes. A tool-safety check rejected a build step that deleted a staging
directory; the image is now populated directly with `mosfs import/put`.

**Phase 5 — shell and SDK.** Raw-mode line editor with history in the shell;
pipes and redirection through `spawn` stdio descriptors. C++: own headers
ABI-compatible with libsupc++; the glibc-built archives needed
`_dl_find_object`, a `%fs:0x28` stack canary, `__sprintf_chk` and
`secure_getenv` shims. Exceptions, RTTI and `std::thread` worked afterwards.

**Phase 6 — GUI.** Kernel compositor + WM thread, PTYs (console line
discipline refactored into a reusable TTY), desktop driven by
`/etc/desktop.conf`, five applications. Fixed a lock-order bug in event
waiting (GUI mutex released while holding the scheduler spinlock) before it
shipped. The GUI test injects input through the driver path and checks the
composited framebuffer.

**Phase 7 — network.** e1000, ARP with pending-packet queues, IPv4, ICMP, UDP,
TCP, DHCP; user-space DNS resolver. The host-peer tests passed on the first
run except a test-script prompt check.

**USB.** UHCI driver with HID keyboard/mouse/tablet. QEMU put the second
device behind an automatically created hub; tests now pin devices to root
ports (hubs are a planned feature). Found and fixed an argument evaluation
order bug in key-release handling.

Final state: 109/109 automated tests pass (`make test`).

**Phase 8 — VirtIO.** Modern PCI transport (capability list walk added to the PCI
layer), split virtqueues, virtio-blk and virtio-net. PCI INTx handling became a shared
per-line handler chain (`pci::register_irq`), now also used by e1000 — in QEMU both
VirtIO devices and the e1000 sit on IRQ 11. `NetIf` gained an optional `poll` hook so
the net thread no longer calls the e1000 directly. PCI enumeration moved before the
root mount so MOS can boot from a virtio disk. Both drivers worked on the first boot;
the runner now boots the test image a third time on VirtIO and checks that the
persistence counter written over virtio-blk continues the IDE count. 116/116 tests pass.

**Phase 8 — disk DMA.** AHCI driver (one command slot per port, bounce-buffered
DMA, FLUSH after writes, shared-INTx completion) and bus-master DMA for the IDE
driver (PIO kept as fallback). PCI enumeration now precedes `ata_init`. Both worked
on the first boot; the same test image also boots unchanged on QEMU `q35`, so q35
became a test configuration. Faster boots exposed two timing issues: (1) the shell
test saw the late `[dhcp]` kernel log line inside a command's output — the runner now
waits for DHCP before driving the shell; (2) `sched_mutex_threads` failed on 2 CPUs
because idle CPUs only noticed new work on their next timer tick, so short threads all
ran on one CPU — the scheduler now wakes an idle CPU with a reschedule IPI when it
enqueues work. 123/123 tests pass.

**Phase 8 — fork, exec, signals.** Frame share counts in the PMM, copy-on-write
`clone_address_space` and `cow_fault` (also reached from `copy_to_user`, since the
kernel runs with CR0.WP), `PTE_SHARED` for window surfaces. `fork` copies the
caller's system-call frame into a new thread (RAX = 0); `execve` builds the new
image before tearing down the old one. Signals: per-process dispositions and
pending set, per-thread masks, delivery on every return to user mode via a new
`user_return_hook` in the interrupt path and at the end of `syscall_dispatch`,
`mos_ucontext` frames with the FXSAVE image, libc restorer + `SYS_SIGRETURN`.
CPU exceptions became synchronous signals; ^C now sends SIGINT; pipes raise
SIGPIPE; exiting children send SIGCHLD; every blocking wait that used to check
"killed" now checks for any deliverable signal. Wait status switched to the POSIX
layout (shell `$?` = 128 + signal for killed commands). The 28-check `ptest`
program passed on its first run on 4 CPUs. 183/183 tests pass.

**Phase 8 — journal and write-back cache.** Physical metadata journal in the
portable core (per-operation transactions, CRC-checked descriptor/commit blocks,
replay at mount, checkpoint on log full and on sync), ordered file data, and a
write-back kernel cache that writes dirty blocks in stamp order. Designed with
two ordering rules found while working through crash scenarios: file data must
keep its first dirty position (or a rewrite could land after the commit that
exposed it), and blocks freed by a transaction must not be reused before the
free is durable (or a crash resurrects a deleted file holding another file's
data). The host crash tests cut a workload after every possible disk write;
mutation checks confirmed they catch both a disabled journal and an early block
reuse (the latter only in the write-back model). The power-cut runner test
found a real bug elsewhere: the SDK example `files` was installed over the GUI
file manager `/bin/files`, so the desktop's Files launcher ran the demo; the
example is now `fileio` and the build rejects duplicate `/bin` names.
`poweroff` now syncs the file systems. 202/202 tests pass.

**Phase 8 — scheduler and hardening.** Per-CPU run queues (placement by last
CPU and load, cross-CPU priority stealing, idle stealing, periodic balancing,
affinity masks), an idle loop that cannot miss work queued by interrupts, SMEP
and SMAP (with `stac`/`clac` helpers, AC cleared on every kernel entry and a
fault-recovery probe test), ASLR for stack, mmap and thread stacks with a
RDRAND-backed kernel RNG, and syscalls for affinity, getcpu and getrandom. The
whole suite ran under SMAP on the first try: every user access already went
through the uaccess helpers or the bounce buffers in read/write. The user ASLR
test exposed a libc gap: `sscanf` did not support `%p`. 220/220 tests pass.

**Phase 8 — user-space compositor and TrueType.** New kernel IPC: message ports
(sender pid stamped by the kernel, usable from interrupt handlers), granted
shared memory, framebuffer/input hand-over and process-exit notifications. The
compositor and window manager were ported from the kernel thread to
`/bin/compositor`; libmosgui now speaks a port protocol and keeps surfaces in
shared memory, so no application changed. The kernel window system (~1000
lines) and its syscalls were removed (numbers retired). TrueType: own parser and
anti-aliasing rasteriser, DejaVu fonts; UI text in all apps. The desktop came up
on the first boot. Tests found two bugs: `port_create` accepted duplicate names
(the "name taken" marker was overwritten by the free-slot search), and the host
glyph test had the H crossbar one row off (the rasteriser was right). The mutex
test's multi-CPU expectation was dropped: its threads yield while holding the
lock, a convoy that is serialised by design; CPU spreading is covered by the
dedicated balance test. 249/249 tests pass.

**Phase 8 — users, login, permissions.** Credentials per process (real,
effective, saved ids, supplementary groups, umask), `setuid`/`setgid`/`setgroups`,
setuid/setgid executables, Unix permission checks in the MOSFS VFS layer (path
search, rwx, parent-directory write, sticky `/tmp`), `chmod`/`chown`/`umask`/`access`,
root-only display and network configuration, `poweroff` for root and `wheel`.
Accounts in `/etc/passwd`, `/etc/group` and a build-generated `/etc/shadow`
(PBKDF2-HMAC-SHA256 via Python's hashlib on the host, own SHA-256/HMAC/PBKDF2 in
libc, verified against RFC/FIPS vectors and a hashlib-made hash). New programs:
`login` (console), graphical `greeter`, `su`, `passwd` (setuid root), `id`,
`whoami`, `chmod`, `chown`; `ls -l` shows owners; the prompt shows `user@mos` and `#`
for root. The host tool stopped copying host permission bits (everything on
`/mnt/d` looks 0777) and chooses 0755/0644 itself. Found while testing: `ls FILE`
built the wrong path for file arguments (it only worked by accident before), and
the first permission run's `kill(1)` check assumed an init process that the test
image does not have. 273/273 tests pass.

**Phase 8 — UEFI and xHCI.** A UEFI loader (clang COFF objects linked by GNU ld
into a PE32+ application, own UEFI headers, a position-independent handoff stub)
produces the BIOS loader's machine state and `BootInfo` v2 (adds the RSDP). Images are
hybrid: MBR + stage 2 + kernel, a FAT16 ESP built by `tools/mkfat.py`, MOSFS. The
first UEFI boot stopped in the loader: OVMF has ACPI NVS memory at 8 MiB, so the
kernel header now carries the exact memory size, and the PMM places its bitmap in
usable memory instead of right after the kernel. With no VGA BIOS font under UEFI, an
8×16 font is rendered from DejaVu Sans Mono at build time with MOS's own TrueType
rasteriser. USB was split into a core (enumeration, HID, a new hub class driver) and
host controller drivers; UHCI was ported to it and xHCI written from the
specification. Hubs and xHCI enumerated on the first boot. The input test found two
environment issues: QMP sockets cannot live on `/mnt/d`, and QEMU 10 aborts on
`input-send-event` with a device argument under `-display none` (QEMU routes the
events to the USB devices without it). 276/276 tests pass.

**Phase 8 — a Linux driver: e1000e (82574L).** The unmodified 82571/82574 hardware
layer of Linux 6.12.113's e1000e (`82571.c`, `mac.c`, `phy.c`, `nvm.c`, `manage.c`
and headers) builds in `kernel/drivers/linux/` against a force-included
`linuxcompat.h` and empty `linux/*.h` stubs; `mos_netdev.c` replaces `netdev.c`
with the probe/reset/configure/interrupt/transmit sequences translated to MOS
(copy buffers instead of sk_buffs, INTx plus net-thread polling instead of NAPI
and MSI-X). An `extern "C"` bridge (`linux_bridge.cpp`, MOS code) is the only
contact with the kernel. After the compat layer was written, only three symbols
were missing at link time. The first boot probed the card, read the MAC from the
NVM and got a 1000 Mbps link, but no DHCP reply: the transmitter stayed off,
because upstream sets `TCTL.EN` in the watchdog task on link-up, which the glue
had not translated. The old 8254x driver no longer claims the 82574L. A new
`e1000e` test boot runs every kernel test with the 82574L as the only NIC.
Kernel image 234 KiB. The kernel binary is now GPL-2.0 when built with this
directory (see DRIVERS.md). 280/280 tests pass.

**Follow-up 1 — queue depth and zero-copy DMA.** `dev::dma_map` turns a kernel
buffer (direct map, kernel image, heap, kernel stack) into physical segments.
virtio-blk got 8 request slots (header, status and fallback bounce buffer each) on a
256-entry queue; a transfer submits all of its 64 KiB requests before waiting, a
caller out of slots retires its own oldest request first (so callers never wait on
each other while holding slots), and the interrupt reaps the used ring. AHCI got 8
command slots with NCQ (READ/WRITE FPDMA QUEUED, SACT before CI) when the HBA and
disk support it; completion is "CI and SACT clear"; FLUSH CACHE EXT and IDENTIFY run
with every slot reserved; a task-file error fails every outstanding command and
restarts the port. IDE stays at one command per channel but builds its PRD table
from the caller's buffer (split at 64 KiB boundaries). Bounce buffers remain for
user or odd-aligned buffers. The only problem: `__builtin_popcount` pulled in
libgcc's `__popcountdi2`, which the kernel does not link. QEMU reaches 8 in flight on
both AHCI and virtio-blk; all but the deliberately odd-addressed test command go
zero-copy. Kernel image 240 KiB. 285/285 tests pass.

**Real hardware: the development laptop.** Before the remaining follow-ups, MOS was
prepared to boot on the machine it is developed on (Acer Swift X: Ryzen 7 5800U, 16 GiB,
Insyde UEFI with Secure Boot, two NVMe disks, AMD xHCI controllers, PS/2-emulated keyboard,
I2C touchpad, MT7921 Wi-Fi). The audit (HARDWARE.md) found nothing that would mount a root
file system (no NVMe driver, no USB storage) and several assumptions only QEMU satisfied:
the loader demanded fixed low-memory pages, the AP trampoline lived at 0x8000, calibration
used only the PIT with an unbounded wait, MMIO above 4 GiB or inside RAM holes went through
the cached direct map, PCI INTx lines were taken from config space (on ACPI machines they
come from AML), and only one xHCI controller was driven. Changes: the UEFI loader stages the
kernel when 1 MiB is still in use (the handoff stub moves it after ExitBootServices, if the
final map allows), allocates every boot structure below 1 MiB, keeps the native GOP mode and
can copy the MOSFS partition into memory (`ramdisk=1`, BootInfo v3); the kernel got x2APIC,
ACPI PM-timer calibration, PCI MSI (AHCI, e1000), uncached MMIO mappings and a write-combining
framebuffer, AHCI BIOS handoff, ACPI S5 from the DSDT, multiple xHCI controllers with port
power and link-training waits, bulk endpoints with halt recovery, and a USB mass-storage
(bulk-only/SCSI) driver, so the root file system can live on the boot stick. Two new test
boots model the laptop on q35 + OVMF with an EPYC-Milan CPU: one mounts root from a
usb-storage stick behind the second xHCI, one boots from an NVMe disk MOS cannot drive and
runs from the RAM copy. Problems on the way: a doc-editing heredoc lost the RAM-disk code
(found because the log line was missing), and the loader's range check rejected free memory
because it kept looking at descriptors past the range (found with a forced-staging boot,
`stage=1`). `scripts/write-usb.ps1` writes the image to a stick from Windows. Not yet
confirmed on the machine itself. 291/291 tests pass.

**First boot on the laptop.** The stick booted first time on the Acer Swift X: loader,
kernel, root file system from the stick, graphical login; the touchpad works too (the EC
presents it to the i8042 as a PS/2 mouse). After a few seconds the GUI vanished and the screen
showed only `[display] framebuffer released by pid 2`: the compositor had exited. Its reason
was invisible, because while a compositor owns the display, kernel messages (and the console
output of programs, such as the compositor's own errors) go only to the serial port, which the
laptop does not have. The same configuration in QEMU (1920x1080, PS/2 mouse, a minute of
motion) does not reproduce it. Changes: the kernel log keeps a 256 KiB ring of all log and
console output; when the framebuffer console takes the screen back it replays the latest lines,
so the cause shows above the release message; `SYS_KLOG` and a `dmesg` tool read the ring. The
GUI integration test now checks that the console shows text again and that a line logged while
the compositor owned the screen is in the ring; a shell test runs `dmesg`. The cause on the
laptop is still open. 292/292 tests pass.

**The compositor crash.** With the replay, the laptop showed the reason: `[proc] compositor
(pid 2): page fault at rip 40f955, addr 1023d6284000, error 4`, which is in `memcpy`. A QEMU
script that copies the session (16 CPUs, 1920x1080, USB tablet; log in, open programs from
the Start menu, keep clicking Start and elsewhere) reproduced it within about a minute. To
locate the call, user faults now also print rsp, rbp, rdi/rsi/rcx, the word at rsp (the
return address of a faulting leaf function) and the frame-pointer chain, plus the four
page-table entries of the faulting address. That showed `draw_client` copying a row of
`0xfffffffffff8d060` bytes, a negative width. `compose` skips a window only when the damaged
rectangle misses its outer frame. When the damage touches just the border or title bar (the
pointer moving right next to a window), the intersection with the client area is inverted, and
the row width was negative. `draw_client` now returns for an empty intersection. The GUI
integration test sweeps the pointer along a window's left border. Without the fix that crashes
the compositor; with it the window stays.

### Sharper text and a new wallpaper mark

The laptop's 14-inch 1080p panel made the 13 px UI text look thin and soft, and the wallpaper's
"MOS" was the 8x16 console font scaled up into 6-pixel blocks.

- **Rasteriser (libgui/ttf.c):** a light vertical hint scales the font vertically (by at most 8%)
  so the x-height lands on a whole pixel, and partly covered pixels get a little more ink
  (coverage^0.8). The UI font is now 14 px (`MGUI_UI_PX`).
- **Monospaced text:** the terminal, the editor and the System Info process table draw with
  DejaVu Sans Mono at 14-15 px instead of the 8x16 bitmap font. CP437 bytes above 127 still use
  the bitmap glyphs.
- **Wallpaper:** the text is DejaVu Sans Bold (140 px on screens at least 900 px tall), drawn as a
  translucent watermark through the new `mgui_draw_text_alpha`.
- **Console font unchanged:** tools/mkfont builds the 8x16 console font with the same
  rasteriser. It sets `mgui_ttf_plain`, so the hint and the coverage curve are off and its
  thresholded output stays byte-for-byte the same.

### Job control, timers, close-on-exec and poll

- **Kernel:** process groups, sessions, controlling terminals, stop/continue, `setitimer`,
  `fcntl`, `pipe2` and `poll` (system calls 98-105; the ABI only grew). Interrupted calls are
  now restarted: without that, ^Z followed by `fg` would have made a blocked `cat` fail with
  EINTR.
- **Shell:** every interactive pipeline is a job in its own group: `^Z`, `&`, `jobs`, `fg`,
  `bg`, `wait`, `kill %N`. `a & b` now runs both commands; `&` used to swallow the rest of the line
  as arguments. ^C reaches the whole pipeline instead of its last process.
- **Programs:** `nc` is one `poll` loop instead of two threads, `ps -j` shows groups and
  sessions, `isatty` no longer says yes to `/dev/null`.
- **Bugs found on the way:** ^C checked permissions against whichever process the keyboard
  interrupt happened to interrupt, so it could be refused; it is now sent by the kernel without
  a check. Closing the terminal side of a pty woke the master before dropping the reference,
  which could leave the master's reader asleep. An interrupted pipe write returned EAGAIN.
- **Tests:** ptest grew by the job-control, timer, descriptor and poll checks, and the shell
  session drives real ^Z/bg/fg. The runner now runs its independent parts at the same time,
  each on its own copy of the image; boots that depend on each other stay in sequence.

### More CPUs and all of the memory

- **CPUs:** the limit is 64 (was 32) and CPUs beyond it are reported instead of silently ignored.
  Only CPUs the firmware marks as enabled are started, not hot-plug placeholders.
  `mos_get_affinity_mask` returns the mask separately from the error.
- **Memory:** RAM between 3 and 4 GiB was mapped uncached and therefore very slow; now only device
  memory there is. The allocator serves general requests from above 4 GiB and keeps the memory
  below for `alloc_pages_low`: IDE, UHCI, xHCI and AHCI structures and the AP start-up tables no
  longer depend on being allocated early. The UEFI loader's RAM disk is freed when the real disk
  could be mounted. Overlapping firmware map entries are counted once and the reserved one wins.
- **Still set aside:** the first MiB and the ACPI tables (needed for power-off).
- **Test runner:** machines run from a native temporary directory. On `/mnt/d` every guest write
  went through Windows, which caused the time-outs seen after the runner became parallel.

### /proc, file mappings, OOM killer, Unix sockets, epoll, ACPI power, IPv6

- **Kernel:** `/proc` (meminfo, cpuinfo, uptime, version, mounts, stat, per-process status
  and maps). `mmap` of files with `msync`; shared writable mappings write their dirty pages
  back. An OOM killer frees memory for page faults by killing the largest process, with a
  reserve the kernel keeps for itself.
- **IPC:** Unix domain sockets (stream and datagram, path and abstract names,
  `socketpair`) and `epoll`. `bind`, `connect`, `sendto`, `accept` and `recvfrom` now pass
  address lengths, so the same calls serve `sockaddr_in` and `sockaddr_un`.
- **Power:** `reboot` and the ACPI power button (an orderly shutdown: SIGTERM, a short wait,
  sync, power off). ACPI mode is switched on only under a hypervisor.
- **Network:** IPv6 basics: link-local address, duplicate address detection, neighbour
  discovery, SLAAC from router advertisements, ICMPv6 echo and `ping6`. The e1000 and e1000e
  now receive all multicast (neighbour discovery needs it; MLD is not implemented).
- **Tests:** ptest checks Unix sockets, epoll, file mappings, the OOM killer, /proc and IPv6;
  the runner reboots MOS from the shell and presses QEMU's power button over QMP.

### ARM64 port: QEMU virt and Raspberry Pi 3

- **Arch split:** x86 code moved behind `arch/arch.h` (CPU, interrupts, page tables, frames,
  context switch, timers, power). The generic kernel, libc and all programs build for both.
- **AArch64 core:** Linux arm64 `Image` header, EL3/EL2 to EL1, TTBR0/TTBR1 split with the same
  virtual layout as x86, exception vectors, `svc` system calls, eager FP/SIMD switching, GICv2,
  the generic timer, PSCI and spin-table SMP, a DTB parser. libc: TLS variant I, `setjmp`, crt0.
- **QEMU virt:** virtio over MMIO (block, net, keyboard, tablet), `ramfb` screen, PL011. The
  kernel test boot passes all suites (the C++ runtime test stays x86-only).
- **Raspberry Pi 3:** BCM2836/2835 interrupt controllers, mailbox framebuffer and clocks, mini
  UART, a built-in device tree (`tools/mkdtb.py`, as QEMU `raspi3b` passes none), Arasan SDHCI
  root file system, DWC2 USB host (control, bulk, interrupt, split transactions) on the shared
  USB core, PM watchdog reboot and power-off. `make rpi3-sd` builds a bootable SD card image.
- **Tests:** runner part `arm64` (virt kernel tests; raspi3b with SD card, USB hub, keyboard,
  tablet and stick, shell commands over the mini UART).

### Platforms as equals: `<arch>-<machine>`

- **Build:** one `Makefile` for every platform, `make [ARCH=x86_64|aarch64] [MACHINE=pc|virt|rpi3]
  <target>` with the same targets everywhere (`image`, `run`, `run-headless`, `debug`, `test`,
  `sdk`, ...). Toolchains in `mk/arch/<arch>.mk`, images and QEMU machines in
  `mk/platform/<arch>-<machine>.mk`. Output in `build/<arch>-<build>/[<machine>/]`.
- **Sources:** arch code in `kernel/arch/<arch>`, `boot/<arch>`, `libc/arch/<arch>` (the x86
  linker script, UART, RTC, PS/2 and BIOS stages moved there).
- **SDK:** `sdk/lib/<arch>` with a `toolchain.conf`; `moscc --arch=aarch64`. The C++ runtime
  (libc++, exceptions) now builds for AArch64 too.
- **Parity:** `aarch64-virt` power button (PL061 GPIO key, QMP `system_powerdown`); PAN on
  ARMv8.1+ cores (the SMAP counterpart) with a PXN/PAN kernel test; the test kernel command line
  `test` on every ARM machine (the Pi test card carries `CMDLINE.TXT`); `uname -m`.
- **Tests:** `tests/run_tests.py --platform <p>|all`; each platform runs the same test boot, shell
  session, reboot, power button, power-cut recovery and (where there is a NIC) network tests.

### Platforms as equals, part 2: PCI, UEFI and the same drivers everywhere

- **PCI on AArch64:** generic `drivers/pci.cpp` over an arch host bridge (`drivers/pci_host.h`):
  CF8/CFC on x86, ECAM from the device tree on `virt`, with BAR assignment, the PCIe I/O window for
  port I/O, INTx through the `interrupt-map` and MSI through GICv2m. Driver MMIO goes through
  `arch::mmio_read32/write32`. AHCI, NVMe, e1000, e1000e (Linux-derived), xHCI, UHCI and virtio-pci
  now run on `aarch64-virt`; device probing moved to `drivers/devices.cpp`.
- **AHCI:** clears stale `PxSERR`/`PxIS` before starting a port and acknowledges interrupts of ports
  it does not drive (an MSI storm without firmware that had already cleared them).
- **UEFI on AArch64:** `boot/uefi/<arch>/loader.c` for both architectures with shared `efilib.h`;
  the `aarch64-virt` image is now an ESP (`BOOTAA64.EFI`, `KERNEL.BIN`, `BOOT.CFG`) plus the root
  partition, bootable by AAVMF (`make ARCH=aarch64 run-uefi`) or with `-kernel`.
- **Tests:** the `aarch64-virt` chain boots one image on virtio-mmio, on PCIe (AHCI + xHCI + e1000 +
  a second NVMe disk, then NVMe + UHCI + e1000e), then through AAVMF; the boot counter must
  advance through all of them. USB input injection runs on every test boot.

### Phase 11: system interfaces 2

- **Loopback:** a built-in `lo` interface; `ip_send` routes 127.0.0.0/8 and the machine's own
  addresses to it and its transmit re-enters the receive path. The `net` thread now runs without a
  NIC, so the Pi and NIC-less boots get working local UDP/TCP/ICMP.
- **fsync:** `FileOps::fsync`; `SYS_FSYNC` (with a datasync flag) and `SYS_SYNC`; MOSFS checkpoints
  the volume, the FAT/ext/NTFS layer flushes the file's volume. libc `fsync`, `fdatasync`, `sync`.
  The write-back kernel test now uses `fsync` on the file instead of a global sync.
- **sigaltstack:** per-thread alternate stack, `SA_ONSTACK` frames on both architectures
  (`sigframe_push` takes the stack top), inherited by fork, cleared by exec; a forked stack overflow
  is caught on the alternate stack in `ptest`.
- **sendmsg/recvmsg, SCM_RIGHTS:** scatter-gather for every socket type; Unix sockets carry up to 16
  open files per message. Stream sockets bind the batch to its first byte and reads stop at the next
  batch; undelivered or truncated (`MSG_CTRUNC`) descriptors are released outside the Unix-socket
  lock. New errno `ETOOMANYREFS`; libc `<sys/uio.h>` with `readv`/`writev`, `CMSG_*` macros.
  Known gap: no collector for descriptors caught in socket cycles.

### Phase 12: native tools

- **TinyCC:** upstream `mob` (0.9.28rc) in `ports/tcc` with its LGPL license, trimmed to the
  x86-64 and ARM64 back ends; `TARGETOS_MOS` selects MOS paths, `crt0.o` start-up, static links and
  the `__MOS__` predefine. Built by `ports/tcc/mos.mk` with the platform's own compiler, installed
  as `/bin/tcc` with `/usr/include`, `/usr/lib` and its own `libtcc1.a`. Bugs on the way: gcc's
  objects name `_GLOBAL_OFFSET_TABLE_` (the static link now defines it), clang's `__thread` code
  uses `R_AARCH64_TLSLE_ADD_TPREL_LO12_NC` (added to the linker), and the ARM64 assembler lacked
  `svc` (needed by `<mos/usys.h>`).
- **libc for a compiler:** precise `strtod`/`strtold` (decimal and hex: exact fast path, otherwise
  long double), `realpath`, `ldexpf`/`ldexpl`, `<math.h>` classification macros that work without
  gcc builtins, `<stdint.h>` types defined without compiler macros, inline `htons` and friends.
- **Tests:** the shell session compiles hello, a two-file program with separate compilation and a
  system-call test with tcc on every platform, and tcc compiles itself.
- **man:** plain-text pages in `man/` (commands, the system-call table, libc grouped by area,
  libmosgui, `mos(7)`, `sdk(7)`); `tools/mkman.py` lints them, adds headers and the `whatis` index,
  and `make man-check` reads the symbol tables of `libc.a` and `libmosgui.a` and fails on any global
  function, `/bin` program or `SYS_*` call without a page.
  Every page was checked against the sources (limits, clocks, error codes).
- **more:** a pager that lays the text out at `COLUMNS` (escape sequences take no width), pages
  forward and back, searches, and reads its keys from the terminal on stderr when the text comes
  down a pipe. `man` uses it (or `$PAGER`) when its output is a terminal.
- **make:** `user/bin/make.c`, POSIX make with the GNU extensions most makefiles use: all variable
  flavours, `define`, `override`/`export`, substitution references, the text and file functions,
  `foreach`/`call`/`eval`/`shell`, pattern and static pattern rules, suffix rules, order-only
  prerequisites, conditionals and `include`; built-in rules for tcc. Messages and exit statuses were
  compared with GNU make on the host (an ASan build with a `posix_spawn` shim for `mos_spawn`).
  Recipes run one line at a time through `/bin/sh -c`. A file dated in the future gets GNU make's
  clock-skew warning: on the Pi, which has no clock, everything made there is dated 1970, so the
  shell test copies its sources before building.
- **ar:** tcc's built-in archiver, installed as `/bin/ar` (tcc checks its name). The shell session
  builds a library and a program from `tests/tcc/Makefile` with make, tcc and ar.
- **Window size:** each terminal (console or pty) keeps rows and columns; `TIOCSWINSZ` on either
  side of a pty sets them and sends `SIGWINCH` to the foreground job; libc `<sys/ioctl.h>` with
  `ioctl()`; `stty size|rows|cols|raw|-raw`; `more` uses the size before `LINES`/`COLUMNS`. The
  framebuffer console and the terminal window (graphics code) still have to report theirs
  (`dev::console::set_size`, `TIOCSWINSZ` on the master).
- **edit:** a full-screen editor with nano-style keys (save, quit with an unsaved-changes guard,
  find, go to line, cut and paste lines) that draws only with the escapes fbcon knows, handles
  UTF-8 and tabs, writes files back byte for byte, and redraws on `SIGWINCH`.
- **C++ assessment:** a native C++ compiler needs libstdc++ and binutils ported first (see the
  roadmap's limitations); it is a phase of its own.

### Phase 13: system interfaces 3

- **IPv6 sockets:** the transport layer now works on `net::Addr`, a 16-byte address that holds
  IPv4 as IPv4-mapped, so UDP and TCP needed one code path for both families: pseudo-header sums,
  `ip_send_any`, source selection and the MSS follow the destination's family. `AF_INET6` sockets
  are dual-stack by default (`IPV6_V6ONLY` turns that off); a TCP listener carries the families it
  accepts. `::1` goes through `lo` like 127.0.0.1, and `lo` is the only interface that may deliver
  it. libc: `sockaddr_in6`, `in6addr_any`/`in6addr_loopback`, the `IN6_IS_ADDR_*` tests and IPv6
  numeric hosts, `AI_PASSIVE` and `AI_NUMERICHOST` in `getaddrinfo`.
- **Socket options:** real `setsockopt`/`getsockopt` system calls replace the libc stub that
  accepted everything. Options with no meaning on MOS (buffer sizes, keepalive, `TCP_NODELAY`)
  are still accepted; unknown ones now fail with the new `ENOPROTOOPT`.
- **SO_PEERCRED:** each end records the other's pid, euid and egid when the connection forms.
- **Unix socket collector:** `fs::FileOps` got an `unref` hook, called when a reference goes but
  others stay; for Unix sockets it wakes the net thread, which runs a mark pass over all sockets
  (in-flight counts versus file references, then reachability from live sockets) and releases what
  is queued on unreachable ones. Races with `recvmsg` are harmless: a descriptor taken off a queue
  is counted in the file's references but no longer in flight, so its socket is not a candidate.
- **exec with threads:** the exec caller ends the other threads through the kill checkpoints
  (a per-thread `exit_requested` beside the process-wide `killed`), wakes those that sleep and waits
  until it is alone, after the new image has loaded and before the old one is destroyed, so a
  failed exec still returns to an intact, still multi-threaded process.
- **Tests:** 14 new `ptest` checks on every platform (IPv6 UDP/TCP and dual stack over loopback,
  options, credentials, three collector cases, exec from busy, blocked and secondary threads).

### Phase 14: a debugger

- **ptrace:** a new system call (122) with the Linux request numbers. A trace stop is held per
  process: the thread that stops records its frame and signal and sleeps on `stop_wq`, and the
  other threads park in `deliver_signals` until the tracer resumes it, so a debugger sees a
  process that holds still. Signals, faults, breakpoints, single steps and exec all stop through
  one function (`trace_stop`); the tracer picks the signal that is delivered.
- **Single-step on both architectures:** x86 sets TF in the iretq frame. AArch64 uses the debug
  architecture's software step: `SPSR.SS` in the frame, copied into `MDSCR_EL1.SS` on each return
  to EL0 (only when it changes), after clearing the OS lock at boot. Stepping over a `syscall`
  instruction cannot trap on x86 (FMASK clears TF), so the dispatcher reports that step itself.
- **Breakpoints in shared code:** `POKEDATA` into a page that has other owners first copies it
  (`unshare_page` keeps the PTE bits, so a copy-on-write page stays copy-on-write) and syncs the
  instruction cache, so a breakpoint in a forked child does not appear in its parent.
- **db:** `user/bin/db.c` reads the ELF symbol table and tcc's stabs (`N_FUN` start addresses,
  function-relative `N_SLINE` lines, `N_LSYM`/`N_PSYM` frame offsets and their types). Breakpoints
  are only in memory while the program runs; resuming from one steps over it first. `next` and
  `finish` run to the return address with an internal breakpoint, checking the stack pointer so a
  recursive call does not end them early. Commands come from `-ex` and standard input, so the
  shell-session test drives it on a `tcc -g` program.
- **Tests:** 21 new `ptest` checks and 10 shell-session checks, on every platform.

### Phase 15: networking 3

- **Fragmentation:** `ip_send` splits a datagram larger than the MTU into fragments of
  `(MTU - 20) & ~7` bytes with one identification and sends the rest with DF; `ip6_send`
  does the same behind a Fragment header. Each fragment takes the normal ARP or neighbour
  path, so their pending queues grew from 8 and 4 packets to 48: a 64 KiB datagram waiting
  for one resolution must not lose its tail. `ip_payload_max` now means the fragmented
  limit; the new `ip_mtu_payload` is the unfragmented room, which TCP's MSS uses.
- **Reassembly** (`frag.cpp`) is shared by both families: 8 slots keyed by
  (source, destination, id, protocol), a 64 KiB buffer and a bitmap of 8-byte blocks each,
  overlap drops the datagram (RFC 5722), 30-second timeout from the net thread's timer,
  oldest slot evicted when full. A finished datagram goes back through `ip_input` or
  `ipv6_input` with a rebuilt header; a reassembled IPv6 packet whose next header is
  Fragment again is dropped rather than recursed into.
- **Out-of-order TCP:** segments ahead of `rcv_nxt` are written into the receive ring at
  their offset and their ranges kept (8 at most, merged as they touch). When the gap fills,
  `ooo_merge` advances `rcv_nxt` across them. The FIN is remembered (`fin_pending`,
  `fin_seq`) and acted on only once `rcv_nxt` reaches it.
- **Non-blocking connect** now returns `EINPROGRESS` and a repeat call `EALREADY`, the
  POSIX errors; `poll` already reported `POLLOUT` or `POLLERR`, and `SO_ERROR` the result.
- **AAAA:** libc's resolver became `mos_dns_query` (any type, IPv4 or IPv6 server);
  `getaddrinfo` returns a list (A then AAAA for `AF_UNSPEC`, AAAA with an IPv4-mapped
  fallback for `AF_INET6`) and `freeaddrinfo` walks it. Without `$MOS_DNS` or a DHCP
  server it asks the router-advertised RDNSS server over IPv6.
- **Tests:** 2 kernel tests (reassembly order, overlap, malformed fragments, keys; a TCP
  connection fed segments out of order with an early FIN), 6 new `ptest` checks (UDP of
  4000, 30001 and the largest size over 127.0.0.1 and ::1, `EMSGSIZE` beyond, non-blocking
  connect with `poll` and with `epoll` to a closed port) and an AAAA shell check against
  the host DNS peer.

### Phase 16: memory 2

- **Regions:** `mmap` now records a `Vma` (range, protection, file and offset, shared,
  may-write) in a per-process list guarded by `vma_lock`, and maps nothing. `munmap`,
  `MAP_FIXED` and `mprotect` split regions (a split needs a spare node, allocated before
  the lock is taken); `mprotect` joins equal neighbours again afterwards. `fork` copies the list before the address space, `exec` and exit free
  it. A private mapping larger than all memory fails with `ENOMEM`.
- **Faults:** a not-present fault in the mmap area calls `vma_fault`: copy the region under
  the lock, take a zeroed frame (with the OOM killer's retry), read the file page with no
  lock held, then map it with `map_user_page_new` only if `vma_gen` (bumped by every
  removal and protection change) is unchanged; a page that appeared meanwhile is kept and
  the new frame freed. Write faults map the page dirty at once. `user_range_ok` and
  `ptrace` fill untouched pages the same way.
- **mprotect:** `protect_entry` turns a page without write access into a copy-on-write
  one, and `resolve_cow` now asks the region first, so a read-only page refuses the write
  while a page shared with a `fork` child still copies when write access returns.
  `PROT_NONE` clears the user bit; on AArch64 `to_hw` now sets nG for every mapping without
  `PTE_GLOBAL`, so such a page is not global. Shared mappings of files opened read-write
  always register with the file map, so `mprotect` can grant write later; read-only files
  get `EACCES`.
- **madvise:** `WILLNEED` faults the range in, `DONTNEED` writes back shared pages and
  unmaps the range; `MAP_POPULATE` fills at `mmap` time.
- **/proc/<pid>/maps** lists each region (`[mmap]`, `[mmap file]`, shared or private) with
  its page count and present pages, from a snapshot taken under the scheduler lock.
- **Tests:** 26 new `ptest` checks; the OOM test now touches every page of its 4 MiB
  chunks until little memory is left, since mapping alone no longer uses memory.
