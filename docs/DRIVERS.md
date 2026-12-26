# Driver Model and Linux Driver Reuse

## MOS driver model

Drivers are small C++ translation units in `kernel/drivers` (and
`kernel/net/` for NIC glue) that talk to hardware through `arch::` port I/O,
`mm::map_mmio`, `mm::alloc_pages` (physically contiguous DMA memory, reachable
through the direct map), `arch::set_handler` + `ioapic_route_*` for
interrupts, and kernel threads / wait queues for deferred work. They publish
devices to device-independent layers:

| Layer | Interface | Drivers |
|---|---|---|
| block (`drivers/block.h`) | `read/write(lba, count, buf)`, MBR partitions | ATA (PIO + bus-master DMA), AHCI, virtio-blk |
| input (`drivers/input.h`) | `key(...)`, `mouse_relative/absolute(...)` | PS/2, USB HID (UHCI, EHCI, xHCI, DWC2) |
| network (`net/net.h`) | `NetIf::transmit`, optional `NetIf::poll`, `net::receive()` | e1000, e1000e (Linux-derived), virtio-net |
| display (`drivers/display.h`) | `set_mode(w, h)`, optional `flush`, optional hardware cursor; one linear 32 bpp mode | Bochs dispi, virtio-gpu, firmware framebuffer (GOP, VBE, ramfb, Pi mailbox) |
| bus | `dev::pci` enumeration, BARs, bus mastering, capability list, shared INTx (`register_irq`) | PCI |
| VirtIO (`drivers/virtio.h`) | modern PCI transport, feature negotiation, split virtqueues | virtio-blk, virtio-net |

### VirtIO

`dev::virtio::Device` finds the vendor capabilities (common, notify, ISR, device
config), resets the device, negotiates features (`VIRTIO_F_VERSION_1` required) and
sets up split virtqueues in physically contiguous memory. `Device::register_irq` gives a PCI
device one MSI-X vector for its configuration changes and every queue set up so far (the
device must read the vector back); the device then no longer sets the ISR register, so
`read_isr()` reports both causes. Without MSI-X the device raises legacy INTx, the handler
reads the ISR register (which acknowledges it), and several devices may share one line
through `dev::pci::register_irq`. virtio-mmio devices have their own interrupt line.

- **virtio-blk** registers `vda`, `vdb`, ... Up to 8 requests in flight per disk
  (slots; queue of 256 descriptors, each slot may use `seg_max` + 2). Large
  transfers are split into 64 KiB requests that are all submitted before the caller
  waits, and concurrent callers share the slots. Data goes straight to the caller's
  buffer through scatter-gather descriptors from `dev::dma_map`; a slot's 64 KiB
  bounce buffer is the fallback. Writes are followed by a FLUSH when the device
  offers it. Completion: interrupt, short
  spin, 2 ms polling fallback. PCI disks are probed before the root mount, so MOS
  boots from a virtio disk (SeaBIOS loads stage 1/2 and the kernel through INT 13h).
- **virtio-net**: RX queue of 64 2 KiB buffers, TX queue of 64 single-descriptor
  requests (descriptor id = buffer slot); MAC and link status from device config;
  no offloads. The net thread polls every interface as an interrupt fallback.

### Disk controllers

