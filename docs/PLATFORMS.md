# Platforms

MOS builds for several platforms from one tree. A platform is `<arch>-<machine>`:

| Platform | Architecture | Machine | Status |
|---|---|---|---|
| `x86_64-pc` | x86-64 | PCs (BIOS or UEFI), QEMU `pc`/`q35` | real hardware and QEMU |
| `aarch64-virt` | AArch64 (ARMv8-A) | QEMU `virt` | QEMU |
| `aarch64-rpi3` | AArch64 (ARMv8-A) | Raspberry Pi 3 Model B (BCM2837), QEMU `raspi3b` | QEMU; real board untested |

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

A platform may add its own targets; `x86_64-pc` has `run-virtio`, `run-ahci` and `run-uefi`.

Under WSLg, if the QEMU window has a taskbar icon but never appears (its title then often starts
with `[WARN:COPY MODE]`), the WSLg display link is stuck: run `wsl --shutdown` from Windows and start it again.

## Source and build layout

| Path | Contents |
|---|---|
| `kernel/arch/<arch>/` | CPU, MMU, interrupts, timers, console UART, platform devices, linker script |
| `boot/<arch>/` | boot code and firmware files (`x86_64/bios`, `uefi/x86_64`, `aarch64/rpi3`) |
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
| Boot | BIOS (stage1/2) and UEFI, one hybrid image | Linux `Image` loaded by QEMU or a bootloader | Pi firmware (`kernel8.img`) |
| Test mode | image flag (`mkimage --flags 1`) | kernel command line `test` | `CMDLINE.TXT` (`test`) |
| SMP | ACPI MADT, INIT-SIPI | PSCI | spin table |
| Interrupts | Local APIC, I/O APIC, MSI | GICv2 | BCM2836 per-core + BCM2835 |
| Timer, clock | APIC timer, CMOS RTC | generic timer, PL031 RTC | generic timer |
| Console | 16550 UART, VGA/framebuffer | PL011 | mini UART |
| Screen | VBE / GOP framebuffer | `ramfb` | VideoCore framebuffer (mailbox) |
| Keyboard, mouse | PS/2, USB HID (UHCI, xHCI), virtio-input | virtio-input | USB HID (DWC2) |
| Storage | IDE, AHCI, NVMe, virtio-blk, USB mass storage, RAM disk | virtio-blk, RAM disk | SD card (SDHCI), USB mass storage |
| Network | e1000, e1000e, virtio-net | virtio-net | none yet |
| Power off, reboot | ACPI S5, reset | PSCI | PM watchdog |
| Power button | ACPI fixed event | GPIO key (PL061) | none (no button on the board) |
| Kernel hardening | NX, SMEP, SMAP, KASLR-free fixed map | XN/PXN, PAN | XN/PXN, PAN |
| C, C++ programs, SDK | yes | yes | yes |

The tests check the same user-visible behaviour on every platform: kernel and user self-tests,
the GUI, the shell session (files, pipes, `uname -m`, `/proc/cpuinfo`, C++ exceptions, persistence
across a reboot), reboot and power-off, the power button where there is one, crash recovery of
the journaled root, and networking where there is a network device. Some tests are naturally tied
to one machine (BIOS vs UEFI boot, the Pi's SD card and USB hub).

## Raspberry Pi 3: making the SD card

1. Download `bootcode.bin`, `start.elf` and `fixup.dat` from
   https://github.com/raspberrypi/firmware/tree/master/boot into `firmware/rpi3/` (not in the repository).
2. `make ARCH=aarch64 MACHINE=rpi3` writes `build/aarch64-debug/rpi3/mos.img` (128 MiB). Partition 1 is FAT16 with the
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

## Raspberry Pi drivers

- **Interrupts:** the BCM2836 per-core controller (timers, mailboxes for IPIs) and the BCM2835 controller
  for the GPU peripherals are mapped onto the GIC-style numbers the generic code uses (SGI 0–15 are the
  mailbox bits, PPIs for the core timers, 32+ for the peripherals).
- **SDHCI** (`sdhci.cpp`): the Arasan controller at `0x3F300000` on GPIO 48–53. Polled PIO,
  CMD17/18/24/25 with auto CMD12, SDSC and SDHC/SDXC, 4-bit bus, clock from the mailbox.
- **DWC2 USB** (`dwc2.cpp`): host mode, buffer DMA on channel 0, polled. Control, bulk and interrupt
  transfers feed the shared USB core (hubs, HID, mass storage). Full- and low-speed devices behind
  the Pi's high-speed hub (LAN9514) use split transactions.

## Limitations

- QEMU's DWC2 has one full-speed root port, so split transactions are not tested; they run only on a
  real board. The real Pi 3 is untested.
- No Pi Ethernet (SMSC LAN9514), Wi-Fi, Bluetooth, audio or GPU acceleration.
- No PCIe on `aarch64-virt` yet (ECAM, BAR assignment, GICv2m MSI); it would bring the NVMe, AHCI,
  virtio-pci, xHCI and e1000e drivers to ARM.
- No UEFI boot on AArch64 yet; ACPI (ARM servers), GICv3, big-endian and 16/64 KiB pages are not supported.
