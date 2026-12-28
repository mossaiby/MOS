# ARMv7 port plan

Goal: a fourth architecture, 32-bit ARMv7-A, first on QEMU and then on a Sony Xperia TX
(LT29i, codename hayabusa: Qualcomm MSM8260A, two Krait cores, 1 GiB RAM, 720x1280 panel).
This file is the plan; it shrinks as stages land. Stages 1 to 4 are done.

## Facts that shape the design

- Krait has no AArch64, so this is a real 32-bit port: ILP32 kernel and user space.
- Krait and Cortex-A15 implement LPAE. Its long-descriptor page tables are nearly the
  AArch64 stage-1 format (3 levels, 4 KiB pages, 2 MiB blocks, the same attribute bits),
  so `arch/aarch64/vmm.cpp` is the model, not the old short-descriptor format.
- The interrupt controller on MSM8960 is a GICv2 (QGIC), so `gic.cpp` can be reused.
  Timers: the ARM generic timer on QEMU; the Krait KPSS timer (or the generic timer,
  if the bootloader enabled it) on the phone.
- The shared kernel keeps physical and virtual addresses in `uint64_t`. That stays:
  physical addresses are 40-bit under LPAE anyway, and a 32-bit virtual address fits.
  The work is in the places that assume a 64-bit address space, not in the types.
- Tools exist: clang `--target=armv7a-none-eabi`, ld.lld, `qemu-system-arm`
  (in `$(TOOLS)/usr/bin`).

## Address space (2 GiB / 2 GiB)

| Range | Use |
|---|---|
| `0x00000000`–`0x7FFFFFFF` | user (2 GiB) |
| `0x80000000`–`0xBFFFFFFF` | direct map of the first 1 GiB of RAM (the phone has 1 GiB) |
| `0xC0000000`–`0xEFFFFFFF` | kernel heap, MMIO, kernel stacks (smaller windows, less KASLR) |
| `0xF0000000`–`0xFFFFFFFF` | kernel image, vectors |

RAM above what the direct map covers is left out at first (no highmem).

## Stages

1. **Build and boot on QEMU `virt` (cortex-a15).** `mk/arch/armv7.mk`,
   `mk/platform/armv7-virt.mk`, `kernel/arch/armv7`: entry in SVC mode, LPAE tables
   with the MMU on, exception vectors, PL011 console, GIC, generic timer, the device tree.
   Done when the kernel prints its log and runs the kernel self-tests on serial.
   **Done:** `make ARCH=armv7` builds a zImage that QEMU boots to
   `MOS: boot OK` (1 or 2 CPUs: PSCI, GICv2, generic timer, PL011, PL031, PCI ECAM).
   The early self-tests all pass; of the late ones, the 8 that need a disk or user programs
   fail until stage 3. Only RAM in the GiB holding the kernel is used (512 MiB on QEMU).
2. **32-bit clean shared kernel.** Fix the places that assume 64-bit (address windows in
   `mm.h`/`regions.cpp`, `size_t`/`long` formatting, syscall argument widths, structure
   layouts shared with user space, KASLR ranges). x86_64 and aarch64 suites stay green.
   **Done.** `off_t` and `time_t` are 32 bits on ARMv7 (files up to 2 GiB, dates up to 2038);
   no KASLR on ARMv7.
3. **User space.** ELF32 loading, `svc` system calls, signal frames, TLS (`TPIDRURO`),
   libc and libc++ for armv7 (`long` is 32 bits: `stdint.h` and printf need care),
   the system programs, the compositor. Done when the QEMU shell and GUI tests pass.
   **Done:** `python3 tests/run_tests.py --platform armv7-virt` passes (707 tests). TinyCC
   keeps its ARM back end (EABI, VFP, hard float; local-exec TLS fixed in `arm-gen.c`);
   system calls from tcc-built code go through `__mos_syscall6` (tcc cannot bind r7).
   `strtod` rounds with big integers there (`long double` is `double`). ARMv7 has no
   single-step: `db` steps by planting breakpoints, and the kernel steps over a watched
   access with a hardware breakpoint on the next instruction (cp14 debug registers).
4. **SMP and devices on QEMU.** PSCI start-up of the second CPU, virtio-mmio block/net/input,
   ramfb; the armv7-virt suite in `make test-all`.
   **Done:** `make test-all` runs armv7-virt, whose test image also boots on PCIe devices like
   aarch64-virt's (AHCI with a second NVMe disk, EHCI and xHCI with USB audio, e1000 and
   virtio-gpu; then NVMe as the root with e1000e, UHCI and bochs-display).
5. **LT29i, first light.** An Android boot image the user starts with `fastboot boot`
   (runs from RAM, writes nothing to the phone). Kernel log on the screen: the
   bootloader leaves the MDP4 display running, so MOS reads the scan-out address from
   the MDP's DMA_P registers and draws into that buffer (the `splash=0` text console).
   To check first: the boot image format the hayabusa bootloader accepts, the RAM base,
   whether the generic timer is usable.
6. **LT29i, drivers.** Keyboard-less input (the touch screen over I2C, the power and
   volume keys), the eMMC (SDCC), a USB gadget (serial console over USB, later networking).

## Safety on the phone

`fastboot boot` only loads an image into RAM. MOS never writes to the eMMC until a
driver for it exists, has been tested on QEMU and the user asks for it; the user runs
every fastboot command.
