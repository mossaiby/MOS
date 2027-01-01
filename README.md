# MOS — a minimal 64-bit operating system

MOS is an independently developed 64-bit operating system: its own bootloaders,
a modular monolithic C++ kernel, user-mode processes, its own file system (MOSFS),
a TCP/IP stack, a windowing GUI and a C/C++ SDK. It runs on several platforms from
one tree, all built, run and tested with the same commands
(see [docs/PLATFORMS.md](docs/PLATFORMS.md)):

| Platform | Machine |
|---|---|
| `x86_64-pc` | PCs with BIOS or UEFI, QEMU `pc`/`q35` |
| `aarch64-virt` | QEMU `virt` (ARMv8-A) |
| `aarch64-rpi3` | Raspberry Pi 3 Model B, QEMU `raspi3b` |

<p align="center">
  <img src="docs/images/desktop.png" width="49%" alt="MOS desktop: a terminal compiling and running a C program with TinyCC">
  <img src="docs/images/apps.png" width="49%" alt="MOS desktop: file manager, image viewer and system information windows">
</p>
<p align="center">
  <img src="docs/images/login.png" width="49%" alt="MOS graphical login">
  <img src="docs/images/gcc.png" width="49%" alt="MOS desktop: g++ -v in a terminal, GCC 15.2 running natively on MOS">
</p>
<p align="center">
  <img src="docs/images/splash.png" width="49%" alt="MOS boot splash screen: logo and progress bar">
</p>
<p align="center">
  <img src="docs/images/phone-login.png" width="24%" alt="MOS login screen with the on-screen keyboard on the Sony Xperia TX phone">
  <img src="docs/images/phone-terminal.png" width="24%" alt="A terminal on MOS on the Sony Xperia TX phone">
  <img src="docs/images/phone-sysinfo.png" width="24%" alt="uname -a and System Information on MOS on the Sony Xperia TX phone">
</p>

## Quick start (WSL / Linux)

Requirements: `gcc`/`g++` (tested with GCC 16), `nasm`, GNU `ld`, `clang`, `make`,
`python3`, `qemu-system-x86_64`; `bash scripts/toolchain.sh` checks them and unpacks the
AArch64 tools (ld.lld, QEMU, GCC runtime archives) without root.

```bash
make -j16                          # x86_64-pc: build/x86_64-debug/pc/mos.img
make -j16 ARCH=aarch64             # aarch64-virt: build/aarch64-debug/virt/mos.img
make -j16 ARCH=aarch64 MACHINE=rpi3   # aarch64-rpi3: the SD card image
make platforms                     # list the platforms
```

```bash
make run             # boots MOS in a QEMU window (login screen; serial console with text login on stdio)
make ARCH=aarch64 run   # the same commands for every platform
```

```bash
make test            # host unit tests + QEMU boot tests + shell/GUI/network tests for one platform
make test-all        # every platform
```

`make BUILD=release` builds an optimised image under `build/<arch>-release`.
`make run-headless` boots without a display (serial console only).
`make SPLASH=0` makes an image that shows the kernel log at boot instead of the splash screen.

**Accounts.** MOS starts with a graphical login and a text login on the serial console.
The built-in accounts and their **default passwords** are `root` / `root` and `user` /
`user` (`user` is in group `wheel`, which may shut down). Change them in MOS with
`passwd`, or build with `make ROOT_PASSWORD=... USER_PASSWORD=...`.
`make run-virtio` boots from a virtio-blk disk with a virtio-net NIC (eth1) next to the e1000;
`make run-ahci` boots from a SATA disk on an AHCI controller;
`make run-uefi` boots the same image with UEFI firmware (OVMF) through its EFI system partition.

## Writing applications

