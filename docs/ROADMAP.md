# Roadmap and Status

Legend: **done** = implemented and covered by tests; **partial** = works with
documented limitations; **planned** = not implemented.

## Phases

| Phase | Deliverable | Status |
|---|---|---|
| 0 Architecture & environment | design documents, repository, build system | done |
| 1 Bootable kernel | MBR, stage 2, long mode, serial, boot protocol | done |
| 2 Memory & interrupts | PMM, VMM, heap, GDT/IDT, exceptions, APIC timer | done |
| 3 Processes & SMP | APs, scheduler, threads, ring 3, syscalls | done |
| 4 Storage & executables | ATA, block layer, MOSFS, VFS, ELF loader | done |
| 5 Libraries & shell | libc, libc++, shell, utilities, SDK | done |
| 6 Graphics & input | framebuffer, compositor, WM, PS/2, USB HID, apps | done |
| 7 Networking | e1000, ARP/IPv4/ICMP/UDP/TCP, DHCP, DNS, sockets | done |
| 8 Driver expansion | VirtIO, DMA, Linux driver adaptation, optimisation | plan items done: virtio-blk, virtio-net, ATA DMA, AHCI, xHCI + hubs, UEFI loader, copy-on-write fork, exec, POSIX signals, MOSFS journal + write-back cache, per-CPU scheduling, SMEP/SMAP, ASLR, user-space compositor + TrueType, users/login/permissions, Linux e1000e (82574L) adapted through a small compatibility layer; q35 machine supported. Phase complete; open: more real-hardware NICs |
| 9 System interfaces | `/proc`, file-backed `mmap`, OOM killer, Unix domain sockets, `epoll`, ACPI reboot and power button, IPv6 basics | done (limitations below); next: IPv6 sockets, demand-paged file mappings |
| 10 ARM64 port | arch split, AArch64 kernel and libc, QEMU `virt`, Raspberry Pi 3 (interrupts, framebuffer, SD card, DWC2 USB); platforms as equals (`<arch>-<machine>` build, layout, SDK, tests); PCIe on `virt` with every PCI driver (AHCI, NVMe, e1000, e1000e, xHCI, UHCI, virtio-pci); UEFI boot on AArch64 | done on QEMU; next: Pi Ethernet (LAN9514), a run on a real board, GICv3 |
| 11 System interfaces 2 | loopback interface (`lo`, 127.0.0.0/8, also without a NIC), `fsync`/`fdatasync`/`sync`, `sigaltstack` with `SA_ONSTACK`, `sendmsg`/`recvmsg` with scatter-gather and `SCM_RIGHTS` descriptor passing over Unix sockets, `readv`/`writev` | done on every platform; next: IPv6 sockets, `SO_PEERCRED`, a collector for socket cycles |
| 12 Native tools | TinyCC ported (`ports/tcc`, LGPL): a C compiler on MOS for x86_64 and AArch64 writing static ELF against MOS libc, with headers, `crt0.o` and libraries in `/usr`, rebuilding itself; `man` with pages for the commands, the system calls, libc, libmosgui, the SDK and an overview, `whatis` index and `man -k`; the `more` pager; a coverage check that fails on an undocumented function, program or system call; `make` (POSIX with the common GNU extensions: functions, pattern and static pattern rules, conditionals, `include`); `ar` (tcc's archiver); `edit`, a full-screen console editor; the terminal window size (`TIOCGWINSZ`/`TIOCSWINSZ`, `SIGWINCH`, `stty`) | done on every platform; next: a C++ compiler on MOS (see below) |
| 13 System interfaces 3 | UDP and TCP over IPv6 (`AF_INET6`, `::1` loopback, dual-stack sockets with IPv4-mapped peers, `IPV6_V6ONLY`), numeric IPv6 in `getaddrinfo`; `getsockopt`/`setsockopt` system calls (`SO_TYPE`, `SO_ERROR`, `SO_DOMAIN`, `SO_ACCEPTCONN`, `SO_PEERCRED`); a garbage collector for Unix sockets caught in `SCM_RIGHTS` cycles; `execve` from multi-threaded processes | done on every platform; next: IP fragmentation, AAAA lookups |
| 14 Debugger | `ptrace` (`TRACEME`, `ATTACH`/`DETACH`, `PEEKDATA`/`POKEDATA` into private copies of code pages, `GETREGS`/`SETREGS`, `GETSIGINFO`, `CONT`, `SINGLESTEP`, `KILL`): signal and exec stops reported to the tracer through `waitpid`, the other threads held while one is stopped, single-step on both architectures (x86 TF, AArch64 software step), user breakpoints (`int3`, `brk`); `db`, a source-level debugger that reads ELF symbols and tcc's stabs: breakpoints by function, file:line or address, step/next/stepi/finish, typed locals and globals, registers, memory, backtraces, attach | done on every platform; watchpoints in phase 29; next: DWARF line tables for host-built programs |
| 15 Networking 3 | IPv4 fragmentation and reassembly, IPv6 Fragment headers (UDP datagrams up to 65507/65527 bytes), out-of-order TCP reception (up to 8 ranges held in the receive ring, early FIN), non-blocking `connect` (`EINPROGRESS`, `EALREADY`, writable or `POLLERR` when done, `SO_ERROR`), AAAA lookups (`getaddrinfo` lists A and AAAA results, DNS server over IPv6 from RDNSS), `nslookup` showing both | done on every platform; next: path MTU discovery |
| 16 Memory 2 | demand paging: `mmap` memory reserved as regions and filled on first touch (zeros, or file pages read lazily), several threads faulting on one page get one frame, `MAP_POPULATE`, no reservation beyond all memory for private mappings; `mprotect` (read-only, `PROT_NONE`, executable for generated code, region splits, `EACCES` on read-only shared files); `madvise`/`posix_madvise` (`WILLNEED`, `DONTNEED`); `/proc/<pid>/maps` lists each region with its present pages; `ptrace` reads untouched pages | done on every platform |
| 17 Usability | shell: `&&` and `\|\|` lists, wildcards (`*`, `?`, `[...]`, sorted, dot files only by `.`), `$(command)` substitution (split into words unless quoted, skipped with its pipeline), `true`/`false`/`:`; libc `glob`, `globfree`, `fnmatch`; terminal text selection with copy (Ctrl+Shift+C) and paste, paste into the editor's and file manager's fields (`mgui_clipboard_paste_line`), `clip` for the clipboard from the shell, the clipboard emptied at logout | done |
| 18 Accounts and terminal size | `useradd` (`-m`, `-d`, `-s`, `-g`, `-G`, `-c`, `-u`; next free id from 1000; no password until `passwd`), `userdel` (`-r` removes the home directory; group memberships dropped), `groupadd` (`-g`), `groupdel` (not a primary group); `/etc/passwd`, `/etc/group` and `/etc/shadow` rewritten through a temporary file with their modes kept; the terminal window sets its pseudo-terminal's size and updates it on resize (SIGWINCH), so `stty size`, `edit` and `more` fit the window | done |
| 19 Display drivers | a display layer in the kernel with mode setting: the Bochs/QEMU "dispi" interface (std VGA, bochs-display), virtio-gpu (2D resources, flushed updates, hardware cursor plane, the host's preferred size), mode changes for the firmware framebuffers on AArch64 (QEMU ramfb, the Raspberry Pi mailbox); `video=WxH` on the kernel command line; system calls for display information, mode setting, flushing and the cursor; the compositor flushes its damage, uses the hardware cursor and follows a mode change (windows, desktop, panel and wallpaper re-laid out); `display` to list and set modes | done on every platform |
| 20 Compositor alpha blending | windows with per-pixel alpha (premultiplied ARGB, `MOS_WIN_ALPHA`) and a per-window opacity (`mgui_set_opacity`, decoration included), soft drop shadows under decorated windows, a translucent task bar; blending only where needed (opaque windows still hide what is below without drawing it) | done |
| 21 Security 2 | login lock-out after repeated failures (`/etc/faillock.conf`: deny, unlock_time; `faillock` to list and reset; console and graphical login, `su`, `passwd`); POSIX-style ACLs on MOSFS (named users and groups with a mask, stored in one block per inode and checked by fsck; `getfacl`, `setfacl`, `ls -l` marks them) | done |
| 22 Kernel 2 | per-CPU scheduler locks (one lock per run queue; the global lock only for wait queues, sleepers and thread state changes); KASLR on x86_64 and AArch64 (the kernel moves to a random 2 MiB-aligned address at boot, using a relocation table built from `--emit-relocs`) | done |
| 23 Storage 3 | MOSFS extent trees (root in the inode, 340-entry node blocks, splits and merges, up to 4 levels; on by default, old pointer-mapped files keep working; checked by fsck) with contiguous allocation (a file written in order is one extent); sequential read-ahead (a per-volume window of 32 blocks, coalesced device reads of up to 128 KiB straight into the block cache) | done |
| 24 Memory 3 | coherent `MAP_SHARED`: a page cache gives every mapping of a file page the same frame (`PTE_PCACHE`), kept in step with `read`/`write`/`truncate` on MOSFS and FAT/ext/NTFS; `fork` shares the pages, the child writes back its own changes; `MAP_SHARED \| MAP_ANONYMOUS` shared with children; `FileShared` in `/proc/meminfo` | done on every platform |
| 25 Networking 4 | TCP window scaling (256 KiB buffers, shift 3) and selective acknowledgements: SACK blocks for data held out of order, a sender scoreboard and fast recovery that resends only the holes; options negotiated in the handshake | done on every platform |
| 26 USB 2 | hot-plug on every controller (root-port connect changes and hub status-change endpoints; a removed device is detached with everything behind it, its mass-storage I/O fails, the controller frees its slot and pipes); an EHCI driver (high-speed control, bulk and interrupt transfers; full/low-speed ports handed to the companion) | done on every platform |
| 27 Tools 2 | `make -j` (parallel jobs): every target whose prerequisites are made starts while a job slot is free; after a failure make waits for the running jobs (`-k` keeps starting others); no job server for recursive makes | done on every platform |
| 28 C++ on MOS | step 1 done: wide characters (UTF-8 `mbrtowc`/`wcrtomb` and the string conversions, `wcs*`/`wmem*`, `wcsto*`, `isw*`/`tow*`, `wcwidth`, wide stdio and `swprintf`) and a "C" locale with UTF-8 (`setlocale`, `localeconv`, `newlocale`, `nl_langinfo`), with `<cwchar>`, `<cwctype>` and `<clocale>`; steps 2–4 (libstdc++, binutils, `cc1plus`) not started, see the assessment below | step 1 of 4 done |
| 29 Debugger 2 | hardware watchpoints: `ptrace(PTRACE_SETWATCH)` with four slots per process (1/2/4/8 bytes, stores or all accesses), loaded into the debug registers on a switch to one of its threads (x86 DR0–DR3/DR7; AArch64 DBGWVR/DBGWCR, the faulting access stepped over before the stop is reported), only user accesses reported, cleared on exec and detach; `db`: `watch`, `awatch` (old and new values), `break LOC if COND`, `condition N` | done on every platform |
| 30 Tools 3 | `make`: `VPATH` and `vpath PATTERN DIRS` (prerequisites found in other directories, `$<`/`$^` give the found path, a target that must be remade is made here), archive members `lib.a(m.o)` (dated by the member's time in the archive, `lib.a(a.o b.o)` groups, `$%`, the built-in `(%): %` rule, members of one archive put in one at a time under `-j`); `ar r` replaces or adds members and keeps the others, and records each member's modification time | done on every platform |
| 31 Networking 5 | TCP timestamps (RFC 7323: offered on every SYN, on every segment once agreed, an RTT sample from each echo, PAWS drops old duplicates, the MSS 12 bytes smaller); path MTU discovery for IPv4 and IPv6 (segments sent with "don't fragment", ICMP "fragmentation needed" and ICMPv6 "packet too big" checked against the connection's sequence numbers, the MSS lowered and the data in flight resent at once, a per-destination cache that ages out after 10 minutes and also sizes UDP fragments) | done on every platform |
| 32 Security 3 | static PIE: the system's programs and SDK programs are built with `-fpie` and linked `-static -pie` at 0; the loader applies their `R_*_RELATIVE` relocations (RELA, the PLT table and RELR) and puts the image at a random page-aligned base (24 bits of pages above 4 MiB), passed to the program as `AT_BASE`; libc's startup finds its TLS image, unwind tables and image bounds through it; `db` moves a PIE's symbols and line table to where the image was loaded; fixed-address programs (built by `tcc` on MOS) still load at their address | done on every platform |
| 33 Memory 4 | swap space on a disk partition (MBR type 0x82, `MOSSWAP1` signature): when a page fault finds memory short, pages of processes (anonymous memory, stacks, private file pages; not shared file mappings or traced processes) are written out in batches, pages not touched recently first, before the OOM killer acts; a swapped page comes back on its next touch, from user code or a system call's buffer; `fork` shares swapped pages, `mprotect` and `munmap` handle them; `swapon`/`swapoff`/`mkswap`, `free` and `/proc/meminfo` show it; init turns it on at boot; the images have a 16 MiB swap partition (`SWAP_MB`); the OOM killer no longer kills a second process while its first victim is still exiting | done on every platform |
| 34 Signals 2 | queued real-time signals `SIGRTMIN`..`SIGRTMAX` (32..64): each instance delivered once with its own siginfo, in order, lowest signal first, up to 64 pending per process; `sigqueue` with a value (`SI_QUEUE`), `sigwaitinfo`/`sigtimedwait`/`sigwait`; `si_uid` in siginfo; `kill -l` and the shell list them | done on every platform |
| 35 Interrupts 2 | PCI MSI-X: one vector (table entry 0, the others masked) per function, tried before MSI and INTx; NVMe enables it before the controller and completes its commands through it (QEMU's NVMe has MSI-X but no MSI); virtio-pci block, network and input devices map their configuration and queue interrupts to it; works through the local APIC on x86 and GICv2m on `virt`; a kernel test checks NVMe interrupts on MSI-X | done on every platform with PCI |
| 36 Memory 5 | `kpaged`, a kernel thread: pages out to swap space while free memory is under a low watermark (the user reserve plus 1/128 of memory), up to a high one, so allocations rarely wait for the disk (`bg_pageouts`, `low_pages`, `high_pages` in `mos_swapinfo`, an Ahead column in `swapon`); writes dirty `MAP_SHARED` pages back every 3 s without `msync` (`WrittenBack` in `/proc/meminfo`); stopped before shutdown | done on every platform |
| 37 System interfaces 6 | `SCM_CREDENTIALS` on Unix sockets: with `SO_PASSCRED` set (inherited by accepted sockets) `recvmsg` reports each message's sender pid, uid and gid, a stream read never mixing two senders' bytes; a sender may name its own pid and any of its real, effective or saved ids (root: any), else `EPERM`; `cp -p` keeps the permission bits, the owner (as root) and an ACL, and a plain `cp` gives new files the source's mode less the umask | done on every platform |
| 38 Memory 6 | the page cache outlives mappings: pages stay cached after `munmap` (written back first) and the next mapping finds them, dropped least recently used first when memory runs short (`kpaged` and the OOM path, before swap), beyond an eighth of memory unmapped, or when the file is removed (unlink, rename over it, last close after that); dirty `MAP_SHARED` pages written back by age (5 s, checked every second) and at once beyond a dirty limit (1/64 of memory, at least 4 MiB); `/proc/meminfo` `FileCached`, `Dirty`, `DirtyLimit` | done on every platform |
| 39 Memory 7 | swap files on MOSFS (mapped to runs of device sectors at `swapon`, locked with `ETXTBSY` while on; holes refused) and up to 8 swap areas at once, each with a priority (`swapon -p`; the highest with room takes new pages, equal ones in turns); `swapon -a` turns on every swap partition, `swapoff` drains one area; `MOS_SWAP_LIST` and `/proc/swaps` | done on every platform |
| 40 Memory 8 | system calls short of memory (`fork`, `execve`, `spawn`, `mmap`, `pipe`, sockets and others that undo their work) reclaim as a page fault does (cached pages, swap, the OOM killer) and run again instead of failing with `ENOMEM`; `OomKills` and `SyscallRetries` in `/proc/meminfo` | done on every platform |
| 41 Memory 9 | `madvise` read-ahead advice: `MADV_SEQUENTIAL` fills 32 file pages per fault, `MADV_RANDOM` turns MOSFS read-ahead off for the region's faults; per-file `fsync` on MOSFS (the cache written in order up to the file's last change, no checkpoint, other files' later changes left cached) | done on every platform |
| 42 Memory 10 | Asynchronous MOSFS read-ahead: requests queued in four slots per volume and read by the `mosfs-ra` thread while the reader works through cached blocks; a reader takes over a request not yet started or waits for one in progress; blocks written meanwhile are never replaced by the older read | done on every platform |
| 43 Security 1 | Capabilities: 14 Linux-numbered capabilities with effective, permitted, inheritable and bounding sets and keepcaps (`SYS_CAPCTL`); every privilege check uses them instead of uid 0; ports below 1024 need `net_bind_service`; `/proc/PID/status` lines; the `caps` tool | done on every platform |
| 44 Security 2 | Disk quotas on MOSFS: per-user limits on space and inodes in a journaled quota block (checked by fsck), usage counted from the inode table at mount and kept up to date by the allocator; `EDQUOT` for writes, new files and directories over a limit; `CAP_SYS_RESOURCE` exempt; `chown` moves usage; `SYS_QUOTACTL`; the `quota` and `setquota` tools | done on every platform |

## Definition-of-success checklist

| # | Criterion | Status |
|---|---|---|
| 1 | QEMU boots a MOS disk image | done |
| 2 | Own bootloader | done |
| 3 | 64-bit kernel initialises | done |
| 4 | Multiple CPUs detected and initialised | done (tested with 4) |
| 5 | Memory management and preemptive multitasking | done |
| 6 | User processes in ring 3 | done |
| 7 | MOS mounts its own file system | done |
| 8 | User logs in to a native shell | done — graphical login (greeter → desktop session) and console login; `su`, `passwd` |
| 9 | Graphical desktop | done (starts at boot) |
| 10 | Mouse and window interaction | done (PS/2 and USB tablet) |
| 11 | Multiple applications, each in its own window | done |
| 12 | Applications loaded from MOSFS | done |
| 13 | Host-compiled C and C++ applications via the SDK | done |
| 14 | They run natively on MOS | done |
| 15 | Applications use files and TCP/UDP | done |
| 16 | Automated test suite passes | done (`make test`) |

## Known limitations (selected)

- Kernel: swap files only on MOSFS; kernel stacks' virtual range is not recycled; KASLR has about
  nine bits of entropy (2 MiB slots in one GiB).
- Security: Unix users/groups, file permissions, ACLs, capabilities and per-user
  quotas on MOSFS (no file capabilities; ACLs are not supported on FAT/ext/NTFS); default passwords must be changed; SMEP/SMAP when the CPU has
  them; ASLR for stack, mmap, thread stacks and the program image, but programs that
  `tcc` builds on MOS are fixed-address and their image does not move.
- Storage: up to 8 requests in flight on virtio-blk and AHCI (NCQ), one per IDE channel; zero-copy DMA with bounce-buffer fallback; the MOSFS cache reads ahead asynchronously (one background read-ahead thread; misses and write-back are still synchronous for the caller); metadata journal with ordered data, 5 s write-back; `fsync` writes the cache up to the file's last change (blocks written before it, of any file, go too).
- GUI: user-space compositor with alpha blending but no blur; display drivers for QEMU's std VGA/bochs-display and virtio-gpu (2D only, no 3D acceleration) and the firmware framebuffers, no drivers for real GPUs (Intel, AMD, NVIDIA), one screen; TrueType without hinting/kerning; libmosgui single-threaded.
- USB: UHCI, EHCI and xHCI (several controllers) with hubs and hot-plug; HID and mass storage (bulk-only, xHCI only); no isochronous transfers.
- Network: e1000e without offloads/jumbo frames; TCP path MTU discovery only from ICMP (no PLPMTUD probing, and a lowered MSS is not raised again on a live connection); IPv6 without extension headers other than Fragment; `EPOLLET` approximate.
- Memory: the page cache holds only pages of `MAP_SHARED` mappings (`read` and `write` go through the file systems' block caches); swap and the OOM killer act on page faults and on the system calls that can run again (others, such as `write` to a pipe, get `ENOMEM`).
- Native tools: tcc, `make`, `ar`, `edit` and `db` (no C++ compiler on MOS); no `-run`; `db` has
  four hardware watchpoints of up to 8 bytes (no software watchpoints for larger objects) and reads line information only from tcc's stabs;
  `make -j` has no job server (a recursive make runs its own jobs), and `make` has no GPATH and reads only short-name archives (members of up to 15 characters); man pages are plain text (no
  roff); the console (shared by the screen and the serial line) does not report its size
  (`stty rows N cols M` sets it); terminal windows do.
- C++ on MOS (assessed in phases 12 and 28): MOS libc++ is a subset (no `std::list`, `deque`,
  locales or iostream formatting), so no C++ compiler builds against it. The path is a
  cross-built GCC: (1) ~~wide characters and a "C" locale in libc~~ done in phase 28 (one
  locale, UTF-8; case mapping for Latin, Greek and Cyrillic only); (2) GCC's libstdc++ built for
  MOS, next to or in place of libc++; (3) binutils (`as`, `ld`) for MOS, since tcc's assembler
  cannot take GCC's output on AArch64; (4) `cc1plus` and the driver, statically linked, which
  needs about 100–200 MB of memory per compile and file-backed `mmap`. How hard the rest is:
  each of steps 2–4 is a port of a large GNU package (GCC alone is millions of lines, and
  libstdc++ needs a working `configure` against MOS's libc), so each is a project of its own
  rather than a phase, and none can start until the GCC and binutils sources are available to
  the build (they are not vendored, and the development sandbox could not download them).
  Expect gaps in libc to turn up during step 2 (`iconv`, `<fenv.h>`, the `_l` locale variants).
- Boot: BIOS and UEFI on x86 (hybrid image), UEFI or a Linux-style `Image` load on AArch64; x86 kernel image limited to ~1 MiB by the disk layout (LBA 64–2047); no Secure Boot.
- Real hardware (see HARDWARE.md): NVMe untested on the laptop; no I2C HID touchpads, Wi-Fi, USB NICs, GPU drivers or ACPI AML (battery, thermal, sleep, lid; the power button works only as a fixed-feature button); root file system from a USB stick or the loader's RAM copy.

## Phase 8 plan (next steps)

0. ~~Real-hardware bring-up on the development laptop (Ryzen 7 5800U, UEFI)~~ done: hardware audit (HARDWARE.md), UEFI loader robustness (staged kernel, relocatable boot structures, native GOP mode, RAM-disk root), x2APIC, ACPI PM timer, PCI MSI, uncached MMIO / write-combining framebuffer, multiple xHCI controllers, USB mass storage, ACPI S5 from the DSDT, a USB-stick writer, and a QEMU model of the laptop in the test suite; next: I2C HID touchpad, a NIC for the machine (Realtek USB / MT7921), confirmation on the machine itself (NVMe is done in QEMU).

1. ~~VirtIO-blk and VirtIO-net drivers, ATA bus-master DMA, AHCI~~ done; ~~multiple outstanding requests (AHCI NCQ, virtqueue depth) and zero-copy DMA~~ done; ~~read-ahead and asynchronous read-ahead from the MOSFS cache~~ done (phases 23, 42); ~~MSI-X~~ done (phase 35).
2. ~~Copy-on-write, `fork`/`exec`, POSIX signals~~ done; ~~process groups and job control, `alarm`/timers, close-on-exec, `poll`~~ done; ~~`sigaltstack`~~ done; ~~terminal window size (SIGWINCH)~~ done; ~~exec from multi-threaded processes~~ done.
3. ~~MOSFS journal (metadata write-ahead log) and write-back cache with periodic sync~~ done; ~~`fsync`~~ done; next: extents, delayed allocation.
4. ~~Per-CPU run queues with load balancing; SMEP/SMAP; ASLR~~ done; ~~per-CPU scheduler locks, KASLR~~ done; ~~PIE executables~~ done.
5. ~~User-space compositor with shared-memory surfaces; TrueType font rendering~~ done; ~~PAT write-combining~~ done; ~~clipboard~~ done; ~~alpha blending~~ done.
6. ~~xHCI + hub support; UEFI loader producing the same `BootInfo`~~ done; ~~USB mass storage~~ done; next: USB hot-plug, EHCI, Secure Boot signing.
7. ~~Login/user accounts and file permission enforcement~~ done; ~~`useradd`, `userdel`, `groupadd`, `groupdel`~~ done; ~~lock-out after failures, per-file ACLs~~ done.
8. ~~Adapt a Linux driver (e1000e, 82574L) with a minimal compatibility layer~~ done; next: the ich8lan/I219 path, RTL8169.
