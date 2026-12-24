# MOS — a minimal 64-bit operating system

MOS is an independently developed x86-64 operating system: its own BIOS
bootloader, a modular monolithic C++ kernel, ring-3 processes, its own file
system (MOSFS), a TCP/IP stack, a windowing GUI and a C/C++ SDK. It runs in QEMU.
An AArch64 port runs on QEMU `virt` and the Raspberry Pi 3 (see [docs/ARM64.md](docs/ARM64.md)).

![login](docs/images/login.png) ![desktop](docs/images/desktop.png)

## Quick start (WSL / Linux)

Requirements: `gcc`/`g++` (tested with GCC 16), `nasm`, GNU `ld`, `make`,
`python3`, `qemu-system-x86_64`.

```bash
make -j16            # builds build/debug/mos.img (bootloader, kernel, root file system)
```

```bash
make run             # boots MOS in a QEMU window (login screen; serial console with text login on stdio)
```

```bash
make test            # host unit tests + QEMU boot tests (1 and 4 CPUs) + shell/GUI/network tests
```

`make BUILD=release` builds an optimised image under `build/release`.
`make run-headless` boots without a display (serial console only).

**Accounts.** MOS starts with a graphical login and a text login on the serial console.
The built-in accounts and their **default passwords** are `root` / `root` and `user` /
`user` (`user` is in group `wheel`, which may shut down). Change them in MOS with
`passwd`, or build with `make ROOT_PASSWORD=... USER_PASSWORD=...`.
`make run-virtio` boots from a virtio-blk disk with a virtio-net NIC (eth1) next to the e1000;
`make run-ahci` boots from a SATA disk on an AHCI controller;
`make run-uefi` boots the same image with UEFI firmware (OVMF) through its EFI system partition.

## Writing applications

```bash
make sdk                                    # populates sdk/include and sdk/lib
sdk/bin/moscc  hello.c   -o hello.mos       # C
sdk/bin/mosc++ hello.cpp -o hello.mos       # C++ (exceptions, RTTI, STL subset)
sdk/bin/mosinstall build/debug/mos.img hello.mos   # copy into the image as /bin/hello
```

See [docs/SDK.md](docs/SDK.md) and the examples in [sdk/examples](sdk/examples).

## What works

| Area | Status |
|---|---|
| Boot | Own MBR + stage 2: A20, E820, VBE 1024×768×32, long mode, MOS boot protocol |
| Kernel | GDT/TSS/IDT, ACPI MADT, LAPIC/IOAPIC, APIC timer, SMP (tested with 4 CPUs); ACPI power-off, reboot and power button; `/proc` |
| Memory | Bitmap PMM, 4-level paging, per-process address spaces, kernel heap, demand-paged user stacks, file-backed `mmap` with `msync`, OOM killer |
| Processes | Preemptive priority scheduler, kernel/user threads, futexes, mutex/semaphore/condvar, ELF64 loader |
| Syscalls | SYSCALL/SYSRET-style entry (iretq return) + `int 0x80`, validated user pointers |
| Storage | ATA PIO (LBA48), MBR partitions, block cache, MOSFS (journal-ready format), host `mosfs` tool |
| Libraries | MOS libc (stdio, stdlib, string, math, pthreads, sockets, DNS), MOS libc++ (containers, iostream, threads) |
| Shell | `/bin/sh` with history, pipes, redirection, env vars, scripts; ~40 utilities |
| Users | accounts in `/etc/passwd`, `/etc/group`, `/etc/shadow` (PBKDF2-HMAC-SHA256), graphical and console login, `su`, `passwd`, `id`, `chmod`, `chown`; Unix permissions enforced (owner/group/other, setuid/setgid, sticky `/tmp`) |
| GUI | User-space compositor + window manager (ports, shared-memory surfaces), TrueType text (DejaVu Sans), decorated movable/resizable windows, desktop and task bar from `/etc/desktop.conf` and `~/.desktop.conf`, wallpaper images (PNG, JPEG, BMP, PPM decoders in libgui), terminal, files, editor, image viewer, system info, demo |
| Input | PS/2 keyboard and mouse (wheel), USB (UHCI and xHCI, external hubs) with HID keyboard / mouse / tablet |
| Network | e1000, e1000e (Linux driver adapted, GPL-2.0), virtio-net, ARP, IPv4, ICMP, UDP, TCP (retransmission, flow + congestion control), DHCP, DNS, BSD sockets; IPv6 basics (link-local, SLAAC, neighbour discovery, `ping6`); Unix domain sockets; `epoll` |

Details, limitations and plans: [docs/ROADMAP.md](docs/ROADMAP.md).
Architecture: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md). Test report: [docs/TEST_REPORT.md](docs/TEST_REPORT.md).
Real hardware (booting from a USB stick): [docs/HARDWARE.md](docs/HARDWARE.md).

## Repository layout

```
boot/        stage 1 (MBR) and stage 2 bootloader
kernel/      arch/x86_64, core, mm, sched, proc, syscall, drivers, fs, net, gui
common/      freestanding code shared by kernel, libc and host tools (formatter, strings, MOSFS core)
include/mos/ kernel <-> user ABI headers (syscalls, boot info, MOSFS, GUI, network)
libc/        MOS C library        libcpp/  MOS C++ library        libgui/  GUI client library
user/        bin/ (shell, utilities), gui/ (desktop apps), tests/ (test programs)
sdk/         moscc, mosc++, mosinstall, examples
tools/       mkimage.py, mosfs host tool        tests/  test runner, host unit tests
sysroot/     files copied into the root file system (/etc/desktop.conf, /etc/init.conf, ...)
docs/        design documents, development log, test report
```