```bash
make sdk                                    # sdk/include and sdk/lib/x86_64 (ARCH=aarch64: sdk/lib/aarch64)
sdk/bin/moscc  hello.c   -o hello.mos       # C
sdk/bin/mosc++ hello.cpp -o hello.mos       # C++ (exceptions, RTTI, STL subset)
sdk/bin/moscc --arch=aarch64 hello.c -o hello.mos  # any built architecture (or MOS_ARCH=aarch64)
sdk/bin/mosinstall build/x86_64-debug/pc/mos.img hello.mos   # copy into the image as /bin/hello
```

See [docs/SDK.md](docs/SDK.md) and the examples in [sdk/examples](sdk/examples).

On MOS itself, `tcc hello.c -o hello` compiles C natively (TinyCC, in `ports/tcc`), `make`
and `ar` build projects, `edit` edits files on the console, and `man` documents the commands,
system calls and libraries (`man printf`, `man -k socket`).

## Features

Everything below is written for MOS and runs the same on every platform unless a line
says otherwise, and the automated tests (`make test-all`) exercise it.
This list is kept up to date as features land; limitations and plans are in
[docs/ROADMAP.md](docs/ROADMAP.md).

**Boot**
- Own BIOS bootloader (MBR, stage 2: A20, E820, VBE, long mode) and own UEFI loader for
  x86_64 and AArch64; one hybrid x86 image boots with either firmware (kernel images up to
  about 3 MiB).
- Raspberry Pi 3 boots from an SD card through the VideoCore firmware; AArch64 `virt` boots
  by UEFI (AAVMF) or as a Linux-style `Image`.
- A common boot protocol: memory map, framebuffer, ACPI or device tree, boot modules.
- Boot splash screen: an anti-aliased logo and a progress bar instead of the kernel log, until
  the login screen appears; the log stays on the serial console and in `dmesg`. A panic, or
  a system with no window system after 15 s, switches to the log. Boot option `splash=0`
  (`make SPLASH=0`) shows the log from the start. Checked on `x86_64-pc` and `aarch64-virt`.

**Kernel**
- Modular monolithic C++ kernel with an architecture layer (`kernel/arch/x86_64`,
  `kernel/arch/aarch64`, `kernel/arch/armv7`, and `kernel/arch/arm` shared by the two ARM ones).
