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
| input (`drivers/input.h`) | `key(...)`, `mouse_relative/absolute(...)` | PS/2, USB HID (UHCI, xHCI) |
| network (`net/net.h`) | `NetIf::transmit`, optional `NetIf::poll`, `net::receive()` | e1000, virtio-net |
| display | framebuffer descriptor from the boot protocol | VBE (bootloader) |
| bus | `dev::pci` enumeration, BARs, bus mastering, capability list, shared INTx (`register_irq`) | PCI |
| VirtIO (`drivers/virtio.h`) | modern PCI transport, feature negotiation, split virtqueues | virtio-blk, virtio-net |

### VirtIO

`dev::virtio::Device` finds the vendor capabilities (common, notify, ISR, device
config), resets the device, negotiates features (`VIRTIO_F_VERSION_1` required) and
sets up split virtqueues in physically contiguous memory. MSI-X stays disabled, so
devices raise legacy INTx; the handler reads the ISR register (which acknowledges it),
and several devices may share one line through `dev::pci::register_irq`.

- **virtio-blk** registers `vda`, `vdb`, ... One request in flight per disk; data
  goes through a 64 KiB DMA bounce buffer; writes are followed by a FLUSH when the
  device offers it (the block cache is write-through). Completion: interrupt, short
  spin, 2 ms polling fallback. PCI disks are probed before the root mount, so MOS
  boots from a virtio disk (SeaBIOS loads stage 1/2 and the kernel through INT 13h).
- **virtio-net**: RX queue of 64 2 KiB buffers, TX queue of 64 single-descriptor
  requests (descriptor id = buffer slot); MAC and link status from device config;
  no offloads. The net thread polls every interface as an interrupt fallback.

### Disk controllers

| Driver | Devices | Notes |
|---|---|---|
| `ata.cpp` | legacy IDE channels → `hd0..hd3` | bus-master DMA (SFF-8038i/PIIX BMIDE in BAR4 of the PCI IDE function) when the controller and drive support it, else PIO; one 64 KiB bounce buffer per channel below 4 GiB (PRD regions must not cross 64 KiB); completion by polling the bus-master active bit (device interrupts stay masked with nIEN) |
| `ahci.cpp` | AHCI 1.x HBA (class 01.06.01, ABAR = BAR5) → `sda, sdb, ...` | ports with an active PHY and SATA signature; command list + received-FIS + one command table per port; slot 0 only; READ/WRITE DMA EXT with one PRD over a 64 KiB bounce buffer; FLUSH CACHE EXT after writes; port interrupts on shared INTx with polling fallback; error recovery restarts the port's command engine. ATAPI and port multipliers are not supported |
| `virtio_blk.cpp` | virtio-blk → `vda, ...` | see above |

All disk drivers are probed after PCI enumeration and before the root mount; the first
partition of type 0x4D on any of them becomes `/`. Tested machines: QEMU `pc` with IDE,
virtio-blk or a PCI AHCI controller, and QEMU `q35` (ICH9 built-in AHCI).

## USB (`kernel/drivers/usb/`)

- **Core** (`core.cpp`): host-controller-independent enumeration (device and
  configuration descriptors, SET_CONFIGURATION), the HID class driver (boot keyboard,
  boot mouse, absolute tablet; one polling thread, 8 ms) and the **hub class driver**:
  hub descriptor (USB 2 `0x29` / SuperSpeed `0x2A`), port power, GET_STATUS, port reset
  and C_PORT_* acknowledgement, speed detection, then the new device is attached through
  its controller like a root-port device. Up to 5 hub tiers. Hot-plug is not handled.
- **UHCI** (`uhci.cpp`): control transfers on one queue head, one periodic queue head per
  interrupt pipe; devices behind (full-speed) hubs need nothing special (the LS bit
  makes the controller send the low-speed preamble).
- **xHCI** (`xhci.cpp`, xHCI 1.2): BIOS hand-off, reset, DCBAA (with scratchpad buffers
  if requested), command ring, one event-ring segment (polled), 32- or 64-byte contexts.
  Devices: Enable Slot → Address Device (slot context with route string, speed, root
  port, and TT hub/port for low/full-speed devices behind high-speed hubs) → endpoint-0
  packet size from the first 8 descriptor bytes (Evaluate Context if it differs) →
  Configure Endpoint for interrupt-IN pipes (interval converted to 2^n × 125 µs).
  Hubs get the Hub flag and port count in their slot context. USB2 root ports are reset
  by the driver, USB3 ports enable themselves after link training.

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
   so the licensing boundary stays visible (none exists yet).
6. Verify against the hardware datasheet, not only the Linux source.
7. Add a driver-specific test (enumeration, loopback or data-path test in QEMU).

A thin compatibility header (`linuxcompat.h`) mapping the most common helpers
is justified once two or more translated drivers need the same mappings; MOS
will not implement the Linux driver API wholesale.

The existing drivers (ATA, AHCI, e1000, UHCI, xHCI, USB hubs, PS/2, VirtIO) were written from the hardware
specifications and contain no Linux code.

## Priorities for new drivers

1. ~~VirtIO block and network~~ (done).
2. ~~ATA bus-master DMA (PIIX IDE) and AHCI~~ (done; NCQ and multiple slots are future work).
3. ~~xHCI + USB hubs~~ (done); EHCI, USB mass storage, hot-plug.
4. RTL8139 / RTL8169 and Intel I219 (common real NICs; Linux `r8169`/`e1000e` as references).
5. ~~UEFI GOP framebuffer (with a UEFI loader)~~ (done, see BOOT.md).
