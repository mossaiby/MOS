# Platforms

MOS builds for several platforms from one tree. A platform is `<arch>-<machine>`:

| Platform | Architecture | Machine | Status |
|---|---|---|---|
| `x86_64-pc` | x86-64 | PCs (BIOS or UEFI), QEMU `pc`/`q35` | real hardware and QEMU |
| `aarch64-virt` | AArch64 (ARMv8-A) | QEMU `virt` | QEMU |
| `aarch64-rpi3` | AArch64 (ARMv8-A) | Raspberry Pi 3 Model B (BCM2837), QEMU `raspi3b` | QEMU; real board untested |
| `armv7-virt` | ARMv7-A, 32-bit (LPAE) | QEMU `virt` (Cortex-A15) | in progress: the kernel boots and runs its self-tests; no user space yet (see [ARMV7.md](ARMV7.md)) |

No platform is the main one. They share every line of architecture-independent code: the
scheduler, memory manager, file systems, network stack, GUI, libc, C++ runtime and all programs.
`make platforms` lists them.

## Building and running (WSL or Linux)

The commands are the same on every platform; `ARCH` picks the architecture (default `x86_64`) and
`MACHINE` the board (default: the first one the architecture lists).

```
bash scripts/toolchain.sh                    # once: checks the x86 tools, unpacks the AArch64 ones
make                                         # x86_64-pc
make ARCH=aarch64                            # aarch64-virt
make ARCH=aarch64 MACHINE=rpi3               # aarch64-rpi3
make ARCH=aarch64 run                        # QEMU window + serial console on the terminal
make ARCH=aarch64 MACHINE=rpi3 run-headless  # serial console only
make ARCH=aarch64 test                       # the test suite for one platform
make test-all                                # every platform
```

| Target | Result |
|---|---|
| `all`, `image` | bootable image `build/<arch>-<build>/<machine>/mos.img` |
| `test-image` | the same image booting into the self-tests (`mos-test.img`) |
| `kernel`, `rootfs`, `libc`, `sdk` | the parts (`sdk` fills `sdk/lib/<arch>`) |
| `run`, `run-headless`, `debug` | QEMU with a window, without one, or halted for gdb on :1234 |
| `test`, `test-all` | `tests/run_tests.py --platform <platform>` or `--platform all` |
| `platforms`, `clean` | list the platforms; remove `build/` |