- In progress: 32-bit ARMv7-A on QEMU `virt` (Cortex-A15), with LPAE or short-descriptor page
  tables (for CPUs without LPAE, such as the phone's Krait; `make SHORT_PT=1` tests them). The kernel, libc, libc++,
  the system programs, the desktop, TinyCC (an ARM EABI hard-float back end) and `db` (with
  hardware watchpoints) run on 2 and 4 CPUs, with virtio-mmio devices and, on PCIe, the
  AHCI, NVMe, e1000/e1000e, xHCI/EHCI/UHCI, USB audio and virtio-gpu drivers; armv7-virt is
  part of `make test-all`. No GCC port. On the Sony Xperia TX phone (Krait, no LPAE) MOS's early
  kernel boots from RAM through `fastboot boot`: memory, short-descriptor page tables, the GIC,
  the KPSS timer, interrupts and the scheduler on both Krait cores (the second started through
  the secure monitor and its power controller). It reports with the vibrator and leaves its log
  in the RAM console that Android shows as `/proc/last_kmsg`. It lights the screen itself (the
  panel's power, the DSI PHY and PLL, the panel's commands, MDP4 scan-out, the backlight) early
  in the boot, and the framebuffer console shows the splash screen on it, reads its volume and
  power keys through the PMIC, and its ClearPad touchscreen over I2C (as a touchpad: slide to move
  the pointer, tap to click, tap and then touch again and slide to drag). It reads the phone's eMMC (strictly read-only) and
  mounts Android's ext4 partitions read-only under `/mnt`. Its USB port shows up on the PC as a
  serial port (CDC-ACM, no driver to install) that is the system console: the kernel log, then a
  text login and shell. The boot image carries MOS's root file system as a RAM disk, so
  `/bin/init` starts the desktop on the screen as on the other platforms (changes are lost at
  restart); `reboot`, or holding the power key for 4 s, returns to Android. It drives the
  microSD slot (SDCC3, read and write): booted once with `LT29I_CMDLINE=install-sd`, MOS copies
  its root file system to the card, and from then on `/` is on the card and changes are kept
  (`LT29I_CMDLINE=ram-root` leaves the card out). It charges the battery from USB (the PMIC's
  charger, 525 mA, 4.2 V, with the hardware's temperature cut-off and safety timer); the charge LED
  shows red while charging and green when full. The screen's brightness is set from the task bar
  (a tap on the sun steps it down) or with `brightness N` (`SYS_DISPLAY_BRIGHTNESS`). The wall clock
  comes from the PMIC's real-time clock; `date -s` sets it and writes it back (`SYS_CLOCK_SET`). Images take a local zone from
  `make TIMEZONE=...`; the task bar shows the date and time. The screen turns with the phone
  (the accelerometer behind the gyroscope, all four ways); held sideways, the on-screen keyboard
  floats and can be dragged. The MDP does the display work: upright it shows the desktop's cached
  buffer directly, its rotator turns the picture for the other three ways (checked against the
  CPU's picture at first, with the CPU as the fallback), and it draws the mouse pointer. The desktop shows its on-screen keyboard from
  the start, and `tools/mos-screenshot.ps1` takes a screenshot over the USB cable without a
  login, as adb's `screencap` does; `tools/mos-input.ps1` taps, clicks, drags and types from the
  PC, as adb's `input` does; `tools/mos-file.ps1` copies files to and from the phone, as adb's
  `pull` and `push` do ([docs/ARMV7.md](docs/ARMV7.md)).
- SMP (tested with 4 CPUs): LAPIC/IOAPIC, x2APIC, MSI and MSI-X on x86; GICv2 with MSI and MSI-X on `virt`,
  the BCM2836/BCM2835 interrupt controllers on the Pi.
- Preemptive priority scheduler with per-CPU run queues, a lock per run queue and load
  balancing, kernel and user threads, futexes, mutexes, semaphores and condition variables.
- Memory: physical bitmap allocator using all RAM, 4-level paging, per-process address
  spaces, copy-on-write `fork`, demand paging (stacks and `mmap` memory, file pages read
  on first touch), file-backed `mmap` with `msync`, coherent `MAP_SHARED` (one page cache frame per file
  page, shared by every mapping and kept in step with `read`/`write`, and kept after
  `munmap` until memory runs short; dirty pages written back once 5 s old, or at once past
  a dirty-page limit), shared anonymous memory across `fork`, `mprotect`, `madvise` (with sequential
  read-ahead and random-access advice for file mappings), swap
  space on up to 8 disk partitions and MOSFS swap files with priorities (equal ones used
  in turns; `/proc/swaps`; pages written out ahead of need by a background thread
  below a low watermark, and under memory pressure before the out-of-memory killer
  acts; read back on touch; `swapon`, `swapoff`, `mkswap`), an out-of-memory killer
  (for page faults and for system calls such as `fork`, `execve` and `mmap`, which run
  again once memory is freed instead of failing with `ENOMEM`).
- Hardening: SMEP/SMAP on x86, PAN on AArch64, ASLR for stacks, mappings and the program
  image (programs are static position-independent executables, relocated by the kernel's
  loader), KASLR (the kernel image, heap, device mappings and kernel stacks move to random
  addresses at every boot), validated user
  pointers.
- POSIX processes: `fork`, `execve` (also from threaded processes), `waitpid`, signals with
  `sigaction` and `sigaltstack`, queued real-time signals (`sigqueue`, `sigtimedwait`), process groups and job control, `alarm` and interval timers,
  `poll`, `epoll` (level- and edge-triggered), pipes, PTYs, `/proc`.
- `ptrace` with breakpoints and single-stepping on both architectures.
- Users and groups: `/etc/passwd`, `/etc/group`, `/etc/shadow` (PBKDF2-HMAC-SHA256), Unix
  permissions with setuid/setgid and the sticky bit; `useradd`, `userdel`, `groupadd`,
  `groupdel`, `passwd`, `su`.
- Capabilities: root's privileges split into 15 capabilities (effective, permitted,
  inheritable and bounding sets, keepcaps, ports below 1024 need `net_bind_service`); the
  `caps` tool shows them and runs a command as another user with chosen capabilities.
- Disk quotas on MOSFS: per-user limits on space and files (`EDQUOT`, root exempt, `chown`
  moves usage), stored in a journaled block and counted at mount; `quota`, `setquota`.
- Access control lists on MOSFS and ext2/3/4 (named users and groups, a mask; on ext stored
  in the `system.posix_acl_access` extended attribute that Linux reads; `getfacl`, `setfacl`,
  `+` in `ls -l`, kept by `cp -p`) and lock-out after repeated failed logins (`/etc/faillock.conf`,
  `faillock`) for the console, graphical login, `su` and `passwd`.
- ACPI on x86: an AML interpreter loads the DSDT and SSDTs, routes PCI interrupts through the
  `_PRT` methods (also behind bridges and on GSIs 16–23), handles general-purpose events with
  their `_Lxx`/`_Exx` methods and `Notify`, and reads `\_S5` for power-off; reboot and the
  power button (fixed or a control-method button).

**Storage and file systems**
- Disk drivers: IDE (with bus-master DMA), AHCI (NCQ), NVMe, virtio-blk, USB mass storage,
  SD cards (SDHCI) on the Pi, RAM disk. Zero-copy DMA and several requests in flight.
- MOSFS, MOS's own file system: metadata journal with ordered data, write-back cache,
  crash-tested replay, extent trees with contiguous allocation, asynchronous sequential
  read-ahead; a host tool (`mosfs`) to build and check images.
- Read and write support for FAT12/16/32, ext2/3/4 (extents, htree directories, checksums)
  and NTFS (including reading compressed and sparse files), mounted automatically at
  `/mnt/<device>`. All written from the on-disk formats.
- `fsync`, `fdatasync` (per file on MOSFS: the cache up to the file's last change, without
  a checkpoint) and `sync`.

**Networking**
- NIC drivers: Intel e1000, e1000e (a Linux driver adapted through a small compatibility
  layer, GPL-2.0; TCP/UDP checksum offload both ways and jumbo frames up to a 9000-byte MTU)
  and virtio-net; USB network adapters of the CDC Ethernet (ECM) class on xHCI and the Pi's
  DWC2, with the link state from the adapter's notifications (the EHCI path and hot-plugging an
  adapter are written but untested); a loopback interface on every machine. Per-interface MTU
  (`ifconfig mtu N`).
- IPv4 and IPv6 (SLAAC, neighbour discovery, RDNSS, extension headers with Parameter Problem
  replies), ARP, ICMP and ICMPv6, fragmentation and
  reassembly, path MTU discovery (from ICMP, and by TCP probing that also finds black holes and
  raises a lowered MSS again), UDP, TCP (retransmission, flow and congestion control,
  out-of-order reception, window scaling, selective acknowledgements with loss recovery,
  timestamps with PAWS, non-blocking `connect`), DHCP, DNS (A and AAAA).
- BSD sockets for IPv4, IPv6 (dual stack) and Unix domain sockets, `sendmsg`/`recvmsg`
  with descriptor passing (`SCM_RIGHTS`) and sender credentials (`SCM_CREDENTIALS`,
  `SO_PASSCRED`), socket options including `SO_PEERCRED`.
- Utilities: `ifconfig` (also MTU and offloads), `ping`, `ping6`, `nslookup`, `nc`, `udpsend`.

**Input and USB**
- USB host controllers UHCI, EHCI, xHCI (several per machine) and DWC2 on the Pi, external
  hubs up to 5 tiers; hot-plug (devices attach and detach while running, on root ports and
  hubs); HID keyboards, mice and tablets; virtio-input.
- USB audio output: isochronous transfers on xHCI and a USB Audio Class 1 driver for
  headsets, speakers and sound cards; `/dev/dsp` takes 48 kHz 16-bit stereo and converts it
  to the device's rate and channels; `play` plays PCM WAV files (8/16-bit, mono/stereo, any
  rate) and tones.
