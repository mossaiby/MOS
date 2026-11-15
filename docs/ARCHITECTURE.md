# MOS Architecture

MOS is a small, independently developed 64-bit operating system for x86-64.
It boots with its own BIOS bootloader, runs a modular monolithic C++ kernel in
ring 0, and runs applications in ring 3, each in its own address space.

This document is the root design document. Subsystem documents:

| Document | Contents |
|---|---|
| [BOOT.md](BOOT.md) | Boot sector, stage 2, disk layout, MOS boot protocol |
| [KERNEL.md](KERNEL.md) | Kernel structure, HAL, interrupts, memory, scheduling, syscalls |
| [STORAGE.md](STORAGE.md) | Block layer, ATA driver, MOSFS on-disk format |
| [GUI.md](GUI.md) | Framebuffer, compositor, window manager, input |
| [NETWORK.md](NETWORK.md) | NIC drivers, TCP/IP stack, socket ABI |
| [SDK.md](SDK.md) | libc, libc++, toolchain wrappers, app build workflow |
| [DRIVERS.md](DRIVERS.md) | Driver model, hardware abstraction, Linux driver reuse strategy |
| [TESTING.md](TESTING.md) | Unit, integration and QEMU tests; [test report](TEST_REPORT.md) |
| [ROADMAP.md](ROADMAP.md) | Phases and current status |
| [DEVLOG.md](DEVLOG.md) | Chronological development log |

## 1. Host environment (inspected 2026-11-15)

| Item | Value |
|---|---|
| Host | Windows 11 Pro 10.0.26300 |
| WSL | Ubuntu 26.04 LTS, WSL2, kernel 6.18 |
| Compilers | GCC 16.0.1, Clang 22.1.2 |
| Binutils | GNU ld 2.46 (no lld installed) |
| Assembler | NASM 3.01 |
| Emulator | QEMU 10.2.1 (`qemu-system-x86_64`) |
| Debugger | GDB |
| Build tools | GNU make, CMake, Ninja, Python 3 |

## 2. Key decisions

| Decision | Choice | Rationale |
|---|---|---|
| Toolchain | Host GCC/G++ in freestanding mode (`-ffreestanding -nostdlib -mno-red-zone`), GNU ld with own linker scripts | Already installed, reproducible, x86_64-elf code generation is identical to a dedicated cross compiler for a freestanding target. A dedicated `x86_64-mos` GCC target is a later option (SDK.md). |
| Assembler | NASM for boot code and kernel stubs | Clear Intel syntax, flat binary output for the boot sector. |
| Kernel language | C++20 without exceptions/RTTI | Namespaces, RAII, templates; no runtime dependencies. |
| Boot | Own MBR + stage 2, BIOS INT 13h extended reads | Required to be independent; simplest well-understood path. |
| Boot protocol | `mos::BootInfo` struct at physical 0x5000 (BOOT.md) | Small, versioned, fixed address. |
| Kernel location | Physical 1 MiB, virtual `0xFFFFFFFF80100000` (`-mcmodel=kernel`) | Standard higher-half layout; user space owns the low half. |
| Physical memory access | Direct map of all RAM at `0xFFFF800000000000` | Simplifies page-table manipulation and DMA buffers. |
| Executable format | ELF64 (static, `ET_EXEC`, later `ET_DYN`) | Works with existing compilers and linkers. |
| File system | MOSFS, own format; host tool `mosfs` | Required native FS; simple inode/bitmap design. |
| Graphics | VBE linear framebuffer set by stage 2, 32 bpp | Only path that works from BIOS without GPU drivers. |
| Windowing | User-space compositor and window manager (`/bin/compositor`) on generic kernel IPC: message ports, shared-memory surfaces, framebuffer and input hand-over; TrueType text in libmosgui | First shipped as a kernel thread behind a narrow surface + event-queue interface, which let Phase 8 move it to user space without changing applications. A compositor crash no longer affects the kernel. |
| Network | e1000 driver, own TCP/IP stack in kernel, socket syscalls | QEMU's default NIC; well documented. |
| Tests | QEMU with `isa-debug-exit`, serial log parsing, host-side unit tests | Fully automatic pass/fail. |

## 3. Layering

```
 user space (ring 3)   apps, shell, GUI apps, compositor (window system)
                       libmos (libc + libc++), crt0
 ------------------  syscall (SYSCALL/SYSRET, int 0x80 fallback)
 kernel (ring 0)       syscall dispatcher
                       proc / sched / ipc (ports, shm, display hand-over)   fs (VFS, MOSFS)   net (sockets, TCP/IP)
                       mm (pmm, vmm, heap)
                       drivers (serial, pit, ps2, ata, pci, e1000, fb)  -- device model
                       arch/x86_64 (gdt, idt, apic, smp, context switch, paging hw)
 ------------------
 boot (stage1, stage2) -> BootInfo
```

Rules:
- Only `kernel/arch/x86_64` and `kernel/drivers` touch hardware directly.
- Architecture-independent code includes `arch/` headers only through the
  small HAL interface in `kernel/arch/x86_64/cpu.h` (port I/O, interrupt
  enable/disable, halt, MSRs).
- Shared kernel/user ABI definitions live in `include/mos/` and are copied
  into the SDK.

## 4. Hardware abstraction

- `arch::` namespace: CPU, descriptor tables, interrupt controllers, timers,
  paging hardware, context switch, SMP bring-up.
- `dev::` namespace: device model. Drivers register a `dev::Device` with a
  class (char, block, net, display, input) and an ops table. PCI devices are
  matched by vendor/device/class.
- Block devices expose `read(lba, count, buf)` / `write(...)`; network
  devices expose `send(frame)` and push received frames to the stack;
  display devices expose a framebuffer descriptor; input devices push events.
- Linux driver reuse (Phase 8): a thin `linuxcompat` shim may provide
  `readl/writel`, `dma_alloc_coherent`, spinlocks and `kmalloc` mapped onto
  MOS primitives. Drivers are translated, not copied wholesale, and keep their
  license headers (GPL-2.0 code stays in a clearly separated directory).

## 5. Naming conventions

- C++ namespaces per subsystem: `arch`, `mm`, `sched`, `proc`, `fs`, `net`,
  `gui`, `dev`, `kern` (core).
- Files `snake_case.cpp/.h`, types `PascalCase`, functions `snake_case`.
- Shared ABI structs are plain C structs usable from both C and C++.
