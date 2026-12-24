// Generic ECAM PCI(e) host bridge ("pci-host-ecam-generic": QEMU virt). Nothing runs before
// the kernel that would set the bus up, so MOS assigns the BARs itself from the host's "ranges"
// windows, routes INTx through the "interrupt-map" to GIC SPIs, and takes MSIs through the
// GICv2m frame. PCI bus addresses equal CPU physical addresses (no IOMMU, dma-coherent).
#include "drivers/pci_host.h"
#include "arch/arch.h"
#include "arch/aarch64/fdt.h"
#include "arch/aarch64/platform.h"
#include "core/log.h"
#include "mm/mm.h"

namespace arch {

volatile uint8_t* g_pci_io;     // the I/O space window: port p is at g_pci_io + p
uint32_t g_pci_io_size;

namespace {

fdt::Node g_host;
uint64_t g_ecam_phys;
volatile uint8_t* g_bus0;       // configuration space of the root bus (1 MiB)
uint8_t g_first_bus;
uint64_t g_mem_next, g_mem_end; // 32-bit memory window (CPU address = bus address)
uint64_t g_mem64_next, g_mem64_end;
uint32_t g_io_next, g_io_end;
uint64_t g_msi_addr;
int g_msi_base, g_msi_count;

volatile uint32_t* cfg(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
    if (!g_bus0 || bus != g_first_bus || slot >= 32 || func >= 8) return nullptr;
    return (volatile uint32_t*)(g_bus0 + ((uint32_t)slot << 15 | (uint32_t)func << 12 | (off & 0xFC)));
}

uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

void parse_ranges() {
    uint32_t len, pac = g_host.depth > 0 ? g_host.ac[g_host.depth - 1] : 2;   // parent #address-cells
    const uint8_t* r = (const uint8_t*)fdt::prop(g_host, "ranges", &len);
    uint32_t entry = (3 + pac + 2) * 4;          // child (3) + parent + size (2)
    for (uint32_t off = 0; r && off + entry <= len; off += entry) {
        uint32_t hi = fdt::be32(r + off);
        uint64_t pci = fdt::cells(r + off + 4, 2);
        uint64_t cpu = fdt::cells(r + off + 12, (int)pac);
        uint64_t size = fdt::cells(r + off + 12 + pac * 4, 2);
        switch ((hi >> 24) & 3) {
        case 1:   // I/O space: ports from 0x1000 (below is legacy ISA)
            g_pci_io = (volatile uint8_t*)mm::map_mmio(cpu, size);
            g_pci_io_size = (uint32_t)size;
            g_io_next = (uint32_t)pci + 0x1000;
            g_io_end = (uint32_t)(pci + size);
            break;
        case 2:   // 32-bit memory
            if (pci != cpu) break;   // MOS assumes identity translation
            g_mem_next = cpu;
            g_mem_end = cpu + size;
            break;
        case 3:   // 64-bit memory
            if (pci != cpu) break;
            g_mem64_next = cpu;
            g_mem64_end = cpu + size;
            break;
        }
    }
}

uint64_t alloc(uint64_t& next, uint64_t end, uint64_t size) {
    uint64_t a = align_up(next, size);
    if (!size || a + size > end) return 0;
    next = a + size;
    return a;
}

} // namespace

int pci_host_init() {
    if (!fdt::find_compatible("pci-host-ecam-generic", 0, &g_host) || !fdt::okay(g_host)) return 0;
    uint64_t size;
    if (!fdt::reg(g_host, 0, &g_ecam_phys, &size) || size < (1u << 20)) return 0;
    uint32_t len;
    const uint8_t* br = (const uint8_t*)fdt::prop(g_host, "bus-range", &len);
    g_first_bus = br && len >= 8 ? (uint8_t)fdt::be32(br) : 0;
    g_bus0 = (volatile uint8_t*)mm::map_mmio(g_ecam_phys, 1u << 20);
    parse_ranges();
    if (!gicv2m_frame(&g_msi_addr, &g_msi_base, &g_msi_count)) g_msi_count = 0;
    LOG("pci", "ECAM at %lx, memory %lx-%lx, I/O %u bytes, %d MSI SPIs from %d", g_ecam_phys, g_mem_next, g_mem_end,
        g_pci_io_size, g_msi_count, g_msi_base);
    return 1;   // the root bus: MOS does not number bridges
}

uint32_t pci_cfg_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
    volatile uint32_t* p = cfg(bus, slot, func, off);
    return p ? *p : 0xFFFFFFFFu;
}

void pci_cfg_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint32_t v) {
    if (volatile uint32_t* p = cfg(bus, slot, func, off)) *p = v;
}

