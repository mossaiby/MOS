# Testing Strategy

`make test` runs the tests of one platform (`make ARCH=aarch64 MACHINE=rpi3 test`, ...),
`make test-all` those of every platform; both write `build/test-report.md`
(snapshot: [TEST_REPORT.md](TEST_REPORT.md)). The runner is `tests/run_tests.py`
(`--platform x86_64-pc,aarch64-virt`, `--platform all`, `--only shell,power`, `--no-host`).
Every result is named `test@platform` (`test@x86_64-pc:q35` for a machine variant).
It runs the host tests, the boot chains, the RAM-disk boot, the shell session and the power-cut
test at the same time, within a budget of virtual CPUs (3/4 of the host's threads, at most 12).
A boot counts as hung when its log does not grow for 90 seconds.

## Levels

| Level | Where | What |
|---|---|---|
| Host unit tests | `tests/host/host_tests.c` (built with the host compiler) | formatter; MOSFS core on a RAM disk: format, large files through double-indirect blocks, sparse files, truncate, 200-entry directories, rename/unlink/rmdir errors, space reclamation, remount persistence, corruption detection by `mosfs_check`; TrueType rasteriser with DejaVu Sans (metrics, advance widths, glyph shapes of H and O, anti-aliasing, UTF-8 composite glyph); journal: log wrap-around, replay of a committed transaction whose home writes were lost, volumes without journal; **crash consistency**: a workload of creates, writes, renames, unlinks and mkdirs is cut after every possible number of disk writes (≈400 write-through, ≈300 with a model of the kernel's write-back cache), and every image must recover to a state with no `mosfs_check` problems in which every file is empty or holds exactly its own contents |
| Kernel "early" tests | `KTEST("early", ...)` after memory/interrupt init | PMM, contiguous allocation, VMM map/translate, address-space lifecycle (no leaked frames), heap stress + integrity walk, aligned/realloc/new, formatter, timer ticks |
| Kernel "late" tests | `KTEST("late", ...)` with scheduler, SMP, disk and network up | kernel mutex across 8 threads (verifies threads ran on several CPUs), sleep, semaphore timeout, condvar; ring-3 process from disk running the user test suite; user fault isolation; C++ runtime test program; VFS file/directory/pipe operations; disk persistence counter; window system end to end: `/bin/compositor` and `/bin/gtest` as user processes, framebuffer checks, injected mouse/keyboard input, title-bar drag, close button, cleanup after a killed client, display returned to the console when the compositor exits; DHCP + ICMP; USB enumeration; IDE DMA and AHCI data path (multi-command reads compared with small reads, odd-sized write/read-back of an unused disk gap, DMA/interrupt counters), virtio-blk I/O (multi-request reads, write/read-back, interrupt delivery); `dev::dma_map` (direct-map, heap and user addresses, segment limit); four threads reading different regions of the same disk at once compared with single-threaded reads, plus kernel-stack and odd-addressed buffers, on IDE, AHCI and virtio-blk, asserting queue depth > 1 (AHCI NCQ, virtio-blk slots), zero-copy commands and the bounce fallback and virtio-net presence (skipped without VirtIO devices); SMEP/SMAP (x86) and PXN/PAN (AArch64) enforcement via fault-recovery probes; ASLR layouts of four processes; per-CPU load spreading, pinned threads never leaving their CPU, moving the running thread across CPUs |
| User-mode tests | `user/tests/utest.c`, `cxxtest.cpp`, `gtest.c`, `ptest.c` | libc (malloc, printf/scanf, math, qsort, setjmp, EFAULT/EBADF), pthreads mutex/cond/TLS, sleep, sysinfo; C++ exceptions, RTTI, containers, smart pointers, std::thread; GUI client; process model (`ptest`, 28 checks, reported as `PTEST` results): fork + wait status, copy-on-write isolation of a 1 MiB buffer, memory returned after 16 forks, exec/execvp/exec failure, handlers, siginfo, blocked/pending/ignored signals, FPU state across a handler, SIGSEGV handler + siglongjmp, default actions (TERM, KILL, ABRT, SEGV, PIPE, STOP ignored), EINTR from a blocking pipe read, sigsuspend, SIGCHLD, ports (named/unique, NOWAIT, timeout, sender pid, size limit, full queue, death with owner) and shared memory between processes (grant required), ASLR across execs (stack and heap differ, code static), layout kept by fork, affinity pinning checked with `sched_getcpu`, getrandom; job control, timers, descriptors and poll; `/proc` files, file-backed `mmap` (private, shared with `msync`, write-back at exit), the OOM killer on a simulated small machine; Unix domain sockets (stream and datagram, `socketpair`, refused connections, EOF after close and shutdown, EPIPE, non-blocking mode, a large transfer, name reuse after close); `epoll` (level, edge, one-shot, hang-up, removal on close, adding itself refused); IPv6 address text forms, link-local and SLAAC addresses, `ping6` to the host and a timeout; UDP and TCP over `::1`, a dual-stack listener and an IPv4 client, `IPV6_V6ONLY`, socket options and `SO_ERROR`, numeric IPv6 `getaddrinfo`, `SO_PEERCRED` on a socketpair and a connection, the Unix socket collector (self and two-socket cycles freed, a reachable socket kept); exec with sleeping, blocked and spinning threads, and exec from a second thread; `ptrace`: the exec stop, peek and poke (and a bad address), 20 single steps, a breakpoint written into code and the resume past it (the tracer's own code intact), `GETSIGINFO`, a signal swallowed or delivered by the tracer, attach and detach of a running process, `PTRACE_KILL`, and the `ESRCH`/`EPERM` errors |
| QEMU boot tests | runner | test image (boot flag bit 0) booted with 1 and 4 CPUs; pass = all KTESTs pass, `KTEST-DONE`, QEMU exit code via `isa-debug-exit`; kernel panics are detected and reported |
| System tests | runner | normal image booted; console login as root, then `/bin/sh` driven over the serial console: accounts (`id`, `ls -l /etc/shadow`, `su user -c ...` with a denied read, `passwd user` then `login` with the new password, `su` with a wrong and the right root password, `exit`), utilities, pipes, redirection, env, `ptest` as a child of the shell, `kill -l`, ^C interrupting `sleep` (exit status 130), SDK example programs, tcc and `db` (breakpoints, `bt`, `finish`, `next`/`step`, locals, `p/x`, `x/s`, `set $reg`, `list`, on a `tcc -g` program), networking against host peers (TCP/UDP echo, DNS A and AAAA), inbound TCP via port forward, `ifconfig` showing the SLAAC address, `ping6`, power-off; separate boots run `reboot` (QEMU restarts the guest) and press the ACPI power button over QMP (orderly shutdown) |
| VirtIO boot | runner | test image booted with `-drive if=virtio` and `virtio-net-pci` (no IDE disk, no e1000): root mount, programs, DHCP/ping all over VirtIO; only failures and VirtIO tests are listed separately |
| AHCI boot | runner | `pc` machine with a PCI AHCI controller and the disk on SATA port 0 (no IDE disk) |
| e1000e boot | runner | `pc` machine with an Intel 82574L (`-device e1000e`) as the only NIC, driven by the adapted Linux e1000e driver; all kernel tests, `e1000e_linux_driver` listed separately |
| q35 boot | runner | `q35` machine (ICH9: built-in AHCI, different PCI interrupt routing) with an xHCI controller, a hub, a keyboard behind it and a tablet |
| UEFI boot | runner | the test image started by OVMF from its EFI system partition (`BOOTX64.EFI`); passes only if the loader's banner and the kernel's `UEFI boot` line appear |
| Big-machine boot | runner | 40 CPUs and 6 GiB (3.5 GiB below 4 GiB, the rest above) with 32-bit DMA devices (IDE, UHCI): every CPU must come online, all RAM must be mapped cached, general allocations must come from above 4 GiB |
| Laptop boot | runner | model of the real-hardware target (see HARDWARE.md): q35 + OVMF, `EPYC-Milan,+x2apic` CPU (AMD Zen 3), 8 CPUs, 3 GiB (part above 4 GiB), an NVMe disk without a MOS driver, no NIC, two xHCI controllers (hub + keyboard + tablet on one, a `usb-storage` stick with the image on the other); passes only if the root file system is mounted from `usb0p1`. Exercises x2APIC, MSI (AHCI), PM-timer calibration, multiple xHCI controllers and the USB mass-storage driver (`usb_msc_io`, `platform_interrupts_and_timers`) |
| RAM-disk boot | runner | the same machine with the image on the NVMe disk only: OVMF boots it, MOS cannot drive it, and the root file system must be the loader's RAM copy (`rd0`); not part of the persistence chain |
| USB input | runner + kernel | `usb_hid_reports` prints `USB-INPUT-READY`; the runner injects a key press and a tablet move through QMP (`input-send-event`); the kernel checks the decoded key and position. UHCI boots put the keyboard behind a hub too |
| Power-cut recovery | runner | the normal image is killed (`SIGKILL` of QEMU) 0.5–6.5 s into a shell session that copies, renames and deletes files; after each cut the host tool recovers and checks a copy, then MOS boots the crashed disk (journal replay, kernel check with 0 problems, shell prompt); 4 cuts on one disk |
| Every platform | runner + kernel | the same parts on `x86_64-pc`, `aarch64-virt` and `aarch64-rpi3`: the test image's boot (every kernel, user, process and GUI test; the kernel command line `test` where QEMU loads the kernel), the shell session (identical commands, plus `uname -m`, the CPU count in `/proc/cpuinfo`, `cxxtest` and a file that must survive), `reboot`, the power button over QMP (ACPI on the PC, a PL061 GPIO key on `virt`), the power-cut recovery and networking where the machine has a NIC. `aarch64-virt` tests on a Cortex-A76 (PAN) and runs its shell on a Cortex-A53 (no PAN); `aarch64-rpi3` adds the BCM interrupt controllers, 4 cores, the mailbox framebuffer, the SD card root and DWC2 USB (hub, keyboard, tablet, a FAT stick) |
| Reboot persistence | runner | chains of test boots each share one disk image (`x86_64-pc`: IDE smp1, IDE smp4, virtio, AHCI; e1000e, q35; UEFI, laptop over USB storage. `aarch64-virt`: virtio-mmio, PCIe AHCI + xHCI + e1000 + NVMe, PCIe NVMe + UHCI + e1000e, UEFI through AAVMF); the on-disk boot counter must advance from boot to boot |

## QEMU configuration used by tests

`-machine pc -m 512M -smp 1|4`, CPU `qemu64` for the 1-CPU boot (no SMEP/SMAP/RDRAND: fallback paths) and `qemu64,+smep,+smap,+rdrand` for the 4-CPU, q35 and shell-session boots, IDE disk image, `-serial file:`, `-display
none`, `isa-debug-exit`, `-netdev user` + `e1000`, `piix3-usb-uhci` with
`usb-kbd` and `usb-tablet` on separate root ports.

## Adding tests

- Kernel: `#include "core/ktest.h"` and `KTEST("late", name) { KEXPECT(cond); return true; }`
  in any kernel source file; it is registered automatically.
- User: add a program under `user/tests` and a `run_program()` KTEST, or add a
  `(command, expected output)` pair to the shell script in `run_tests.py`.

## Visual checks

`scripts/screenshot.py IMAGE OUT.png [--wait S] [--cmd "monitor cmd"] [--shot F] [--qemu ARGS]`
boots headless, drives the machine through the QEMU monitor (`sendkey`,
`mouse_move`, `mouse_button`) and saves PNG screenshots.

## Known gaps

No host-side unit tests for the TCP state machine (it is exercised end to end
instead); no fuzzing; no long-running stress tests; no tests on real hardware.
