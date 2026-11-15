// Intel 8254x (e1000) Ethernet driver — QEMU's default NIC (8086:100E).
// Hardware facts from the Intel 8254x Software Developer's Manual (registers, legacy
// descriptor formats); written for MOS, not derived from Linux source.
//   - 32 RX descriptors with 2 KiB buffers, 32 TX descriptors, legacy descriptor format
//   - interrupts: RXT0 (receive timer), LSC (link status); the net thread also polls
#include "net/net.h"
#include "drivers/pci.h"
#include "arch/x86_64/apic.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/cpu.h"
#include "core/log.h"
#include "core/spinlock.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace net {

enum : uint32_t {
    REG_CTRL = 0x0000, REG_STATUS = 0x0008, REG_EECD = 0x0010, REG_EERD = 0x0014,
    REG_ICR = 0x00C0, REG_IMS = 0x00D0, REG_IMC = 0x00D8,
    REG_RCTL = 0x0100, REG_TCTL = 0x0400, REG_TIPG = 0x0410,
    REG_RDBAL = 0x2800, REG_RDBAH = 0x2804, REG_RDLEN = 0x2808, REG_RDH = 0x2810, REG_RDT = 0x2818,
    REG_TDBAL = 0x3800, REG_TDBAH = 0x3804, REG_TDLEN = 0x3808, REG_TDH = 0x3810, REG_TDT = 0x3818,
    REG_MTA = 0x5200, REG_RAL = 0x5400, REG_RAH = 0x5404,
};
enum : uint32_t {
    CTRL_SLU = 1u << 6, CTRL_RST = 1u << 26,
    RCTL_EN = 1u << 1, RCTL_BAM = 1u << 15, RCTL_SECRC = 1u << 26, // 2048-byte buffers: BSIZE=00
    TCTL_EN = 1u << 1, TCTL_PSP = 1u << 3,
    ICR_TXDW = 1u << 0, ICR_LSC = 1u << 2, ICR_RXDMT0 = 1u << 4, ICR_RXO = 1u << 6, ICR_RXT0 = 1u << 7,
};

struct __attribute__((packed)) RxDesc {
    uint64_t addr;
    uint16_t length;
    uint16_t checksum;
    uint8_t status;
    uint8_t errors;
    uint16_t special;
};
struct __attribute__((packed)) TxDesc {
    uint64_t addr;
    uint16_t length;
    uint8_t cso;
    uint8_t cmd;
    uint8_t status;
    uint8_t css;
    uint16_t special;
};

static constexpr int NRX = 32, NTX = 32;
static constexpr size_t BUFSZ = 2048;

struct E1000 {
    volatile uint32_t* regs;
    RxDesc* rx;
    TxDesc* tx;
    uint64_t rx_buf_phys, tx_buf_phys;
    uint8_t* rx_buf;
    uint8_t* tx_buf;
    int rx_next, tx_next;
    kern::IrqSpinlock tx_lock;
    kern::IrqSpinlock rx_lock;
    NetIf nif;
};

static E1000 g_dev;

static inline uint32_t rd(uint32_t r) { return g_dev.regs[r / 4]; }
static inline void wr(uint32_t r, uint32_t v) { g_dev.regs[r / 4] = v; }

static int e1000_transmit(NetIf*, const void* frame, size_t len) {
    if (len > BUFSZ) return -MOS_EINVAL;
    kern::IrqLockGuard g(g_dev.tx_lock);
    int i = g_dev.tx_next;
    TxDesc& d = g_dev.tx[i];
    if (d.cmd && !(d.status & 1)) return -MOS_EAGAIN; // ring full: descriptor still owned by NIC
    memcpy(g_dev.tx_buf + i * BUFSZ, frame, len);
    d.addr = g_dev.tx_buf_phys + i * BUFSZ;
    d.length = (uint16_t)(len < 60 ? 60 : len);
    if (len < 60) memset(g_dev.tx_buf + i * BUFSZ + len, 0, 60 - len);
    d.cso = 0;
    d.status = 0;
    d.cmd = (1 << 0) | (1 << 1) | (1 << 3); // EOP | IFCS | RS
    g_dev.tx_next = (i + 1) % NTX;
    asm volatile("mfence" ::: "memory");
    wr(REG_TDT, (uint32_t)g_dev.tx_next);
    return 0;
}

// Drain completed RX descriptors into the stack (any context).
static void rx_poll() {
    kern::IrqLockGuard g(g_dev.rx_lock);
    for (int n = 0; n < NRX; n++) {
        int i = g_dev.rx_next;
        RxDesc& d = g_dev.rx[i];
        if (!(d.status & 1)) break; // DD
        if ((d.status & 2) && !d.errors) receive(&g_dev.nif, g_dev.rx_buf + i * BUFSZ, d.length);
        else g_dev.nif.rx_dropped++;
        d.status = 0;
        wr(REG_RDT, (uint32_t)i);
        g_dev.rx_next = (i + 1) % NRX;
    }
}