- PS/2 keyboard and mouse with wheel on x86.

**Desktop**
- A graphical login, then a user-space compositor and window manager with shared-memory
  window surfaces, double-buffered drawing (no flicker) and occlusion culling; alpha
  blending (per-pixel alpha surfaces, window opacity), background blur behind translucent
  windows (frosted task bar and menu) and soft drop shadows.
- An on-screen keyboard for touch screens (letters, a symbol layer with Tab, Esc and the
  navigation keys, Shift and Ctrl): shown from the start on a phone, or with Ctrl+Alt+K;
  maximised windows make room for it. On a wide phone screen it floats, narrower with taller
  keys, and is dragged by its grip. Windows larger than the screen are made to fit it.
- `screenshot FILE.png` saves the screen (root only).
- Decorated windows that can be moved, resized, minimised and maximised; a task bar with a
  menu and clock; desktop icons and wallpapers (PNG, JPEG, BMP, PPM), configured in
  `/etc/desktop.conf` and each user's `~/.desktop.conf`.
- TrueType text with anti-aliasing, kerning (GPOS and `kern` tables) and light vertical
  hinting (alignment zones snapped to the pixel grid) in DejaVu Sans, and image decoders for
  PNG, JPEG, BMP and Netpbm, all written for MOS.
- Applications: terminal (its window size reaches the programs in it), file manager, text editor, image viewer (can set the wallpaper),
  system information, graphics demo.
