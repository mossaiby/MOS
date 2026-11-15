# MOS Kernel

A modular monolithic kernel in C++20 (no exceptions/RTTI), running at
`0xFFFFFFFF80100000`. Source: `kernel/`.

## Initialisation order

`kmain` (core/main.cpp): copy boot info → global constructors → PMM → VMM →
heap → IDT → per-CPU GDT/TSS/GS → framebuffer console → ACPI → PIC off →
LAPIC → IOAPIC → APIC timer → `sti` → (test mode: "early" kernel tests) →
`kernel_main_late` (core/init.cpp): scheduler → processes → syscalls →
console TTY → SMP bring-up → `kinit` thread: RTC → ATA → mount MOSFS root →
devfs → PCI → PS/2 → USB → GUI → network → `/bin/init` (or the "late" tests).

## Virtual memory layout

| Range | Use |
|---|---|
| `0x0000000000400000` | user program image (ELF `ET_EXEC`, `ET_DYN` loaded at 4 MiB) |
| `0x0000100000000000` | user `mmap` area (and window surfaces) |
| `0x0000600000000000` | user thread stacks |
| `0x00007FFFFFFFE000` (top) | main user stack, grows down on demand (8 MiB max) |
| `0xFFFF800000000000` | direct map of all physical memory (2 MiB pages; 3–4 GiB uncached) |
| `0xFFFFC00000000000` | kernel heap |
| `0xFFFFD00000000000` | MMIO mappings above the direct map |
| `0xFFFFDA0000000000` | window surfaces (kernel view) |
| `0xFFFFE00000000000` | kernel stacks (guard page below each) |
| `0xFFFFFFFF80000000` | kernel image (first GiB, 2 MiB pages) |

PML4 entries 256–511 are created once at boot and shared by every address
space, so kernel mappings never need to be synchronised between processes.

## Memory management (`kernel/mm`)

- **PMM**: one bit per 4 KiB frame, next-fit search, contiguous allocations
  for DMA, double-free detection.
- **VMM**: 4-level paging; map/unmap/translate; user ranges; address-space
  creation, destruction (frees all user frames and page tables) and eager clone.
  NX and write-protect (CR0.WP) enabled. Copy-on-write is planned.
- **Heap**: boundary-tag allocator with explicit free list and coalescing in a
  dedicated VA region growing page by page; aligned allocations; magic
  numbers detect invalid frees, double frees and overflows; `heap_check()`
  walks the whole heap; debug builds poison freed memory. `new`/`delete` map to it.

## Interrupts (`kernel/arch/x86_64`)

256 assembly stubs build an `InterruptFrame`; `interrupt_dispatch` routes
exceptions (user faults kill the process with status 128+vector; kernel
faults print registers and a frame-pointer backtrace and panic), IRQs
(EOI sent before the handler so handlers may switch threads) and IPIs.
Vectors: ISA IRQ n → 0x20+n through the IOAPIC (honouring ACPI overrides),
PCI 0x30+, `int 0x80` syscall gate, LAPIC timer 0xF0, TLB-shootdown IPI 0xF3.
Double fault and NMI run on IST stacks.

## SMP

ACPI MADT lists the CPUs; APs start with INIT-SIPI-SIPI through a real-mode
trampoline at 0x8000 that switches to long mode with a temporary identity
map, then loads the shared kernel page tables. Each CPU has its own GDT,
TSS, IST stacks, GS-based `arch::Cpu`, LAPIC timer (1 kHz) and idle thread.
TLB shootdown flushes all CPUs (toggle CR4.PGE) when kernel mappings are removed.

## Scheduling (`kernel/sched`)

Single global run queue with four strict priority levels (round robin, 10 ms
slices within a level), shared by all CPUs. The scheduler lock is held
across `switch_context` and released by the next thread, so a thread can
never run on two CPUs. Sleeping (sorted timer list), wait queues with
timeouts, kernel mutex / semaphore / condition variable (with timed wait),
futexes for user space, a reaper thread that frees dead threads' stacks.
FPU/SSE state is saved with `fxsave` for user threads; the kernel itself is
compiled without SSE. Per-CPU run queues are a possible optimisation.

## Processes and system calls (`kernel/proc`, `kernel/syscall`)

A process owns an address space, threads, 64 file descriptors and a working
directory. `spawn` (no fork) loads an ELF64 image from MOSFS, builds
`argc/argv/envp/auxv` on the user stack (auxv carries the program headers for
TLS), and inherits or redirects stdin/stdout/stderr. Exit closes descriptors,
destroys windows and the address space, re-parents children and wakes
`waitpid`. `kill` marks the process; threads exit at the next syscall return
or timer tick in user mode.

System call ABI (stable, see `include/mos/syscall.h`): `syscall` with RAX =
number, arguments in RDI, RSI, RDX, R10, R8, R9; result in RAX, negative
`MOS_E*` on error. The entry stub builds the same frame as interrupts and
returns with `iretq`, so system calls can block and switch threads.
All user pointers are validated page by page (present, user, writable)
before use; strings are copied with explicit limits.

## Devices and drivers

| Driver | File | Notes |
|---|---|---|
| 16550 UART | drivers/serial.cpp | kernel log, console input (IRQ 4) |
| Console / PTY | drivers/console.cpp | TTY line discipline (cooked/raw, echo, ^C to foreground pid) |
| CMOS RTC | drivers/rtc.cpp | wall-clock time |
| ATA PIO | drivers/ata.cpp | LBA28/48, polling, flush cache |
| Block layer | drivers/block.cpp | MBR partitions as block devices |
| PS/2 | drivers/ps2.cpp | scan set 1 keyboard, IntelliMouse wheel |
| USB UHCI | drivers/usb_uhci.cpp | root-hub ports, HID boot keyboard/mouse, QEMU tablet |
| PCI | drivers/pci.cpp | config mechanism #1, BARs, bus mastering |
| e1000 | drivers/e1000.cpp | 82540EM legacy descriptors, IRQ + polling fallback |
| Framebuffer | gui/fbcon.cpp, gui/gui.cpp | VBE linear framebuffer from the boot protocol |

Drivers report to device-independent layers (`dev::block`, `input`, `net::NetIf`).
See [DRIVERS.md](DRIVERS.md) for the driver model and the Linux-driver reuse strategy.
