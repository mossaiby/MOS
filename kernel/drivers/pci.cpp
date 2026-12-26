#include "drivers/pci.h"
#include "drivers/pci_host.h"
#include "arch/arch.h"
#include "core/log.h"
#include "core/spinlock.h"
#include "mm/mm.h"

namespace dev::pci {

static Device g_devs[64];
static int g_n;

uint32_t read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) { return arch::pci_cfg_read32(bus, slot, func, off); }

void write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint32_t v) {
    arch::pci_cfg_write32(bus, slot, func, off, v);
}

uint16_t read16(const Device& d, uint8_t off) {
    return (uint16_t)(read32(d.bus, d.slot, d.func, off) >> ((off & 2) * 8));
}

void write16(const Device& d, uint8_t off, uint16_t v) {
    uint32_t old = read32(d.bus, d.slot, d.func, off);
    int sh = (off & 2) * 8;
    old = (old & ~(0xFFFFu << sh)) | ((uint32_t)v << sh);
    write32(d.bus, d.slot, d.func, off, old);
}

static void probe(uint8_t bus, uint8_t slot, uint8_t func) {
    uint32_t id = read32(bus, slot, func, 0);
    if ((id & 0xFFFF) == 0xFFFF || g_n >= 64) return;
    arch::pci_host_setup(bus, slot, func);
    Device& d = g_devs[g_n++];
    d.bus = bus;
    d.slot = slot;
    d.func = func;
    d.vendor = id & 0xFFFF;
    d.device = id >> 16;
    uint32_t cls = read32(bus, slot, func, 8);
    d.class_code = cls >> 24;
    d.subclass = (cls >> 16) & 0xFF;
    d.prog_if = (cls >> 8) & 0xFF;
    uint32_t intr = read32(bus, slot, func, 0x3C);
    d.irq_line = intr & 0xFF;
    d.irq_pin = (intr >> 8) & 0xFF;
    d.irq = (int16_t)(d.irq_pin ? arch::pci_intx_irq(bus, slot, func, d.irq_line, d.irq_pin) : -1);
    for (int i = 0; i < 6; i++) d.bar[i] = read32(bus, slot, func, 0x10 + i * 4);
    LOG("pci", "%02x:%02x.%u %04x:%04x class %02x.%02x.%02x irq %d", bus, slot, func, d.vendor, d.device,
        d.class_code, d.subclass, d.prog_if, d.irq);
}

void enumerate() {
    static bool done;
    if (done) return;
    done = true;
    int buses = arch::pci_host_init();
    for (int bus = 0; bus < buses; bus++)
        for (int slot = 0; slot < 32; slot++) {
            uint32_t id = read32(bus, slot, 0, 0);
            if ((id & 0xFFFF) == 0xFFFF) continue;
            bool multi = (read32(bus, slot, 0, 0x0C) >> 16) & 0x80;
            for (int f = 0; f < (multi ? 8 : 1); f++) probe(bus, slot, f);
        }
}

int count() { return g_n; }
const Device* get(int i) { return i < g_n ? &g_devs[i] : nullptr; }

const Device* find(uint16_t vendor, uint16_t device) {
    for (int i = 0; i < g_n; i++)
        if (g_devs[i].vendor == vendor && g_devs[i].device == device) return &g_devs[i];
    return nullptr;
}

const Device* find_class(uint8_t cls, uint8_t sub, uint8_t prog_if) {
    for (int i = 0; i < g_n; i++)
        if (g_devs[i].class_code == cls && g_devs[i].subclass == sub && g_devs[i].prog_if == prog_if) return &g_devs[i];
    return nullptr;
}

void enable_bus_master(const Device& d) {
    write16(d, 0x04, read16(d, 0x04) | 0x0006); // memory space + bus master
}

uint64_t bar_address(const Device& d, int i) {
    uint32_t b = d.bar[i];
    if (b & 1) return b & ~3u; // I/O BAR
    uint64_t a = b & ~0xFu;
    if (((b >> 1) & 3) == 2 && i < 5) a |= (uint64_t)d.bar[i + 1] << 32;
    return a;
}

uint8_t read8(const Device& d, uint8_t off) {
    return (uint8_t)(read32(d.bus, d.slot, d.func, off) >> ((off & 3) * 8));
}

uint32_t read32(const Device& d, uint8_t off) { return read32(d.bus, d.slot, d.func, off); }

uint8_t find_capability(const Device& d, uint8_t id, uint8_t start) {
    if (!(read16(d, 0x06) & 0x10)) return 0; // status: capabilities list present
    uint8_t p = start ? read8(d, start + 1) : (uint8_t)(read8(d, 0x34) & 0xFC);
    for (int guard = 0; p && guard < 48; guard++) {
        if (read8(d, p) == id) return p;
        p = read8(d, p + 1) & 0xFC;
    }
    return 0;
}

void set_power_d0(const Device& d) {
    uint8_t pm = find_capability(d, 0x01);
    if (!pm) return;
    uint16_t csr = read16(d, pm + 4);
    if ((csr & 3) == 0) return;
    write16(d, pm + 4, (uint16_t)(csr & ~3u)); // D0 (the BARs survive D1/D2/D3hot)
    arch::udelay(10000);                      // D3hot -> D0 recovery time
    LOG("pci", "%02x:%02x.%u: woken from D%u", d.bus, d.slot, d.func, csr & 3);
}

// INTx: devices share interrupts; each interrupt has a small handler chain, and every handler
// checks its own device's interrupt status.
struct IrqSlot {
    IrqHandler h;
    void* ctx;
};
static constexpr int MAX_SHARED = 6, MAX_LINES = 16;
struct Line {
    int irq;
    IrqSlot slots[MAX_SHARED];
};
static Line g_lines[MAX_LINES];
static int g_nlines;
static kern::IrqSpinlock g_irq_lock;

