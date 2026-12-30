// ARM Generic Interrupt Controller v2 (QEMU virt with gic-version=2, GIC-400).
#include "arch/arm/platform.h"
#include "arch/arm/fdt.h"
#include "arch/arch.h"
#include "core/log.h"
#include "mm/mm.h"

namespace arch {

namespace {

volatile uint32_t* g_gicd;
volatile uint32_t* g_gicc;
uint8_t g_cpu_mask[MAX_CPUS];   // GIC CPU interface bit of each kernel CPU
int g_lines;

enum : uint32_t {
    GICD_CTLR = 0x000, GICD_TYPER = 0x004, GICD_ISENABLER = 0x100, GICD_ICENABLER = 0x180,
    GICD_ISPENDR = 0x200, GICD_ICPENDR = 0x280, GICD_IPRIORITYR = 0x400, GICD_ITARGETSR = 0x800, GICD_ICFGR = 0xC00,
    GICD_SGIR = 0xF00,
    GICC_CTLR = 0x000, GICC_PMR = 0x004, GICC_BPR = 0x008, GICC_IAR = 0x00C, GICC_EOIR = 0x010,
};

inline uint32_t rd(volatile uint32_t* b, uint32_t off) { return b[off / 4]; }
inline void wr(volatile uint32_t* b, uint32_t off, uint32_t v) { b[off / 4] = v; }
inline void wr8(volatile uint32_t* b, uint32_t off, uint8_t v) { ((volatile uint8_t*)b)[off] = v; }
inline uint8_t rd8(volatile uint32_t* b, uint32_t off) { return ((volatile uint8_t*)b)[off]; }

void gic_init_cpu(int cpu) {
    // This CPU's interface number: the banked ITARGETSR of a private interrupt names it.
    uint8_t mask = 0;
    for (int i = 0; i < 32 && !mask; i++) mask = rd8(g_gicd, GICD_ITARGETSR + i);
    g_cpu_mask[cpu] = mask ? mask : (uint8_t)(1u << cpu);
    wr(g_gicd, GICD_ICENABLER, 0xFFFF0000u);     // PPIs off until asked for; SGIs stay usable
    wr(g_gicd, GICD_ISENABLER, 0x0000FFFFu);
    for (int i = 0; i < 32; i += 4) wr(g_gicd, GICD_IPRIORITYR + i, 0xA0A0A0A0u);
    wr(g_gicc, GICC_PMR, 0xF0);
    wr(g_gicc, GICC_BPR, 0);
    wr(g_gicc, GICC_CTLR, 1);
}

uint32_t gic_ack() { return rd(g_gicc, GICC_IAR); }
int gic_irq_of(uint32_t ack) {
    uint32_t id = ack & 0x3FF;
    return id >= 1020 ? -1 : (int)id;
}
void gic_eoi(uint32_t ack) { wr(g_gicc, GICC_EOIR, ack); }

void gic_enable(int irq) {
    if (irq < 0 || irq >= g_lines) return;
    if (irq >= 32) {
        wr8(g_gicd, GICD_IPRIORITYR + irq, 0xA0);
        wr8(g_gicd, GICD_ITARGETSR + irq, g_cpu_mask[0]);   // SPIs go to the boot CPU
    }
    wr(g_gicd, GICD_ISENABLER + (irq / 32) * 4, 1u << (irq % 32));
}

void gic_send_ipi(int cpu, int irq) {
    asm volatile("dsb ishst" ::: "memory");
    wr(g_gicd, GICD_SGIR, ((uint32_t)g_cpu_mask[cpu] << 16) | (irq & 15));
}

const IrqChip k_gic = {"GICv2", gic_init_cpu, gic_ack, gic_irq_of, gic_eoi, gic_enable, gic_send_ipi};

} // namespace

void gic_set_edge(int irq, bool edge) {
    if (!g_gicd || irq < 16 || irq >= g_lines) return;   // PPIs: programmable on some GICs (QGIC)
    uint32_t off = GICD_ICFGR + (irq / 16) * 4, bit = 2u << ((irq % 16) * 2);
    uint32_t v = rd(g_gicd, off);
    wr(g_gicd, off, edge ? v | bit : v & ~bit);
}

bool gic_pending(int irq) {
    if (!g_gicd || irq < 0 || irq >= g_lines) return false;
    return rd(g_gicd, GICD_ISPENDR + (irq / 32) * 4) & (1u << (irq % 32));
}

// GICv2m MSI frame ("arm,gic-v2m-frame", QEMU virt): a device's MSI write of an SPI number to
// MSI_SETSPI_NS raises that SPI; MSI_TYPER gives the frame's block of SPIs.
bool gicv2m_frame(uint64_t* setspi_phys, int* spi_base, int* count) {
    fdt::Node n;
    uint64_t base, size;
    if (!g_gicd || !fdt::find_compatible("arm,gic-v2m-frame", 0, &n) || !fdt::reg(n, 0, &base, &size)) return false;
    static volatile uint32_t* frame;
    if (!frame) frame = (volatile uint32_t*)mm::map_mmio(base, 0x1000);
    uint32_t typer = frame[0x008 / 4];
    *spi_base = (int)((typer >> 16) & 0x3FF);
    *count = (int)(typer & 0x3FF);
    *setspi_phys = base + 0x040;
    return *count > 0 && *spi_base >= 32;
}

bool gic_probe() {
    static const char* const compat[] = {"arm,gic-400", "arm,cortex-a15-gic", "arm,cortex-a9-gic", nullptr};
    fdt::Node n;
    bool found = false;
    for (int i = 0; compat[i] && !found; i++) found = fdt::find_compatible(compat[i], 0, &n);
    if (!found) return false;
    uint64_t dbase, dsize, cbase, csize;
    if (!fdt::reg(n, 0, &dbase, &dsize) || !fdt::reg(n, 1, &cbase, &csize)) return false;
    g_gicd = (volatile uint32_t*)mm::map_mmio(dbase, 0x1000);
    g_gicc = (volatile uint32_t*)mm::map_mmio(cbase, 0x2000);
    g_lines = (int)(((rd(g_gicd, GICD_TYPER) & 0x1F) + 1) * 32);
    if (g_lines > MAX_IRQS) g_lines = MAX_IRQS;

    wr(g_gicd, GICD_CTLR, 0);
    for (int i = 32; i < g_lines; i += 32) {
        wr(g_gicd, GICD_ICENABLER + i / 8, 0xFFFFFFFFu);
        wr(g_gicd, GICD_ICPENDR + i / 8, 0xFFFFFFFFu);
    }
    for (int i = 32; i < g_lines; i += 16) wr(g_gicd, GICD_ICFGR + i / 4, 0);   // level-triggered
    wr(g_gicd, GICD_CTLR, 1);
    g_irqchip = &k_gic;
    gic_init_cpu(0);
    LOG("irq", "GICv2 at %lx/%lx, %d lines", dbase, cbase, g_lines);
    return true;
}

} // namespace arch
