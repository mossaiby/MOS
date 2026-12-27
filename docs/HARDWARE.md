# Running MOS on Real Hardware

MOS is developed under QEMU, but the boot path and drivers are written to run on a real PC.
This page records the target machine, what MOS uses on it, what it cannot use yet, and how
to boot it from a USB stick.

## Target machine

The first real-hardware target is the development laptop:

| Component | Device (PCI ID) | MOS support |
|---|---|---|
| System | Acer Swift X SFX14-41G, Insyde UEFI firmware V1.11, Secure Boot on | UEFI loader (`BOOTX64.EFI`); Secure Boot must be off or the loader trusted (see below) |
| CPU | AMD Ryzen 7 5800U (Zen 3), 8 cores / 16 threads | SMP (MADT, up to 64 CPUs), x2APIC, SMEP/SMAP, RDRAND, PAT |
| Memory | 16 GiB | direct map of all RAM; MMIO and framebuffer mapped separately (uncached / write-combining) |
| Chipset | AMD FCH: IOAPICs, ACPI PM timer, i8042 emulation, CMOS RTC | IOAPIC (the one serving GSI 0), PM-timer calibration, PS/2, RTC, ACPI S5 power-off |
| Display | AMD Radeon (1002:1638) iGPU + NVIDIA RTX 3050 Ti (10de:25a0) | UEFI GOP framebuffer in the panel's native mode; no GPU drivers |
| Storage | 2 × NVMe (1987:5019, 1c5c:174a), AMD SATA AHCI (1022:7901) | NVMe driver (tested in QEMU, not yet on the machine; the Windows disks are never written); AHCI driver with MSI; root file system on the USB stick |
| USB | AMD xHCI controllers (1022:1639) | xHCI (all controllers), hubs, HID keyboard/mouse, **mass storage (new)** |
| Keyboard | internal, PS/2 (i8042 emulated by the EC) | PS/2 keyboard driver |
| Touchpad | Synaptics on I2C HID, also presented by the EC to the i8042 | works as a PS/2 mouse (pointer, buttons; reported with or without a wheel); no I2C HID driver |
| Network | MediaTek MT7921 Wi-Fi (14c3:7961), Realtek USB Gigabit Ethernet | no Wi-Fi driver; the Realtek adapter may work through the USB CDC Ethernet driver if it offers a CDC configuration (RTL8153 adapters usually do), not yet tried on the machine |
| Audio, camera, fingerprint, PSP | various | not used |

## What had to change for real hardware

The QEMU configurations exercised one ideal machine. Real firmware and chipsets differ in
ways QEMU hides, so the bring-up added:

- **UEFI loader**
  - When the firmware still uses memory at 1 MiB, the kernel is staged elsewhere. The handoff stub then moves it into place after `ExitBootServices`. This only happens once the memory map shows the range is boot-services or free memory.
  - Every boot structure is allocated below 1 MiB: the font, `BootInfo`, the memory map, the GDT and stub, a stack, the page tables and the AP start-up page. Nothing is assumed free at a fixed address, so the kernel keeps all of it reserved.
  - The graphics mode is the firmware's current mode (`video=native`, which is the panel resolution on laptops), or `video=WxH`. Bit-mask pixel formats with a BGRX layout are accepted.
  - With `ramdisk=1`, the loader copies the boot disk's MOSFS partition into memory using the firmware's Block I/O protocol. The kernel mounts that copy only when no driver of its own can reach the boot disk.
