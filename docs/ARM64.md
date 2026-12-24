# MOS on ARM64 (AArch64)

This is the plan and the status of the AArch64 port. The x86-64 build stays the main target.
The port is meant to share every line of architecture-independent code with it.

## Targets

| Target | CPU | Interrupts | Timer | Console | Storage | Status |
|---|---|---|---|---|---|---|
| QEMU `virt` | Cortex-A53/A72, up to 8 cores (PSCI) | GICv2 | ARM generic timer | PL011 | RAM disk (initrd) | first target |
| Raspberry Pi 3 Model B (BCM2837) | 4x Cortex-A53 (spin table) | BCM2836 per-core + BCM2835 controller | ARM generic timer | PL011 (GPIO 14/15) | RAM disk (initramfs) | second target |

The same `kernel8.img` boots on both. The platform is chosen from the device tree (DTB) that the firmware
or QEMU passes in `x0`.

## Toolchain

- `clang --target=aarch64-none-elf` for the kernel and user space, with `ld.lld` to link (unpacked
  without root from the Ubuntu packages `lld-22` and `qemu-system-arm`, see `scripts/arm64-tools.sh`).
- Kernel flags: `-mgeneral-regs-only -mno-outline-atomics -fno-pic -mcmodel=small`; the kernel never touches
  the FP/SIMD registers, so only user threads carry FP state.
- User flags: `-mno-outline-atomics`; `long double` is avoided (on AArch64 it is IEEE quad and would need
  compiler-rt's soft-float helpers, which are not installed).

## Boot

1. The image starts with the Linux arm64 `Image` header, so QEMU `virt` (`-kernel`) and the Pi firmware
   (`kernel8.img`, `arm_64bit=1`) load it and pass the DTB address in `x0`.
2. `boot.S` runs at the load address with the MMU off. It drops from EL2 to EL1 if needed, parks the
   secondary cores and clears BSS. It builds boot page tables that identity-map the load area and map
   the kernel at `KERNEL_VMA` (`0xFFFFFFFF80000000`) to the load address. Then it turns the MMU on
   and jumps to the high half.
3. `aarch64_main` parses the DTB. That gives the memory, the `/chosen` initrd and command line, the
   PL011, the GIC or the BCM controllers, and the PSCI method. It fills the same `mos_bootinfo` the x86
   loaders fill, and continues in the shared `kmain`-equivalent sequence.

## Memory

- 4 KiB granule, 48-bit VA, 4 levels: the same shape as x86-64 4-level paging, so the VA layout of
  `mm.h` is unchanged.
- `TTBR1_EL1` holds the kernel half: the direct map at `0xFFFF800000000000`, heap, stacks, MMIO, image.
  `TTBR0_EL1` holds the user half of the current process (`AddressSpace::pml4_phys`).
- The generic `PTE_*` flags stay the kernel's logical flags. `arch/aarch64/vmm.cpp` translates them to
  descriptors (AP, UXN/PXN, AttrIndx, AF, nG) and back.
- Software bits keep COW and SHARED. A53 has no hardware dirty bit (ARMv8.1 DBM), so dirty tracking
  for `msync` is emulated: a cleaned writable page is mapped read-only with a software "writable" bit,
  and the first write fault marks it dirty again.
- MAIR: 0 = normal write-back, 1 = device nGnRE, 2 = normal non-cacheable (framebuffer).

## Exceptions, system calls, threads

- One vector table (`VBAR_EL1`). Each exception saves an `InterruptFrame` (x0–x30, sp_el0, elr, spsr,
  esr, far, orig_x0) on the thread's kernel stack, the same role as the x86 frame.
- Generic code reaches frame fields only through accessors (`frame_pc`, `frame_sp`, `frame_ret`, ...),
  so `signal.cpp`, `process.cpp` and `syscall.cpp` are shared.
- System calls: `svc #0`, number in `x8`, arguments `x0`–`x5`, result in `x0`. A restart rewinds `elr` by 4
  and restores `x0` from `orig_x0`.
- TLS: `TPIDR_EL0`. FP/SIMD state (`q0`–`q31`, FPCR, FPSR) is saved and restored eagerly on each switch.
- Per-CPU data: `TPIDR_EL1` points to the `Cpu` structure.
- IPIs: GIC SGIs on `virt`, BCM2836 mailboxes on the Pi. TLB shootdown uses broadcast `tlbi vmalle1is`.

## User space

- `libc/arch/aarch64`: `crt0.S`, `setjmp.S`, the signal restorer and the `svc` stubs in `mos/usys.h`.
  `math.c` has portable C versions where x86 uses x87 instructions.
- The ELF loader accepts `EM_AARCH64` on the ARM build.

## Not yet

- Raspberry Pi USB: the DWC2 controller drives the keyboard, mouse and the LAN9514 Ethernet. Without it,
  the Pi runs with the serial console and the screen only.
- SD card driver (SDHCI/EMMC). The Pi boots its root file system as an initramfs instead.
- PCIe on `virt` (ECAM, BAR assignment, GICv2m MSI). It would bring the existing NVMe, virtio-pci,
  xHCI and e1000e drivers to ARM.
- ACPI (ARM servers), GICv3, big-endian, 16/64 KiB pages.