static void line_dispatch(void* p) {
    Line* l = static_cast<Line*>(p);
    for (int i = 0; i < MAX_SHARED; i++) {
        IrqSlot s = l->slots[i];
        if (s.h) s.h(s.ctx);
    }
}

bool register_irq(const Device& d, IrqHandler h, void* ctx) {
    if (d.irq < 0) return false;
    Line* l = nullptr;
    bool fresh = false;
    {
        kern::IrqLockGuard g(g_irq_lock);
        for (int i = 0; i < g_nlines && !l; i++)
            if (g_lines[i].irq == d.irq) l = &g_lines[i];
        if (!l) {
            if (g_nlines >= MAX_LINES) return false;
            l = &g_lines[g_nlines++];
            l->irq = d.irq;
            fresh = true;
        }
        int slot = -1;
        for (int i = 0; i < MAX_SHARED; i++)
            if (!l->slots[i].h) { slot = i; break; }
        if (slot < 0) return false;
        l->slots[slot].ctx = ctx;
        __atomic_store_n(&l->slots[slot].h, h, __ATOMIC_RELEASE);
    }
    return !fresh || arch::pci_intx_attach(d.irq, line_dispatch, l);
}

// ---- MSI: one message per device, edge-triggered, delivered to the boot CPU.
static int g_msi_used;

static void cfg_write32(const Device& d, uint8_t off, uint32_t v) { write32(d.bus, d.slot, d.func, off, v); }

bool register_msi(const Device& d, IrqHandler h, void* ctx) {
    uint8_t cap = find_capability(d, 0x05);
    if (!cap) return false;
    int n;
    {
        kern::IrqLockGuard g(g_irq_lock);
        if (g_msi_used >= arch::pci_msi_max()) return false;
        n = g_msi_used++;
    }
    uint64_t addr;
    uint32_t data;
    if (!arch::pci_msi_alloc(n, h, ctx, &addr, &data)) return false;
    uint16_t ctl = read16(d, cap + 2);
    bool is64 = ctl & 0x80;
    if (!is64 && (addr >> 32)) return false;
    cfg_write32(d, cap + 4, (uint32_t)addr);
    if (is64) cfg_write32(d, cap + 8, (uint32_t)(addr >> 32));
    write16(d, (uint8_t)(cap + (is64 ? 0x0C : 0x08)), (uint16_t)data);
    write16(d, cap + 2, (uint16_t)((ctl & ~0x70) | 1));      // one message, enable
    write16(d, 0x04, read16(d, 0x04) | (1u << 10));          // INTx disable
    LOG("pci", "%02x:%02x.%u: MSI %#x", d.bus, d.slot, d.func, data);
    return true;
}

// ---- MSI-X: the vector table lives in a memory BAR. MOS uses one vector (table entry 0) per
// device, so every interrupt source of the function (all NVMe queues, all virtqueues) shares
// it; the other entries stay masked.
static int g_msix_devices;

int msix_vectors(const Device& d) {
    uint8_t cap = find_capability(d, 0x11);
    return cap ? (read16(d, cap + 2) & 0x7FF) + 1 : 0;
}

bool register_msix(const Device& d, IrqHandler h, void* ctx) {
    uint8_t cap = find_capability(d, 0x11);
    if (!cap) return false;
    uint16_t ctl = read16(d, cap + 2);
    uint32_t table = read32(d, (uint8_t)(cap + 4));
    int bir = table & 7, entries = (ctl & 0x7FF) + 1;
    if (bir > 5 || (d.bar[bir] & 1)) return false;   // must be a memory BAR
    uint64_t base = bar_address(d, bir);
    if (!base) return false;
    auto* t = (volatile uint32_t*)mm::map_mmio(base + (table & ~7u), (uint64_t)entries * 16);
    if (!t) return false;
    int n;
    {
        kern::IrqLockGuard g(g_irq_lock);
        if (g_msi_used >= arch::pci_msi_max()) return false;
        n = g_msi_used++;
    }
    uint64_t addr;
    uint32_t data;
    if (!arch::pci_msi_alloc(n, h, ctx, &addr, &data)) return false;
    uint8_t msi = find_capability(d, 0x05);
    if (msi) write16(d, msi + 2, (uint16_t)(read16(d, msi + 2) & ~1u));   // MSI off
    write16(d, cap + 2, (uint16_t)(ctl | 0xC000));          // enable, function masked
    for (int i = 0; i < entries; i++) t[i * 4 + 3] = 1;     // mask every vector
    t[0] = (uint32_t)addr;
    t[1] = (uint32_t)(addr >> 32);
    t[2] = data;
    t[3] = 0;                                               // entry 0 unmasked
    (void)t[3];
    write16(d, cap + 2, (uint16_t)((ctl | 0x8000) & ~0x4000));   // enable, unmask the function
    write16(d, 0x04, read16(d, 0x04) | (1u << 10));          // INTx disable
    __atomic_add_fetch(&g_msix_devices, 1, __ATOMIC_RELAXED);
    LOG("pci", "%02x:%02x.%u: MSI-X %#x (%d-entry table in BAR %d)", d.bus, d.slot, d.func, data, entries, bir);
    return true;
}

bool register_irq_msi(const Device& d, IrqHandler h, void* ctx) {
    return register_msix(d, h, ctx) || register_msi(d, h, ctx) || register_irq(d, h, ctx);
}

int msi_count() { return g_msi_used; }
int msix_count() { return g_msix_devices; }

} // namespace dev::pci