- **Kernel**
  - **Timer calibration:** uses the ACPI PM timer (FADT `PM_TMR_BLK`, also when the 8254 PIT is gated off). The PIT is the fallback. Both waits are bounded.
  - **x2APIC** is used whenever the CPU has it, or when the firmware already enabled it. The MADT x2APIC entries are parsed. The AP trampoline is position independent and runs from the page the loader provides.
  - **MMIO** always gets its own uncached mapping. MMIO inside or above RAM (for example 64-bit BARs) was previously reached through the cached direct map. The framebuffer is mapped write-combining (PAT entry 1).
  - **PCI MSI-X** (NVMe, virtio) and **MSI** (AHCI, e1000) are preferred to INTx. On ACPI machines, INTx routing lives in AML (`_PRT`), which MOS does not interpret.
  - **AHCI:** BIOS/OS handoff.
  - **xHCI:**
    - One driver instance per controller.
    - Devices are woken from D3, the USB legacy SMIs are switched off, and port power is turned on.
    - The driver waits for USB 3 link training before enumerating.
    - Bulk endpoints are supported, along with endpoint halt/timeout recovery.
  - **USB mass storage:** bulk-only transport with SCSI commands. Sticks appear as `usbN` block devices, and their MOSFS partition becomes the root file system.
  - **IDE:** the legacy ports are probed only when a PCI IDE controller exists.
  - **ACPI power-off** reads the S5 sleep type from the DSDT instead of assuming QEMU's value.

## QEMU model of the laptop

`make test` includes two boots modelled on this machine:

- **The `laptop` boot**
  - Runs on q35 with OVMF, an `EPYC-Milan` (Zen 3) CPU model with x2APIC, 8 CPUs and 3 GiB of memory (part of it above 4 GiB).
  - The machine has an NVMe disk, an empty AHCI controller, no network card, the i8042, and two xHCI controllers: one with a hub, keyboard and tablet, and one with a **USB stick holding the MOS image**.
  - MOS has to boot from the stick and mount its root file system through the new USB storage path.
- **The `ramdisk` boot:** the same machine, but MOS is installed on a virtio-scsi disk, which MOS cannot drive. Its root file system is the loader's RAM copy.

## Booting the laptop from a USB stick

1. **Build:** run `make` in WSL. The result is `build/x86_64-debug/pc/mos.img`, a 96 MiB hybrid BIOS/UEFI image (with a 16 MiB swap partition at the end). Its BOOT.CFG sets `video=native` and `ramdisk=1`.
2. **Write the stick:** this erases the stick. In an elevated PowerShell, run:
   ```
   powershell -ExecutionPolicy Bypass -File scripts\write-usb.ps1
   ```
   The script only offers USB disks and asks you to type the disk's name. Rufus in "DD image" mode works as well.
3. **Firmware setup:** press F2 at power-on.
   - **Secure Boot:** the MOS loader is not signed.
     - *Either* set a supervisor password (Acer requires one for this), then turn Secure Boot off.
     - *Or* keep it on and use **Security → Select an UEFI file as trusted for executing** to add `\EFI\BOOT\BOOTX64.EFI` from the stick. Do this again after every rebuild, because the file's hash changes.
   - **Boot menu:** enable **Main → F12 Boot Menu**.
4. **Boot:** plug the stick into a USB-A port and power on. Press F12 and choose the USB stick. Windows on the NVMe disks is not modified.
5. **What to expect:**
   - The loader messages appear first, then the kernel log, then the graphical login.
   - The keyboard and the touchpad work. A USB mouse works too if plugged in before booting (no hot-plug yet).
   - Changes are saved on the stick.
   - If the kernel log says "using the loader's RAM copy", MOS could not drive the stick. MOS still runs, but nothing is saved. Please note the `[usb]` lines on the screen in that case.

If the boot stops, the last lines on the screen show where. There is no serial port on the laptop.

If the graphical session disappears and the screen shows `[display] framebuffer released by
pid N`, the compositor has exited. The kernel keeps a 256 KiB ring of everything written to the
log and the console. When the text console takes the screen back, it replays the latest lines,
so the reason (for example a `[proc] compositor (pid 2): page fault at ...` line, or the
compositor's own error message) appears just above. The text console accepts a login
afterwards, and `dmesg` prints the whole ring. For a crash, the next two lines give the caller
addresses (look them up with `addr2line -e build/x86_64-debug/user/.../NAME.elf ADDR`) and the page
walk of the faulting address.

## Not supported yet

The touchpad's I2C HID mode (gestures), Wi-Fi, the Realtek USB NIC's own protocol, GPU acceleration, battery and thermal
status (ACPI EC/AML), suspend, USB hot-plug.
