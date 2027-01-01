# ARMv7 port plan

Goal: a fourth architecture, 32-bit ARMv7-A, first on QEMU and then on a Sony Xperia TX
(LT29i, codename hayabusa: Qualcomm MSM8260A, two Krait cores, 1 GiB RAM, 720x1280 panel).
This file is the plan; it shrinks as stages land. Stages 1 to 4 are done.

## Facts that shape the design

- Krait has no AArch64, so this is a real 32-bit port: ILP32 kernel and user space.
- Cortex-A15 implements LPAE. Its long-descriptor page tables are nearly the
  AArch64 stage-1 format (3 levels, 4 KiB pages, 2 MiB blocks, the same attribute bits),
  so `arch/aarch64/vmm.cpp` is the model. The LT29i's Krait (MIDR `0x511f04d4`) has
  **no LPAE** (the stage 5 probe read `ID_MMFR0`), so the phone needs the short-descriptor
  format (two levels: 1 MiB sections and 4 KiB small pages); stage 6 adds it.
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
     command line as a note. `fastboot boot` does not take it (see below).
   - Machine: a board file kernel ("BLUE CDB"), no device tree: the bootloader passes
     ATAGs (`r2`). RAM: `0x80200000`-`0x88dfffff`, `0x90000000`-`0x9fdfffff`,
     `0xa0000000`-`0xa3ffffff`, `0xa4100000`-`0xbe8fffff`, `0xbff00000`-`0xbfffffff`.
   - CPU: Krait, 2 cores (VFPv4, NEON, IDIV). No PSCI: the second core starts as Linux 3.4's
     `platsmp.c` does. An SCM call (service 1, command 1, flag 1: `SCM_FLAG_COLDBOOT_CPU1`) gives
     TrustZone the start address; then core 1's SAW2 at `0x02099000` turns its rail on (`VCTL`
     `+0x14` = `0xA4`, wait 512 us) and its ACC at `0x02098000` takes it out of reset (`+4`:
     `0x109`, `0x101`, `0x121`, `0x120`, `0x100`, `0x180` with the delays of
     `krait_release_secondary`). The core starts with the MMU off in TrustZone's choice of
     mode; MOS's entry reads `MPIDR` for its number. It must turn the MMU on with the boot
     tables in both TTBRs (as the boot CPU did) and only then load the kernel's TTBR1: with the
     kernel's tables at once it faults, as they do not map its start-up code. Each core has its
     own banked view of the KPSS timer, so each programs its GP timer and enables PPI 18.
   - No ARM generic timer. The KPSS timer at `0x0200a000`: on Krait the GP timer starts
     at `+0x04` (32768 Hz, PPI 18) and the debug timer at `+0x24` (27 MHz / 4 = 6.75 MHz,
     PPI 17); per timer `MATCH` `+0`, `COUNT` `+4`, `ENABLE` `+8`, `CLEAR` `+0xc`;
     `DGT_CLK_CTL` at `+0x34`. CPU 0's window is `0x0208a000`; watchdog 0 there:
     `RST` `+0x38`, `EN` `+0x40`, `BARK_TIME` `+0x4c`, `BITE_TIME` `+0x5c` (32768 Hz ticks).
   - PMIC: PM8921 behind the SSBI controller at `0x00500000` in PMIC arbiter mode
     (command `+0x0`: bit 24 read, address `<< 8`, data; status `+0x4`: bit 27 done,
     bit 26 denied, read data in bits 0-7). The vibrator is register `0x4a`
     (level in bits 7:3, 31 = 3.1 V). `PS_HOLD` is TLMM `0x00800000` `+0x820`.
   - GICv2 (QGIC): distributor `0x02000000`, CPU interface `0x02002000`.
   - Display: 720x1280 MIPI DSI video-mode panel, 32 bpp, MDP4 at `0x05100000`.
     DMA_P: config `+0x90000`, size `+0x90004`, buffer `+0x90008`, stride `+0x9000c`.
     RGB pipe 1 at `+0x40000` (source address `+0x10`, stride `+0x40`, format `+0x50`),
     overlay 0 at `+0x10000`, the DSI video timing generator enable at `+0xe0000`.
   - No serial console is reachable, and the display is off in fastboot mode (black
     screen, blue LED): a kernel started from fastboot must bring up the DSI panel itself.

   **fastboot on Windows.** s1boot's fastboot device is USB `0FCE:0DDE`. Neither Google's
   nor Sony's driver lists it, and it boots Android after about 16 s if no host answers,
   so [tools/win-fastboot-winusb.ps1](../tools/win-fastboot-winusb.ps1) waits for it and
   binds Windows' own WinUSB "ADB Device" driver (run it once as administrator). That driver
   exposes the ADB interface, so a running adb server can hold the phone and make
   `fastboot boot` hang at "Sending": run `adb kill-server` first. Enter fastboot from a
   cold start (phone off, hold Volume Up, plug in USB) rather than from recovery.

   **What s1boot boots.** `fastboot boot` accepts only an Android boot image (raw sends of
   the Sony ELF fail with "Not an android image"; fastboot.exe wraps an ELF itself at
   `0x10008000`, outside s1boot's allowed `0x80208000`-`0x8dcfffff`). An Android v0 image
   with the kernel at `0x80208000` and the ramdisk at `0x81900000` boots, in System mode
   (not SVC: MOS's own log showed `CPSR` `0x1f`) with the MMU off. The boot loader passes an
   ATAG list, not a device tree, in r2.

   The first image is a probe, not MOS (`make ARCH=armv7 lt29i-probe`, then
   `fastboot boot build/armv7-debug/lt29i/probe-boot.img`). With no screen it reports with
   the PMIC vibrator: one long buzz, then one or two short ones for LPAE (no, yes), then
   one or two for the MMU at entry (off, on); then watchdog 0 restarts the phone into
   Android (any CPU exception does the same, and `PS_HOLD` is the fallback). It also draws
   its readings into the MDP4 scan-out buffer if one is running. On the LT29i it buzzed
   long, short, short: no LPAE, MMU off.
6. **LT29i, drivers.** Short-descriptor page tables (no LPAE), the KPSS timer, the
   ATAG memory map, the MDP4/DSI panel bring-up for a screen console. Keyboard-less input (the touch screen over I2C, the power and
   volume keys), the eMMC (SDCC), a USB gadget (serial console over USB, later networking).

   Done so far: short-descriptor page tables. The LPAE-format tables stay the kernel's
   master copy; without LPAE (`ID_MMFR0[3:0]` below 5) a hardware copy in the short format
   follows every change. The kernel half is one 16 KiB L1 behind TTBR1, each address space has
   an 8 KiB user L1 behind TTBR0 (`TTBCR.N` = 1), each level-3 table gets one page holding its
   two 1 KiB L2 tables, and the direct map's 2 MiB blocks become pairs of 1 MiB sections. The
   access flag is `AP[0]` (`SCTLR.AFE`); there is no PXN in this format. `make ARCH=armv7
   SHORT_PT=1` forces the short format on QEMU's Cortex-A15, and the armv7-virt suite passes
   in both formats (710 tests).

   **The early kernel boots on the phone.** `make ARCH=armv7 lt29i` builds
   `build/armv7-debug/lt29i/mos-boot.img`, which runs through kmain, turns interrupts on,
   runs the scheduler and restarts the phone into fastboot. What it took:
   - *Entry.* The ATAG list gives the command line and the initrd; memory comes from a
     device tree built into the kernel (`tools/mkdtb.py lt29i`), because the loader's
     banks include carve-outs Linux removes (the tree has Linux's `/proc/iomem` RAM).
     The entry switches from System to SVC mode: exceptions build their frame on the SVC
     stack, which was never set up in System mode, so the first interrupt hung.
   - *Time.* The KPSS debug timer (27 MHz / 4) is the counter, read until two reads agree
     as Linux does for the MSM8960 (its count can be caught mid-update); the general-purpose
     timer (32 kHz, PPI 18, rising edge) gives the tick, which also pets watchdog 0.
   - *Restart and crash logs*, as in LineageOS's `hayabusa` kernel: the PM8921 set to restart
     rather than power off, a restart reason in IMEM (`0x77665500` stays in fastboot), then
     `PS_HOLD` dropped. MOS mirrors its log into Linux's RAM console at `0xbffe0000`
     (persistent_ram format with its Reed-Solomon parity), and a panic restarts into the
     installed Android, so `/proc/last_kmsg` there shows MOS's log. That is how the first
     boots were debugged: `tools/mkdtb.py` wrote empty properties (`ranges`) as the value 1,
     so the GIC was not found, and then the System-mode entry above.
   - *Progress without a screen.* The first boots buzzed once per kmain stage (kmain, memory,
     page tables and heap, platform drivers, interrupts on). Now that the screen comes on
     early, a normal boot is silent; the vibrator still reports a timer that does not count,
     a panic (two long buzzes) and the result of the kernel tests.
   - *Sending the image.* fastboot.exe stalls on larger images with s1boot;
     `tools/win-fastboot-raw.ps1` sends the image in 16 KiB pieces, waiting for the phone to
     enter fastboot mode first.

   **The panel.** Under `fastboot boot` the screen is dark: s1boot leaves the MDP core clock
   off and the DSI controller disabled, so MOS brings the panel up itself
   (`kernel/arch/armv7/lt29i.cpp`). This phone's panel is a TMD MDW30, variant "id_1e" (ID
   bytes 12 56 81 72 1e; 720x1280 video mode, Renesas R63306, 4 lanes, RGB888, 60 Hz), whose
   data is in LineageOS's `mipi_r63306_panels/mipi_tmd_mdw30.c` (not the older
   `mipi_tmd_video_wxga_mdw30.c`); the backlight is an AS3676 on I2C bus 10 at 0x40. The steps:
   the panel's power, written straight to the PM8921 over SSBI (L8 2.85 V, L29 1.8 V, the reset
   pin PM GPIO 43, L2 1.2 V for the DSI PLL, LCD_PWR_EN on GPIO 36); the MDP core clock and
   footswitch; the DSI PHY, a 431 MHz PLL and the host as `msm_dss_io_8960.c`; the panel's
   commands in low power (address mode 0x50, MCAP, an ID read, exit sleep, display on); DMA_P
   scan-out through the DSI video engine; the backlight, bit-banged on GPIO 73/74. It shows
   colour bars. Two things mattered: the escape clock must stay at /2 (Linux's /4 made the bus
   turnaround of every read time out), and DSI must enter video mode before the MDP timing
   generator starts, as Linux orders it; the other way round the panel stays dark with its
   backlight on.

   The backlight's level is curr1 and curr2 in 150 uA steps, set on a square law from 2 to
   133 (19.95 mA) so that the task bar's percentages look evenly spaced; it starts at 60 %.
   The same chip drives the charge LED (curr41..43, on its charge pump): red while charging,
   green when the charger reports the battery full.

   The wall clock is the PM8921's real-time clock (base 0x11D: a 32-bit seconds count at
   0x123..0x126). Android writes it when it knows the time; after a battery pull it restarts
   from the LineageOS build date until the time is set, in Android or with `date -s`, which
   writes it as pm8xxx_rtc_set_time does (stop the count, byte 0 as 0, bytes 1..3, byte 0, start).

   **Screen rotation.** The motion sensors sit on GSBI12's I2C (QUP 0x124A0000, GPIO 44 and 45):
   an MPU-3050 gyroscope at 0x68 with a BMA250 accelerometer (0x18) behind it. They are fed by
   PMIC L9 (2.85 V) and the bus pull-ups by the LVS4 switch; without LVS4 the QUP sees a busy
   bus. MOS clears the MPU-3050's I2C master bit (USER_CTRL bit 5) so the BMA250 is reached
   directly, sets it to +-2 g, and reads it every 200 ms from a kernel thread. Three readings
   in a row that point the same way, well away from flat, turn the screen: upright, either side
   or upside down. The display driver ("lt29i") then offers 720x1280 or 1280x720 and the
   compositor draws into a cached shadow buffer; the driver's flush copies the changed
   rectangles onto the panel turned by 0, 90, 180 or 270 degrees, and touches are turned back
   the other way. Until the first turn the compositor draws on the panel directly. Sideways,
   the on-screen keyboard floats: 5/8 of the screen wide with taller keys and a grip to drag it
   by; it goes under menus.

   The screen comes up at kmain's stage 3, after the heap and before the framebuffer console
   starts (the waits are busy ones; there is no scheduler yet). MOS hands the console a
   720x1280 xRGB8888 frame buffer through the boot info (DMA_P reads 32-bit words), so the
   phone shows MOS's splash screen, then the boot stops at `/bin/init`: there is no storage yet.

   **The keys.** Volume down and up are PM8921 GPIO 20 and 21, the camera's focus and shutter
   keys GPIO 1 and 2 (active low), plus the PMIC's power key. Their levels are the PMIC's
   real-time interrupt status bits (block select 0x1C0, status 0x1C3; GPIO n is interrupt
   192 + n - 1, the power key's press block 6 bit 3). A thread polls them every 20 ms and
   reports volume up/down as the arrow keys, power and the shutter as Enter, focus as Space.
   MOS writes the pins' setup itself (Linux's values: input, 30 uA pull-up), because the
   bootloader leaves GPIO 1 and 2 as outputs with a pull-down. Volume and power work on the
   phone; the camera key reads idle but no press has shown up yet.

   **Touch.** The ClearPad is a Synaptics RMI4 chip at I2C address 0x2c on GSBI3 (QUP at
   0x16280000, pins GPIO 16/17 function 1, attention line GPIO 11), powered from L17 at
   3.0 V (PMIC 0x0CE). MOS enables GSBI3's bus clock and the QUP's 24 MHz clock (PLL8 / 4,
   M/N 1/4: MD 0x000100FB, NS 0x00FC005B, then the M/N, root and branch enables), writes
   I2C (2 << 4) to the GSBI's control register, and drives the QUP in FIFO mode with packed
   tags (start, data, stop, receive), polling for completion. RMI4's page register is 0xFF;
   the function table starts at 0xE9 and runs down in 6-byte entries. The phone's chip has
   F34, F01 and F11 with 10 fingers and a sensor of 720 x 1333; the screen starts 49 rows
   in, as Sony's board file says for that module. A thread reads F01's interrupt status and
   F11's first finger every 20 ms. It acts as a touchpad (the finger's movement moves the
   pointer, a tap clicks; a touch within 0.4 s of a tap and near it holds the button down, so
   sliding drags a window by its title bar and lifting at once makes a double click), and each report also carries the finger's place and whether it
   starts or ends a touch, so the window system's on-screen keyboard can take touches on it.
   The display reports `MOS_DISPLAY_TOUCH`, so the keyboard shows from the start.

   **Screenshots.** `tools/mos-screenshot.ps1` sends `ESC [mos:screenshot]` on the USB serial
   port; the kernel's USB thread answers with the screen (format in `lt29i_usb.cpp`), with the
   log paused meanwhile, and drops the answer if the PC stops reading for 3 s. The USB buffers
   are device memory, where ARMv7 faults on unaligned accesses: the answer is built in normal
   memory and copied a byte at a time. Windows may switch the port off when idle (MOS does not
   handle USB suspend yet); replugging the cable brings it back.

   **Input from the PC.** `tools/mos-input.ps1` sends more such sequences: `ESC [mos:t D X Y]`
   puts a finger down or lifts it at a screen pixel (the touch thread takes it in place of the
   chip's report, so it goes through the same tap and drag logic), `ESC [mos:p X Y B]` puts the
   pointer at a place with buttons held, and `ESC [mos:k CODE CH D]` presses or releases a key.
   The script offers `click`, `point`, `tap`, `move`, `drag`, `text`, `key` and `combo`, e.g.
   `tools\mos-input.ps1 "click 360 604; text root; key tab; text root; key enter"` logs in.

   **Files to and from the PC.** `tools\mos-file.ps1 get /etc/motd motd.txt` and
   `tools\mos-file.ps1 put notes.txt /tmp/` copy a file, as adb's `pull` and `push` do, without a
   login. `ESC [mos:get PATH]` is answered with the file's size and then its bytes in the
   screenshot's chunks with a CRC-32; `ESC [mos:put SIZE PATH]` creates the file and answers
   `MOS-PUT-READY`, the PC's next SIZE bytes go into it (not into the console), and MOS answers
   with the size and CRC-32 it wrote, which the script checks. A broken-off upload is deleted;
   a download is written to `NAME.part` and renamed once it checks out. MOS receives 6 KiB per
   transfer and polls every millisecond meanwhile: 1.5 MB goes either way in about 2 s. The
   kernel's USB thread does the copying, as root; the eMMC stays read-only, and on the RAM-disk
   root what is copied is gone at restart.

   **Opening the port again.** usbser raises DTR when a program opens the COM port and drops it
   when it closes it. While it is down MOS sends nothing (and takes back what the PC had not
   read); when it comes up again, the log goes on from its end, so a terminal opened later does
   not first get everything logged while nobody was reading. The first opening after boot gets
   the log from the start. A host that never sets DTR is served as if it were up.

   **Charging.** The PM8921's charger is a hardware state machine; the boot loader leaves it
   off (`CHG_CNTRL_3` 0x08, the limit at 3.6 V) and the USB input at its own setting. MOS sets
   it up as Linux's `pm8921_chg_hw_init` does (registers at 0x005-0x007, 0x014, 0x204-0x221)
   and turns it on, with limits chosen for a kernel that cannot read the battery's temperature
   or voltage (no ADC driver): 4.2 V, 525 mA, end of charge at 70 mA by the hardware. The key
   thread, which owns the PMIC, sets the USB input to 500 mA once the PC configures the phone
   (or when no host shows up within 5 s) and logs the state machine's state when it changes
   (written 0xC2 to `CHG_TEST`, then banks 7 and 4 read back). On the PC's port it reaches
   state 7, fast charging.

   **The eMMC.** SDCC1 is at 0x12400000 (core version 0x18; its apps clock is at GCC
   0x2828/0x282C, the bus clock at 0x2820). The bootloader leaves the controller at 48 MHz
   with an 8-bit bus (clock register 0x9D00) and the card selected at RCA 2 in the transfer
   state, so MOS asks CMD13 for the address and keeps that setup. A full start (CMD0, then
   CMD1 at 400 kHz) got no answer to CMD1 and remains the untested fallback. Reads are
   single blocks (CMD17) drained from the FIFO at 0x80; register writes wait for
   `MCI_STATUS2`'s MCLK write-active bit. The driver never writes: its write hook returns
   `EROFS`, so filesystems mount read-only, and it logs only the CID's manufacturer byte
   (the rest holds the chip's serial number).

   **USB.** The micro-USB port is USB1_HS at 0x12500000, a ChipIdea core with a ULPI PHY.
   Sony's boot loader ran fastboot on it, so its clocks are still on (GCC 0x2900 bus clock,
   0x2908/0x290C the 60 MHz transceiver clock; MOS sets them if not). MOS drops the pull-up,
   resets the core, selects the PHY and device mode, and polls the controller from a kernel
   thread (no interrupt): the endpoint queue heads, transfer descriptors and buffers sit in
   one uncached 16 KiB block. It enumerates as one CDC-ACM function behind an interface
   association (pid.codes' test vendor 1209, product 0001, no serial number string), which
   Windows binds to its inbox `usbser` driver. The kernel log goes out on bulk endpoint 1
   (with CR LF line ends) and what the PC sends is typed into the system console (not the
   desktop, which would otherwise take it), so the PC gets a text login and shell there.

   **The shell.** `make ARCH=armv7 lt29i` packs `rootfs.img` into the boot image as the RAM disk
   (`LT29I_ROOT=0` leaves it out; the image is then 0.85 MB instead of 76 MB). s1boot loads it
   and passes it as ATAG_INITRD2; MOS mounts it as `/` (nothing is saved) and runs `/bin/init`.
   With a root file system MOS stays up instead of restarting after the bring-up's report;
   `reboot`, `poweroff` or the power key held for 4 s restart into Android. On a PC, open the
   phone's COM port at any speed and press Enter for the login.

   **The microSD card.** SDCC3 (0x12180000, 4-bit) is the card slot; the boot loader leaves it
   off. As Linux's board-blue-storage.c, the card is fed by PMIC L6 and the pads by L7 (both
   2.95 V) behind a load switch on PMIC MPP 4, and card detect is PMIC GPIO 26 (low: a card).
   MOS power-cycles the slot (a restart keeps the PMIC's supplies on), sets the pads (TLMM 0x20a4),
   the bus clock and 400 kHz, starts the card (CMD0, CMD8, ACMD41, CMD2, CMD3, the CSD), then
   selects it at 24 MHz on a 4-bit bus. It logs only the manufacturer byte of the CID. It reads
   and writes one block per command by PIO as `mmcblk1`; the block layer scans its partitions and
   `mount_root` takes the first MOSFS one. To install without a card reader, boot once with
   `make ARCH=armv7 lt29i LT29I_CMDLINE=install-sd`: MOS copies the RAM disk to the card from
   sector 2048, checks a sample read back and writes a partition table with that one partition
   last (this erases the card). Later boots, even `LT29I_ROOT=0`, run from the card and keep their
   changes; `LT29I_CMDLINE=ram-root` leaves the card out and runs the image's own root file system. At 400 kHz the controller's status lags the card clock, so each command waits until
   the last is off the wire and its flags are clear, and an R1 reply must carry the command's index.

## Safety on the phone

`fastboot boot` only loads an image into RAM. MOS writes only to the microSD card, and
only its root file system there (or the whole card with `install-sd`). It never writes to the eMMC until a
driver for it exists, has been tested on QEMU and the user asks for it; the user runs
every fastboot command.