A platform may add its own targets: `x86_64-pc` has `run-virtio` and `run-ahci`; `x86_64-pc` and
`aarch64-virt` both have `run-uefi` (OVMF or AAVMF firmware booting the image's ESP).

Under WSLg, if the QEMU window has a taskbar icon but never appears (its title then often starts
with `[WARN:COPY MODE]`), the WSLg display link is stuck: run `wsl --shutdown` from Windows and start it again.

## Source and build layout

| Path | Contents |
|---|---|
| `kernel/arch/<arch>/` | CPU, MMU, interrupts, timers, console UART, platform devices, linker script |
| `kernel/arch/arm/` | code shared by `aarch64` and `armv7`: GIC, device tree, PL011, PL031, ramfb, PCI host, platform devices |
| `boot/<arch>/` | boot code and firmware files (`x86_64/bios`, `aarch64/rpi3`) |
| `boot/uefi/<arch>/` | the UEFI loader of each architecture (`BOOTX64.EFI`, `BOOTAA64.EFI`); `efi.h` and `efilib.h` are shared |
| `libc/arch/<arch>/` | `crt0`, `setjmp`, the user linker script `mos.ld` |
| `mk/arch/<arch>.mk` | toolchain, flags and arch-specific build rules |
| `mk/platform/<arch>-<machine>.mk` | the image layout and the QEMU machine for one platform |
| `build/<arch>-<build>/` | per-architecture output: kernel, programs, `rootfs.img`, examples |
| `build/<arch>-<build>/<machine>/` | per-machine output: `mos.img`, `mos-test.img`, test logs |
| `build/host/` | host tools (`mosfs`, `fsxtool`) and host tests |
| `sdk/lib/<arch>/` | SDK libraries and `toolchain.conf`; `sdk/include` is shared |

Adding a platform takes a `mk/platform/<arch>-<machine>.mk` (and, for a new architecture, a
`mk/arch/<arch>.mk`, `kernel/arch/<arch>`, `libc/arch/<arch>`), plus an entry in the `Platform`
table of `tests/run_tests.py`.

## Feature matrix

| Feature | `x86_64-pc` | `aarch64-virt` | `aarch64-rpi3` |
|---|---|---|---|
| Boot | BIOS (stage1/2) and UEFI, one hybrid image | UEFI (`BOOTAA64.EFI` on the ESP), or the Linux `Image` loaded by QEMU or a bootloader | Pi firmware (`kernel8.img`) |
| Test mode | image flag (`mkimage --flags 1`) | kernel command line `test` (`BOOT.CFG` under UEFI) | `CMDLINE.TXT` (`test`) |
| Boot log instead of splash | `splash=0` in `BOOT.CFG` (UEFI), `mkimage --flags 2` (BIOS) | kernel command line `splash=0` | `CMDLINE.TXT` (`splash=0`) |
| SMP | ACPI MADT, INIT-SIPI | PSCI | spin table |
| Interrupts | Local APIC, I/O APIC, MSI, MSI-X | GICv2, GICv2m MSI and MSI-X | BCM2836 per-core + BCM2835 |
| Timer, clock | APIC timer, CMOS RTC | generic timer, PL031 RTC | generic timer |
| Console | 16550 UART, VGA/framebuffer | PL011 | mini UART |
| Screen | VBE / GOP framebuffer | `ramfb` | VideoCore framebuffer (mailbox) |
| PCI | PCI/PCIe (configuration ports), BIOS-assigned BARs, INTx, MSI and MSI-X | PCIe (ECAM root bus), BARs assigned by MOS, INTx (`interrupt-map`), MSI and MSI-X | none on the board |
| Keyboard, mouse | PS/2, USB HID (UHCI, xHCI), virtio-input | USB HID (UHCI, xHCI), virtio-input | USB HID (DWC2) |
| Storage | IDE, AHCI, NVMe, virtio-blk, USB mass storage, RAM disk | AHCI, NVMe, PCI IDE (native mode), virtio-blk, USB mass storage, RAM disk | SD card (SDHCI), USB mass storage |
| Network | e1000, e1000e, virtio-net, USB CDC Ethernet; loopback | e1000, e1000e, virtio-net, USB CDC Ethernet; loopback | USB CDC Ethernet; loopback |
| Audio output | USB Audio Class 1 on xHCI (`/dev/dsp`, `play`) | USB Audio Class 1 on xHCI (`/dev/dsp`, `play`) | none (DWC2 has no isochronous transfers yet) |
| Power off, reboot | ACPI S5, reset | PSCI | PM watchdog |
| Power button | ACPI fixed event | GPIO key (PL061) | none (no button on the board) |
| Kernel hardening | NX, SMEP, SMAP, KASLR | XN/PXN, PAN, KASLR | XN/PXN, PAN, KASLR |
| C, C++ programs, SDK | yes | yes | yes |

The tests check the same user-visible behaviour on every platform: kernel and user self-tests,
the GUI, the shell session (files, pipes, `uname -m`, `/proc/cpuinfo`, C++ exceptions, persistence
across a reboot), reboot and power-off, the power button where there is one, crash recovery of
the journaled root, and networking where there is a network device. Some tests are naturally tied
to one machine (BIOS vs UEFI boot, the Pi's SD card and USB hub).

## Raspberry Pi 3: making the SD card

1. Download `bootcode.bin`, `start.elf` and `fixup.dat` from
   https://github.com/raspberrypi/firmware/tree/master/boot into `firmware/rpi3/` (not in the repository).
2. `make ARCH=aarch64 MACHINE=rpi3` writes `build/aarch64-debug/rpi3/mos.img` (256 MiB). Partition 1 is FAT16 with the
   firmware, `KERNEL8.IMG` and `CONFIG.TXT` (`arm_64bit=1`, `enable_uart=1`). Partition 2 is the MOSFS root.
3. Write the image to a micro-SD card with any raw image writer (Raspberry Pi Imager "Use custom",
   balenaEtcher, `dd`). This erases the card.
4. Serial console: a 3.3 V USB-serial adapter on GPIO 14 (TX) / 15 (RX), 115200 8N1. The screen shows the
   console and then the login and desktop; a USB keyboard and mouse work through the board's hub.

The image carries no `.dtb` file, so the firmware passes no device tree and the kernel uses its
built-in one. The firmware passes `cmdline.txt` (if present) as the kernel command line; the test card carries one with `test`. The screen mode follows the monitor (EDID).

## AArch64 toolchain

- `clang --target=aarch64-none-elf` for the kernel and user space, with `ld.lld` to link (unpacked
  without root from the Ubuntu packages `lld-22` and `qemu-system-arm` by `scripts/toolchain.sh`).
- Kernel flags: `-mgeneral-regs-only -mno-outline-atomics -fno-pic -mcmodel=small`; the kernel never touches
  the FP/SIMD registers, so only user threads carry FP state.
- User flags: `-mno-outline-atomics`; `long double` is avoided (on AArch64 it is IEEE quad and would need
  compiler-rt's soft-float helpers, which are not installed).

## AArch64 boot

1. The image starts with the Linux arm64 `Image` header, so QEMU `virt` (`-kernel`) and the Pi firmware
   (`kernel8.img`, `arm_64bit=1`) load it and pass the DTB address in `x0`.
2. `boot.S` runs at the load address with the MMU off. It drops from EL2 to EL1 if needed, parks the
   secondary cores and clears BSS. It builds boot page tables that identity-map the load area and map
   the kernel at `KERNEL_VMA` (`0xFFFFFFFF80000000`) to the load address. Then it turns the MMU on
   and jumps to the high half.
   Under UEFI, `BOOTAA64.EFI` (`boot/uefi/aarch64/loader.c`) does what QEMU or the Pi firmware does:
   it reads `\MOS\KERNEL.BIN` and `\EFI\MOS\BOOT.CFG` (`bootargs=`) from the ESP, places the
   `Image` at a 2 MiB-aligned free address, copies the firmware's device tree next to it with
   `/chosen` `bootargs` and `linux,uefi-system-table` added, exits boot services, cleans both to the
   point of coherency, turns the MMU and caches off and jumps to the image with `x0` = DTB. AAVMF
   publishes the device tree only without ACPI, so QEMU runs `-M virt,acpi=off`.
3. `aarch64_main` parses the DTB. That gives the memory, the `/chosen` initrd and command line, the
   PL011, the GIC or the BCM controllers, and the PSCI method. It fills the same `mos_bootinfo` the x86
   loaders fill, and continues in the shared `kmain`-equivalent sequence.

## AArch64 memory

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

## AArch64 exceptions, system calls, threads

- One vector table (`VBAR_EL1`). Each exception saves an `InterruptFrame` (x0–x30, sp_el0, elr, spsr,
  esr, far, orig_x0) on the thread's kernel stack, the same role as the x86 frame.
- Generic code reaches frame fields only through accessors (`frame_pc`, `frame_sp`, `frame_ret`, ...),
  so `signal.cpp`, `process.cpp` and `syscall.cpp` are shared.
- System calls: `svc #0`, number in `x8`, arguments `x0`–`x5`, result in `x0`. A restart rewinds `elr` by 4
  and restores `x0` from `orig_x0`.
- TLS: `TPIDR_EL0`. FP/SIMD state (`q0`–`q31`, FPCR, FPSR) is saved and restored eagerly on each switch.
- Per-CPU data: `TPIDR_EL1` points to the `Cpu` structure.
- IPIs: GIC SGIs on `virt`, BCM2836 mailboxes on the Pi. TLB shootdown uses broadcast `tlbi vmalle1is`.

## AArch64 user space

- `libc/arch/aarch64`: `crt0.S`, `setjmp.S`, the signal restorer and the `svc` stubs in `mos/usys.h`.
  `math.c` has portable C versions where x86 uses x87 instructions.
- The ELF loader accepts `EM_AARCH64` on the ARM build.

## PCI on every platform

`drivers/pci.cpp` (enumeration, capabilities, shared INTx lines, MSI and MSI-X programming) and every PCI
driver are generic. Each architecture supplies the host bridge (`drivers/pci_host.h`), in
`arch/<arch>/pci_host.cpp`:

| | `x86_64` | `aarch64` |
|---|---|---|
| Configuration space | ports `0xCF8`/`0xCFC` | ECAM window from the device tree (`pci-host-ecam-generic`) |
| BARs | assigned by the firmware | sized and assigned by MOS from the `ranges` windows (I/O, 32- and 64-bit memory) |
| Port I/O (`inb`/`outb`) | CPU I/O instructions | the bridge's I/O window, memory-mapped |
| INTx | `irq_line` routed through the I/O APIC | the `interrupt-map` (swizzled by slot) to a GIC SPI |
| MSI, MSI-X | Local APIC address `0xFEE00000`, vector in the data | GICv2m frame `MSI_SETSPI_NS`, SPI number in the data (edge-triggered) |

Driver register access goes through `arch::mmio_read32`/`mmio_write32`, which order device
accesses against DMA memory (`dmb osh*` on ARM, compiler barriers on x86) as Linux's
`readl`/`writel` do.

## Raspberry Pi drivers

- **Interrupts:** the BCM2836 per-core controller (timers, mailboxes for IPIs) and the BCM2835 controller
  for the GPU peripherals are mapped onto the GIC-style numbers the generic code uses (SGI 0–15 are the
  mailbox bits, PPIs for the core timers, 32+ for the peripherals).
- **SDHCI** (`sdhci.cpp`): the Arasan controller at `0x3F300000` on GPIO 48–53. Polled PIO,
  CMD17/18/24/25 with auto CMD12, SDSC and SDHC/SDXC, 4-bit bus, clock from the mailbox.
- **DWC2 USB** (`dwc2.cpp`): host mode, buffer DMA on channel 0, polled. Control, bulk and interrupt
  transfers feed the shared USB core (hubs, HID, mass storage, CDC Ethernet adapters). Full- and low-speed devices behind
  the Pi's high-speed hub (LAN9514) use split transactions.

## Limitations

- QEMU's DWC2 has one full-speed root port, so split transactions are not tested; they run only on a
  real board. The real Pi 3 is untested.
- No driver for the board's own Ethernet (the SMSC LAN9514 speaks a vendor protocol, not CDC), Wi-Fi,
  Bluetooth, audio or GPU acceleration. A USB Ethernet adapter of the CDC Ethernet (ECM) class works.
  USB audio devices are found but cannot play: the DWC2 driver has no isochronous transfers.
- PCIe on `aarch64-virt` scans the root bus only: devices behind PCIe bridges or switches are not
  numbered (QEMU `virt` puts every `-device` on the root bus).
- QEMU `raspi3b` has no NIC of its own (the real board's Ethernet sits behind USB); the tests give it a
  QEMU `usb-net` adapter behind the hub, a CDC Ethernet device, which carries all the network tests.
- AArch64 UEFI boot needs the firmware's device tree: ACPI-only firmware (ARM servers), GICv3,
  big-endian and 16/64 KiB pages are not supported.