// Size every BAR (write all ones, read back the mask) and place it, naturally aligned, in
// the matching window; then enable I/O and memory decoding. Bus mastering stays off until a
// driver asks for it.
void pci_host_setup(uint8_t bus, uint8_t slot, uint8_t func) {
    if ((pci_cfg_read32(bus, slot, func, 0x0C) >> 16 & 0x7F) != 0) return;   // bridges: not configured
    uint32_t cmd = pci_cfg_read32(bus, slot, func, 0x04);
    pci_cfg_write32(bus, slot, func, 0x04, cmd & ~3u);    // decoding off while BARs move
    uint16_t enable = 0;
    for (int i = 0; i < 6; i++) {
        uint8_t off = (uint8_t)(0x10 + i * 4);
        pci_cfg_write32(bus, slot, func, off, 0xFFFFFFFFu);
        uint32_t mask = pci_cfg_read32(bus, slot, func, off);
        if (!mask) continue;                               // not implemented
        if (mask & 1) {                                    // I/O BAR
            uint64_t sz = (~(mask & ~3u) + 1) & 0xFFFF;
            uint64_t next = g_io_next;
            uint64_t a = alloc(next, g_io_end, sz);
            g_io_next = (uint32_t)next;
            pci_cfg_write32(bus, slot, func, off, (uint32_t)a);
            if (a) enable |= 1;
            continue;
        }
        bool is64 = ((mask >> 1) & 3) == 2 && i < 5;
        uint64_t full = mask & ~0xFull;
        if (is64) {
            pci_cfg_write32(bus, slot, func, (uint8_t)(off + 4), 0xFFFFFFFFu);
            full |= (uint64_t)pci_cfg_read32(bus, slot, func, (uint8_t)(off + 4)) << 32;
        } else {
            full |= 0xFFFFFFFF00000000ull;
        }
        uint64_t sz = ~full + 1;
        uint64_t a = alloc(g_mem_next, g_mem_end, sz);   // below 4 GiB when it fits
        if (!a && is64) a = alloc(g_mem64_next, g_mem64_end, sz);
        pci_cfg_write32(bus, slot, func, off, (uint32_t)a);
        if (is64) pci_cfg_write32(bus, slot, func, (uint8_t)(off + 4), (uint32_t)(a >> 32));
        if (a) enable |= 2;
        else LOG("pci", "%02x:%02x.%u BAR%d: no room for %lu bytes", bus, slot, func, i, sz);
        if (is64) i++;
    }
    pci_cfg_write32(bus, slot, func, 0x30, 0);              // expansion ROM off
    pci_cfg_write32(bus, slot, func, 0x04, (cmd & ~3u) | enable);
    uint32_t intr = pci_cfg_read32(bus, slot, func, 0x3C);
    int irq = pci_intx_irq(bus, slot, func, 0, (uint8_t)(intr >> 8));
    if (irq >= 0) pci_cfg_write32(bus, slot, func, 0x3C, (intr & ~0xFFu) | (uint8_t)irq);   // informational
}

// interrupt-map: (child unit address, pin) masked by interrupt-map-mask -> parent specifier.
int pci_intx_irq(uint8_t bus, uint8_t slot, uint8_t func, uint8_t, uint8_t pin) {
    if (!pin || pin > 4) return -1;
    uint32_t mlen, len;
    const uint8_t* mask = (const uint8_t*)fdt::prop(g_host, "interrupt-map-mask", &mlen);
    const uint8_t* map = (const uint8_t*)fdt::prop(g_host, "interrupt-map", &len);
    if (!map || !mask || mlen < 16) return -1;
    uint32_t key[4] = {(uint32_t)bus << 16 | (uint32_t)slot << 11 | (uint32_t)func << 8, 0, 0, pin};
    for (int i = 0; i < 4; i++) key[i] &= fdt::be32(mask + 4 * i);
    for (uint32_t off = 0; off + 20 <= len;) {
        const uint8_t* e = map + off;
        fdt::Node parent;
        uint32_t pac = 0, pic = 3;
        if (!fdt::find_phandle(fdt::be32(e + 16), &parent)) return -1;
        fdt::prop_u32(parent, "#address-cells", &pac);
        fdt::prop_u32(parent, "#interrupt-cells", &pic);
        const uint8_t* spec = e + 20 + 4 * pac;
        bool match = true;
        for (int i = 0; i < 4; i++) match = match && fdt::be32(e + 4 * i) == key[i];
        if (match && pic >= 2) {
            uint32_t type = fdt::be32(spec), num = fdt::be32(spec + 4);
            return type == 0 ? (int)num + 32 : type == 1 ? (int)num + 16 : -1;   // GIC SPI / PPI
        }
        off += 20 + 4 * (pac + pic);
    }
    return -1;
}

bool pci_intx_attach(int irq, void (*fn)(void*), void* ctx) { return request_irq(irq, fn, ctx); }

bool pci_msi_alloc(int n, void (*fn)(void*), void* ctx, uint64_t* addr, uint32_t* data) {
    if (n < 0 || n >= g_msi_count) return false;
    int spi = g_msi_base + n;
    gic_set_edge(spi, true);
    if (!request_irq(spi, fn, ctx)) return false;
    *addr = g_msi_addr;
    *data = (uint32_t)spi;
    return true;
}

int pci_msi_max() { return g_msi_count; }

} // namespace arch