- Display drivers with mode setting: QEMU std VGA and bochs-display (Bochs "dispi"),
  virtio-gpu (flushed updates, hardware cursor, two monitors as one desktop), and the firmware framebuffers (UEFI GOP,
  VBE, QEMU ramfb and the Raspberry Pi firmware, resizable on AArch64). `display` lists
  and changes the resolution; the desktop follows. `video=WxH` picks the starting mode.
- A shared clipboard: copy and paste text between the terminal (mouse selection), the
  editor and the file manager's fields, copy and paste files in the file manager, and
  `clip` to use it from the shell.

**Shell and tools**
- `/bin/sh` with a line editor (cursor movement, word motions, kill and yank, `^R` history search),
  Tab completion of commands, files and variables, a 500-line history kept in `~/.sh_history` with
  `!!`/`!N`/`!$` expansion, aliases, `~/.shrc`, builtins in pipelines and with redirections; scripting
  with shell variables, `if`/`while`/`until`/`for`/`case`, functions with `local` and `return`, `test`/`[`,
  `$((...))`, `${NAME:-WORD}` and `#`/`%` trimming, `read`, `eval`, subshells, `{ }` groups, backquotes,
  `2>`/`2>&1`, `NAME=VALUE cmd` and commands typed over several lines; pipes, redirection, `&&`
  and `||` lists, wildcards (`*`, `?`, `[...]`), `$(command)` substitution, background jobs (`wait` also works in scripts and `sh -c`),
  environment variables and scripts (`#!` lines, `$1`... `$#` `"$@"`, `shift`);
  about 50 utilities (`ls`, `cp`, `grep` with basic and extended regular expressions, `head`, `tail`, `find`, `ps`, `kill`,
  `free`, `dmesg`, `stty`, `su`, `passwd`, `date`, ...).