| Driver | Devices | Notes |
|---|---|---|
| `ata.cpp` | legacy IDE channels → `hd0..hd3` | bus-master DMA (SFF-8038i/PIIX BMIDE in BAR4 of the PCI IDE function) when the controller and drive support it, else PIO; PRD table built from the caller's buffer (`dev::dma_map`, split at 64 KiB boundaries, below 4 GiB, word aligned), a 64 KiB bounce buffer per channel as fallback; one command at a time per channel (IDE cannot queue); completion by polling the bus-master active bit (device interrupts stay masked with nIEN) |
| `ahci.cpp` | AHCI 1.x HBA (class 01.06.01, ABAR = BAR5) → `sda, sdb, ...` | ports with an active PHY and SATA signature; command list + received-FIS + 8 command tables per port; up to 8 commands in flight, limited by the HBA's slots and the disk's queue depth; native command queuing (READ/WRITE FPDMA QUEUED, SACT before CI) when CAP.SNCQ and IDENTIFY word 76 bit 8 are set, else READ/WRITE DMA EXT queued in the command list; zero-copy PRDs from `dev::dma_map`, a 64 KiB bounce buffer per slot for odd-aligned or user buffers; FLUSH CACHE EXT after writes, with every slot reserved (it cannot be queued); a slot is complete when its CI and SACT bits clear; a task-file error fails every outstanding command; port interrupts on shared INTx with polling fallback; error recovery restarts the port's command engine. ATAPI and port multipliers are not supported |
| `virtio_blk.cpp` | virtio-blk → `vda, ...` | see above |

All disk drivers are probed after PCI enumeration and before the root mount; the first
partition of type 0x4D on any of them becomes `/`. Tested machines: QEMU `pc` with IDE,
virtio-blk or a PCI AHCI controller, and QEMU `q35` (ICH9 built-in AHCI).

### Display

`init_firmware()` takes the framebuffer the loader or firmware left (boot protocol) as the
first driver, so the console works from the start. After PCI enumeration `probe()` looks
for a device it can program and hands the screen over:

- **Bochs dispi** (`display_bochs.cpp`, PCI 1234:1111: QEMU std VGA and bochs-display):
  registers through the MMIO BAR, video memory in BAR0. It takes over when the firmware
  framebuffer lies in its BAR0, or when no other driver claims the screen (bochs-display
  next to ramfb on AArch64). Modes up to 2560x1600, as far as video memory allows.
- **virtio-gpu** (`display_virtio_gpu.cpp`): a 2D resource backed by guest memory,
  scanout 0; changed rectangles are copied to the host and shown on `flush`. A 64x64
  cursor resource on the cursor queue is the hardware mouse pointer. The starting size is
  the host's preferred one; a display-change event (the host window resized) asks the
  compositor for a new mode (not yet tested). Tested on x86 with `-vga virtio`; on AArch64
  the tests boot `virtio-gpu-device` (virtio-mmio) when QEMU has its virtio-gpu module,
  which `scripts/toolchain.sh` fetches (`qemu-system-common`).
- **Firmware framebuffers**: fixed size on x86 (GOP, VBE); on AArch64 QEMU ramfb is
  re-programmed through fw_cfg and the Raspberry Pi through the mailbox.

Mode changes go through the compositor while it holds the screen (`MOS_KMSG_DISPLAY`), so
it can unmap the old framebuffer, take the new mapping and lay the desktop out again.
Otherwise the kernel console is redrawn in the new mode.

## USB (`kernel/drivers/usb/`)

- **Core** (`core.cpp`): host-controller-independent enumeration (device and
  configuration descriptors, SET_CONFIGURATION), the HID class driver (boot keyboard,
  boot mouse, absolute tablet; one polling thread, 8 ms) and the **hub class driver**:
  hub descriptor (USB 2 `0x29` / SuperSpeed `0x2A`), port power, GET_STATUS, port reset
  and C_PORT_* acknowledgement, speed detection, then the new device is attached through
  its controller like a root-port device. Up to 5 hub tiers. Each hub's status-change
  endpoint (interrupt IN) is opened for hot-plug.