static void irq(arch::InterruptFrame*) {
    uint32_t icr = rd(REG_ICR); // reading clears
    if (icr & ICR_LSC) {
        g_dev.nif.up = rd(REG_STATUS) & 2;
        LOG("e1000", "link %s", g_dev.nif.up ? "up" : "down");
    }
    if (icr & (ICR_RXT0 | ICR_RXDMT0 | ICR_RXO)) rx_poll();
}

static void poll_hook() { rx_poll(); }

void e1000_poll() { if (g_dev.regs) poll_hook(); }

void e1000_init() {
    const dev::pci::Device* pd = dev::pci::find(0x8086, 0x100E);
    if (!pd) pd = dev::pci::find(0x8086, 0x10D3); // 82574L also speaks the legacy interface
    if (!pd) {
        LOG("e1000", "no device");
        return;
    }
    dev::pci::enable_bus_master(*pd);
    uint64_t mmio = dev::pci::bar_address(*pd, 0);
    g_dev.regs = (volatile uint32_t*)mm::map_mmio(mmio, 128 * 1024);
    wr(REG_IMC, 0xFFFFFFFF);
    wr(REG_CTRL, rd(REG_CTRL) | CTRL_RST);
    arch::udelay(10000);
    wr(REG_IMC, 0xFFFFFFFF);
    rd(REG_ICR);
    wr(REG_CTRL, rd(REG_CTRL) | CTRL_SLU);
    // MAC from the receive address registers (programmed from the EEPROM at reset)
    uint32_t ral = rd(REG_RAL), rah = rd(REG_RAH);
    for (int i = 0; i < 4; i++) g_dev.nif.mac[i] = (ral >> (i * 8)) & 0xFF;
    g_dev.nif.mac[4] = rah & 0xFF;
    g_dev.nif.mac[5] = (rah >> 8) & 0xFF;
    wr(REG_RAH, rah | (1u << 31)); // address valid
    for (int i = 0; i < 128; i++) wr(REG_MTA + i * 4, 0);

    // descriptor rings and buffers (physically contiguous, below 4 GiB not required)
    uint64_t rxr = mm::alloc_page(), txr = mm::alloc_page();
    g_dev.rx = mm::phys_to_virt<RxDesc>(rxr);
    g_dev.tx = mm::phys_to_virt<TxDesc>(txr);
    g_dev.rx_buf_phys = mm::alloc_pages(NRX * BUFSZ / mm::PAGE_SIZE);
    g_dev.tx_buf_phys = mm::alloc_pages(NTX * BUFSZ / mm::PAGE_SIZE);
    g_dev.rx_buf = mm::phys_to_virt<uint8_t>(g_dev.rx_buf_phys);
    g_dev.tx_buf = mm::phys_to_virt<uint8_t>(g_dev.tx_buf_phys);
    for (int i = 0; i < NRX; i++) g_dev.rx[i].addr = g_dev.rx_buf_phys + i * BUFSZ;
    wr(REG_RDBAL, (uint32_t)rxr);
    wr(REG_RDBAH, (uint32_t)(rxr >> 32));
    wr(REG_RDLEN, NRX * sizeof(RxDesc));
    wr(REG_RDH, 0);
    wr(REG_RDT, NRX - 1);
    wr(REG_RCTL, RCTL_EN | RCTL_BAM | RCTL_SECRC);
    wr(REG_TDBAL, (uint32_t)txr);
    wr(REG_TDBAH, (uint32_t)(txr >> 32));
    wr(REG_TDLEN, NTX * sizeof(TxDesc));
    wr(REG_TDH, 0);
    wr(REG_TDT, 0);
    wr(REG_TCTL, TCTL_EN | TCTL_PSP | (15u << 4) | (64u << 12));
    wr(REG_TIPG, 10 | (8 << 10) | (6 << 20));

    strlcpy(g_dev.nif.name, "eth0", sizeof g_dev.nif.name);
    g_dev.nif.transmit = e1000_transmit;
    g_dev.nif.priv = &g_dev;
    g_dev.nif.up = rd(REG_STATUS) & 2;
    // legacy INTx: the PCI interrupt line names the ISA IRQ; ACPI overrides give level/polarity
    if (pd->irq_line && pd->irq_line < 16) {
        arch::set_handler(arch::VEC_PCI_BASE, irq);
        arch::ioapic_route_isa(pd->irq_line, arch::VEC_PCI_BASE, 0);
    }
    wr(REG_IMS, ICR_LSC | ICR_RXT0 | ICR_RXDMT0 | ICR_RXO);
    LOG("e1000", "%02x:%02x:%02x:%02x:%02x:%02x, irq %u, link %s", g_dev.nif.mac[0], g_dev.nif.mac[1],
        g_dev.nif.mac[2], g_dev.nif.mac[3], g_dev.nif.mac[4], g_dev.nif.mac[5], pd->irq_line,
        g_dev.nif.up ? "up" : "down");
    register_netif(&g_dev.nif);
}

} // namespace net
