# ARMv7 port plan

Goal: a fourth architecture, 32-bit ARMv7-A, first on QEMU and then on a Sony Xperia TX
(LT29i, codename hayabusa: Qualcomm MSM8260A, two Krait cores, 1 GiB RAM, 720x1280 panel).
This file is the plan; it shrinks as stages land. Stages 1 to 4 are done.

## Facts that shape the design

- Krait has no AArch64, so this is a real 32-bit port: ILP32 kernel and user space.
- Cortex-A15 implements LPAE. Its long-descriptor page tables are nearly the
  AArch64 stage-1 format (3 levels, 4 KiB pages, 2 MiB blocks, the same attribute bits),
  so `arch/aarch64/vmm.cpp` is the model. Whether the LT29i's Krait (MIDR `0x511f04d4`)
  has LPAE is not known: Linux kernel threads say only the Krait 450 does. If its
  `ID_MMFR0` says no, the phone needs the short-descriptor format (stage 5 checks first).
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
5. **LT29i, first light.** An image the user starts with `fastboot boot` (runs from RAM,
   writes nothing to the phone). Kernel log on the screen: if the bootloader leaves the
   MDP4 display running, MOS reads the scan-out address from the MDP and draws into
   that buffer (the `splash=0` text console). Facts read from the phone (LineageOS 15.1,
   Linux 3.4) and from that kernel's source:
   - Boot image: the Kernel partition holds a Sony "mkelf" ELF32, not an Android boot
     image: the zImage loaded at `0x80208000` (also the entry), a gzip ramdisk at
     `0x81900000`, the RPM firmware at `0x00020000` (segment flags `0x01000000`) and the
     command line as a note. Whether `fastboot boot` takes that ELF is the first test.
   - Machine: a board file kernel ("BLUE CDB"), no device tree: the bootloader passes
     ATAGs (`r2`). RAM: `0x80200000`-`0x88dfffff`, `0x90000000`-`0x9fdfffff`,
     `0xa0000000`-`0xa3ffffff`, `0xa4100000`-`0xbe8fffff`, `0xbff00000`-`0xbfffffff`.
   - CPU: Krait, 2 cores (VFPv4, NEON, IDIV). The second core starts through the SCM
     and the KPSS power registers, so first light runs on one CPU.
   - No ARM generic timer. The KPSS timer at `0x0200a000`: GP timer at `+0x00`
     (32768 Hz, PPI 18), debug timer at `+0x10` (27 MHz / 4 = 6.75 MHz, PPI 17);
     per timer `MATCH` `+0`, `COUNT` `+4`, `ENABLE` `+8`, `CLEAR` `+0xc`;
     `DGT_CLK_CTL` at `+0x34`. The per-CPU window is `0x0208a000`.
   - GICv2 (QGIC): distributor `0x02000000`, CPU interface `0x02002000`.
   - Display: 720x1280 MIPI DSI video-mode panel, 32 bpp, MDP4 at `0x05100000`.
     DMA_P: config `+0x90000`, size `+0x90004`, buffer `+0x90008`, stride `+0x9000c`.
     RGB pipe 1 at `+0x40000` (source address `+0x10`, stride `+0x40`, format `+0x50`),
     overlay 0 at `+0x10000`, the DSI video timing generator enable at `+0xe0000`.
   - No serial console is reachable; the screen is the only output.

   The first image is a probe, not MOS: it reads `ID_MMFR0` (LPAE), `ID_PFR1`, the ATAGs
   and the MDP registers above, shows them on the screen (MMU and caches off) and stops.
   The user holds the power key to restart into Android.
6. **LT29i, drivers.** Keyboard-less input (the touch screen over I2C, the power and
   volume keys), the eMMC (SDCC), a USB gadget (serial console over USB, later networking).

## Safety on the phone

`fastboot boot` only loads an image into RAM. MOS never writes to the eMMC until a
driver for it exists, has been tested on QEMU and the user asks for it; the user runs
every fastboot command.