- **Hot-plug** (`core.cpp`): controllers hand their `Hcd` to `register_hcd()`, which
  enumerates the connected root ports. A kernel thread (`usb-hotplug`, every 200 ms) reads
  each root port's connect-change bit (`root_status`) and each hub's status-change bitmap.
  On a change the device on that port is detached with everything behind it (its HID entries
  go, mass storage marks its `usbN` device gone so all further I/O fails with `EIO`, the
  controller's `release` frees its slot, queue heads and pipes) and, if something is
  connected, the port is debounced (100 ms), reset and the new device attached. The HID
  thread holds the device-table lock while it polls, so no pipe is freed under it.
  Block device names are not reused while running (the old `usbN` stays registered, failing).
- **EHCI** (`ehci.cpp`, EHCI 1.0): every EHCI controller (PCI class 0C/03/20). BIOS hand-off
  through the legacy-support extended capability in PCI configuration space, reset, a
  1024-entry periodic frame list whose entries all point to an anchor queue head (S-mask 0),
  and an asynchronous ring headed by a queue head with the H bit; polled (no interrupts), all
  structures below 4 GiB (CTRLDSSEGMENT 0, 64-bit layouts). CONFIGFLAG routes the ports to
  EHCI; a port that does not come up high-speed after reset (or shows the low-speed K state)
  is handed to a companion controller (`PORT_OWNER`). Control transfers: setup, data and
  status qTDs on the device's endpoint-0 queue head (DTC = 1; address 0 has its own queue
  head for SET_ADDRESS); bulk: one queue head per endpoint (toggle kept in the overlay), up to
  four 16 KiB qTDs per transfer with the alternate-next pointer at an inactive stop qTD so a
  short packet ends the transfer; a halt without error bits is a STALL (`-2`). Interrupt IN:
  a queue head in the periodic schedule (S-mask microframe 0) with one re-armed qTD. Removed
  devices' async queue heads are unlinked behind the Interrupt on Async Advance doorbell.
  High-speed hubs work; full/low-speed devices behind them (split transactions) are not supported.
- **UHCI** (`uhci.cpp`): control transfers on one queue head, one periodic queue head per
  interrupt pipe; devices behind (full-speed) hubs need nothing special (the LS bit
  makes the controller send the low-speed preamble). Hot-plug: PORTSC connect change;
  a removed device's queue heads are unlinked from the periodic chain.
- **xHCI** (`xhci.cpp`, xHCI 1.2): every xHCI controller in the machine (one driver instance
  each; laptops typically have two or more). Wake from D3, BIOS hand-off (and USB legacy SMIs
  off), reset, DCBAA (with scratchpad buffers if requested), command ring, one event-ring
  segment (polled), 32- or 64-byte contexts; root ports are powered and the driver waits until
  USB 3 links have trained and the set of connected ports is stable.
  Devices: Enable Slot → Address Device (slot context with route string, speed, root
  port, and TT hub/port for low/full-speed devices behind high-speed hubs) → endpoint-0
  packet size from the first 8 descriptor bytes (Evaluate Context if it differs) →
  Configure Endpoint for interrupt-IN pipes (interval converted to 2^n × 125 µs) and bulk
  pipes (SuperSpeed MaxBurst from the endpoint companion). Bulk transfers of up to 64 KiB use
  one chained Normal TRB per bounce page with TD sizes; a stall or timeout resets the endpoint
  (Reset/Stop Endpoint, Set TR Dequeue Pointer), and failed control transfers recover the same way.
  Hubs get the Hub flag and port count in their slot context. USB2 root ports are reset
  by the driver, USB3 ports enable themselves after link training. Hot-plug: PORTSC connect
  change; a removed device's endpoints are stopped and its slot disabled (Disable Slot).
- **Mass storage** (`msc.cpp`, USB MSC Bulk-Only Transport + SCSI SPC/SBC): interfaces of class
  8 / subclass 6 / protocol 0x50 (alternate setting 0). CBW → data → CSW with tag and signature
  checks; stalls clear the endpoint halt, phase errors and invalid CSWs trigger reset recovery
  (Bulk-Only Mass Storage Reset + CLEAR_FEATURE on both pipes). INQUIRY, TEST UNIT READY until
  the medium is ready (REQUEST SENSE on failure), READ CAPACITY (10, else 16), READ/WRITE (10, or
  16 above 2^32 blocks) in 64 KiB commands with retries on unit attention / not ready. Disks
  with 512-byte blocks become `usbN` block devices; their MBR partitions are scanned like any
  disk, so a stick can carry the MOSFS root file system. EHCI, xHCI and DWC2 (UHCI has no bulk support).