- Native development on MOS: the TinyCC C compiler (x86_64 and AArch64, rebuilds itself, `tcc -run` and C scripts),
  `make` (POSIX with common GNU extensions, parallel jobs with `-j` and a job server shared with recursive makes, VPATH, GPATH and archive members), `ar` (GNU long member names), `edit` (a full-screen console editor) and
  `db`, a source-level debugger (tcc's stabs and DWARF line tables) with conditional breakpoints and hardware watchpoints.
- GCC 15.2 and GNU binutils 2.44 on MOS (x86_64 and AArch64; build them once with
  `make toolchain`, then make the image with `make GCC=1`, see
  [toolchain/README](toolchain/README)): `gcc` and `g++` compile C and C++ natively, with libstdc++ (containers,
  strings, iostream, exceptions, RTTI); `as`, `ld`, `nm`, `objdump` and the other binutils.
- `man` with pages for every command, system call and library function, `man -k`, and the
  `more` pager.

**Libraries and SDK**
- MOS libc (stdio with exact `%f`/`%e`/`%g`, stdlib, string, math, pthreads, sockets, DNS,
  time with time zones (`TZ`, `/etc/timezone` and zoneinfo files), `pread`/`pwrite`,
  `utime`, signals, `glob`, POSIX `regex`, `getopt`/`getopt_long`, `termios`, `iconv` (UTF-8,
  UTF-16, UTF-32, Latin-1, ASCII), `fenv`, `uname`, `fcntl` record locks and `lockf`, wide
  characters and UTF-8, a "C" locale, shared objects loaded at run time with `dlopen`/`dlsym`
  into programs linked with `moscc -rdynamic`, built with `moscc -shared`) and MOS libc++ (`vector`,
  `deque`, `list`, maps, sets, `queue`, `stack`, `priority_queue`, `tuple`, the
  `<algorithm>` set, strings, iostreams with manipulators, string and file streams, threads,
  exceptions, RTTI).
- libmosgui for windows, drawing, TrueType text and images, callable from any thread (worker
  threads post events to the event loop with `mgui_post_event`).
- An SDK for Linux hosts: `moscc` and `mosc++` cross-compile C and C++ programs for any
  platform, `mosinstall` copies them into an image.

**Testing**
- One command (`make test-all`) runs the host unit tests, then boots every platform in QEMU
  on several machine models (IDE, AHCI, NVMe, virtio, USB, BIOS and UEFI) for kernel, shell,
  GUI, network and crash-recovery tests.
- Runs on real hardware from a USB stick (an AMD Ryzen laptop, see
  [docs/HARDWARE.md](docs/HARDWARE.md)).

Details, limitations and plans: [docs/ROADMAP.md](docs/ROADMAP.md).
Architecture: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md). Test report: [docs/TEST_REPORT.md](docs/TEST_REPORT.md).
Real hardware (booting from a USB stick): [docs/HARDWARE.md](docs/HARDWARE.md).

## Repository layout

```
boot/        x86_64/bios (MBR, stage 2), uefi/<arch> (UEFI loaders), aarch64/rpi3 (Pi boot files)
kernel/      arch/<arch>, core, mm, sched, proc, syscall, drivers, fs, net, ipc, gui
common/      freestanding code shared by kernel, libc and host tools (formatter, strings, MOSFS, FAT/ext/NTFS)
include/mos/ kernel <-> user ABI headers (syscalls, boot info, MOSFS, GUI, network)
libc/        MOS C library        libcpp/  MOS C++ library        libgui/  GUI client library
user/        bin/ (shell, utilities), gui/ (desktop apps), tests/ (test programs)
sdk/         moscc, mosc++, mosinstall, examples
ports/       third-party programs ported to MOS (tcc: TinyCC, LGPL-2.1)
man/         manual pages (man1, man2, man3, man7, man8)
tools/       mkimage.py, mosfs host tool        tests/  test runner, host unit tests
sysroot/     files copied into the root file system (/etc/desktop.conf, /etc/init.conf, ...)
docs/        design documents, development log, test report
```