### Platform support for real machines

See [HARDWARE.md](HARDWARE.md). Besides the drivers above: PCI **MSI** (`pci::register_msi`,
one edge-triggered message to the boot CPU) and **MSI-X** (`pci::register_msix`: entry 0 of
the vector table in a memory BAR, the other entries masked, MSI and INTx turned off), so that
every source of the function shares one vector. `pci::register_irq_msi` tries MSI-X, then MSI,
then INTx (AHCI, e1000 and NVMe use it; INTx routing on ACPI machines needs the AML `_PRT`
methods). NVMe turns MSI-X on before it enables the controller, because a completion queue is
bound to its vector when it is created. PCI power state D0,
**x2APIC**, the **ACPI PM timer** for calibration, separate uncached mappings for all MMIO, a
write-combining framebuffer (PAT), the AHCI BIOS/OS handoff, and an IDE probe only when a PCI
IDE controller exists.

## Reusing Linux drivers

Linux drivers cannot be copied: they depend on the Linux device model,
memory allocators, locking, DMA API, interrupt and workqueue infrastructure.
The process for each candidate driver:

1. Identify the hardware-specific part (register map, descriptor/ring formats,
   initialisation sequence, interrupt causes, errata workarounds).
2. Separate it from Linux infrastructure (netdev/NAPI, blk-mq, sysfs, ethtool...).
3. List the Linux APIs used and map each to a MOS primitive
   (`readl/writel` → volatile MMIO, `dma_alloc_coherent` → `mm::alloc_pages` +
   direct map, `spin_lock_irqsave` → `kern::IrqSpinlock`, `mutex` →
   `sched::Mutex`, `msleep` → `sched::sleep_ms`, `request_irq` →
   `arch::set_handler`, workqueues → kernel threads).
4. Re-implement or translate the hardware logic against MOS interfaces.
5. Keep the original copyright and SPDX headers on any translated file;
   GPL-2.0-derived code lives in a separate `kernel/drivers/linux/` directory
   so the licensing boundary stays visible.
6. Verify against the hardware datasheet, not only the Linux source.
7. Add a driver-specific test (enumeration, loopback or data-path test in QEMU).

MOS will not implement the Linux driver API wholesale: the compatibility layer
covers only what the adapted drivers use.

The other drivers (ATA, AHCI, e1000, UHCI, xHCI, USB hubs, PS/2, VirtIO) were written from the hardware
specifications and contain no Linux code.

### Adapted driver: Intel e1000e (82574L)

The first translated driver is Linux 6.12.113's `drivers/net/ethernet/intel/e1000e`, 82574L path
(PCI 8086:10D3 and 8086:10F6; QEMU `-device e1000e`). Layout:

| Path | Origin | Licence |
|---|---|---|
| `kernel/drivers/linux/e1000e/upstream/` | unmodified Linux files: `82571.c`, `mac.c`, `phy.c`, `nvm.c`, `manage.c` and their headers (`hw.h`, `regs.h`, `defines.h`, `e1000.h`, ...) | GPL-2.0 (Intel) |
| `kernel/drivers/linux/e1000e/mos_netdev.c` | replaces `netdev.c`: `e1000_probe`, `e1000_sw_init`, `e1000e_reset`, `e1000_configure_tx`, `e1000_setup_rctl`, `e1000_configure_rx`, `e1000_intr`, `e1000_clean_rx_irq`, `e1000_xmit_frame`, the link part of `e1000_watchdog_task`, translated | GPL-2.0 (derived) |
| `kernel/drivers/linux/include/linuxcompat.h`, `linux/*.h` | compatibility layer, force-included; the `linux/*.h` files are empty stubs | GPL-2.0 (only built into Linux-derived objects) |
| `kernel/drivers/linux/include/linux_bridge.h`, `kernel/drivers/linux_bridge.cpp` | the only interface between the driver and MOS (`extern "C"`) | MOS code |
| `kernel/drivers/linux/GPL-2.0` | licence text | |

The hardware layer (MAC/PHY/NVM operation tables, `e1000_82574_info`, semaphores, PHY
access through the BM PHY functions, link setup and flow control) runs unchanged. The glue
keeps the upstream sequences and drops what MOS does not have: no NAPI (interrupt handler
plus the net thread's `poll`), no MSI-X (legacy INTx, upstream's non-MSI-X branches), no
sk_buffs (64 RX and 64 TX descriptors with fixed 2 KiB copy buffers), no offloads, no PTP,
no runtime PM, standard MTU only. The watchdog timer becomes a link check from the interrupt
(LSC) and the poll, which also enables the transmitter on link-up as the watchdog does.
The C files build with `-std=gnu11` and the kernel flags plus a few warnings relaxed
(`LINUX_CFLAGS` in the Makefile).

Linux API mapping (linuxcompat.h → linux_bridge.cpp):

| Linux | MOS |
|---|---|
| `readl`/`writel`, `ioremap` | volatile MMIO; `mm::map_mmio` |
| `dma_alloc_coherent` | `mm::alloc_pages` (contiguous, zeroed) + direct map |
| `udelay`, `usleep_range`, `msleep`, `mdelay` | `arch::udelay` (drivers probe at boot, before threads) |
| `jiffies`, `HZ` | `kern::uptime_ms() / 10`, 100 |
| `spin_lock*`, `mutex_*` | no-ops for the hardware layer (single caller); the glue has its own IRQ-safe lock around rings |
| `request_irq` | `dev::pci::register_irq` (shared INTx) |
| `pcie_capability_read_word`, `pci_pcie_cap` | `dev::pci::find_capability` + config reads |
| `register_netdev`, `netif_receive_skb`, `netif_carrier_on/off` | `net::register_netif`, `net::receive`, `NetIf::up` |
| `netdev_dbg/info/err`, `dev_*`, `pr_*` | `kern::kprintf` with a `[linux]` prefix (debug output compiled out) |
| `BIT`, `GENMASK`, `FIELD_GET/PREP`, `set_bit`/`test_bit`, `cpu_to_le*` | inline equivalents |

Licensing: the upstream files and `mos_netdev.c` are GPL-2.0, so a kernel binary that links
them is a GPL-2.0 combined work. Building without them means deleting `kernel/drivers/linux/`
and the `mos_e1000e_init()` call in `net::init`; the 8254x driver (`e1000.cpp`) no longer
claims the 82574L. MOS itself has no project licence yet.

Tests: the `e1000e` test boot (`pc` machine, IDE disk, `-device e1000e`) runs every kernel
test with the 82574L as the only NIC; `e1000e_linux_driver` checks the PHY id read through
the upstream PHY code, the MAC from the NVM, a 1000 Mbps full-duplex link, DHCP, a gateway
ping, driver packet counters and interrupt delivery.

## Priorities for new drivers

1. ~~VirtIO block and network~~ (done).
2. ~~ATA bus-master DMA (PIIX IDE) and AHCI~~ (done; NCQ and multiple slots are future work).
3. ~~xHCI + USB hubs~~ (done); ~~USB mass storage~~ (done); ~~EHCI, hot-plug~~ (done); NVMe, I2C HID (laptop touchpads).
4. ~~Intel 82574L via Linux `e1000e`~~ (done); RTL8139 / RTL8169 and Intel I219 (the ich8lan path of the same e1000e code).
5. ~~UEFI GOP framebuffer (with a UEFI loader)~~ (done, see BOOT.md).
