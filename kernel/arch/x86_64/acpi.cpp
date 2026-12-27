#include "arch/x86_64/acpi.h"
#include "arch/x86_64/cpu.h"
#include "mm/mm.h"
#include "core/log.h"
#include "arch/x86_64/apic.h"
#include "arch/x86_64/idt.h"
#include "sched/sched.h"
#include "sched/sync.h"
#include "core/kernel.h"
#include "mos_common.h"

namespace arch {

AcpiInfo g_acpi;

struct __attribute__((packed)) Rsdp {
    char sig[8];
    uint8_t checksum;
    char oem[6];
    uint8_t rev;
    uint32_t rsdt;
    uint32_t length;
    uint64_t xsdt;
    uint8_t ext_checksum;
    uint8_t reserved[3];
};

struct __attribute__((packed)) SdtHeader {
    char sig[4];
    uint32_t length;
    uint8_t rev;
    uint8_t checksum;
    char oem[6];
    char oem_table[8];
    uint32_t oem_rev;
    uint32_t creator;
    uint32_t creator_rev;
};

static Rsdp* g_rsdp;

static bool checksum_ok(const void* p, size_t n) {
    uint8_t s = 0;
    for (size_t i = 0; i < n; i++) s += ((const uint8_t*)p)[i];
    return s == 0;
}

static Rsdp* scan(uint64_t phys, uint64_t len) {
    for (uint64_t a = phys; a < phys + len; a += 16) {
        auto* r = mm::phys_to_virt<Rsdp>(a);
        if (!memcmp(r->sig, "RSD PTR ", 8) && checksum_ok(r, 20)) return r;
    }
    return nullptr;
}

void* acpi_find_table(const char sig[4]) { return acpi_find_table_n(sig, 0); }

void* acpi_find_table_n(const char sig[4], int want) {
    if (!g_rsdp) return nullptr;
    bool x = g_rsdp->rev >= 2 && g_rsdp->xsdt;
    auto* root = mm::phys_to_virt<SdtHeader>(x ? g_rsdp->xsdt : g_rsdp->rsdt);
    size_t n = (root->length - sizeof(SdtHeader)) / (x ? 8 : 4);
    uint8_t* ents = (uint8_t*)(root + 1);
    for (size_t i = 0; i < n; i++) {
        uint64_t pa = x ? *(uint64_t*)(ents + i * 8) : *(uint32_t*)(ents + i * 4);
        auto* h = mm::phys_to_virt<SdtHeader>(pa);
        if (!memcmp(h->sig, sig, 4) && want-- == 0) return h;
    }
    return nullptr;
}

static int g_cpus_ignored;
static void add_cpu(uint32_t apic_id) {
    for (int i = 0; i < g_acpi.cpu_count; i++)
        if (g_acpi.cpu_apic_ids[i] == apic_id) return;
    if (g_acpi.cpu_count < MAX_CPUS) g_acpi.cpu_apic_ids[g_acpi.cpu_count++] = apic_id;
    else g_cpus_ignored++;
}

void acpi_init() {
    if (kern::g_bootinfo.rsdp) { // UEFI: from the firmware's configuration table
        auto* r = mm::phys_to_virt<Rsdp>(kern::g_bootinfo.rsdp);
        if (!memcmp(r->sig, "RSD PTR ", 8) && checksum_ok(r, 20)) g_rsdp = r;
    }
    if (!g_rsdp) { // BIOS: EBDA, then 0xE0000-0xFFFFF
        uint64_t ebda = (uint64_t)(*mm::phys_to_virt<uint16_t>(0x40E)) << 4;
        g_rsdp = ebda ? scan(ebda, 1024) : nullptr;
    }
    if (!g_rsdp) g_rsdp = scan(0xE0000, 0x20000);
    g_acpi.lapic_phys = 0xFEE00000;
    g_acpi.ioapic_phys = 0xFEC00000;
    if (!g_rsdp) {
        LOG("acpi", "RSDP not found; assuming single CPU, default APIC addresses");
        g_acpi.cpu_count = 1;
        return;
    }
    g_acpi.found = true;
    auto* madt = (SdtHeader*)acpi_find_table("APIC");
    if (madt) {
        uint8_t* p = (uint8_t*)madt + sizeof(SdtHeader);
        g_acpi.lapic_phys = *(uint32_t*)p;
        p += 8; // lapic addr + flags
        uint8_t* end = (uint8_t*)madt + madt->length;
        while (p < end) {
            uint8_t type = p[0], len = p[1];
            if (len < 2) break;
            switch (type) {
            case 0: // processor local APIC
                if (*(uint32_t*)(p + 4) & 1) add_cpu(p[3]); // enabled (not just hot-pluggable)
                break;
            case 9: // processor local x2APIC (firmware lists CPUs here when IDs exceed 254)
                if (*(uint32_t*)(p + 8) & 1) add_cpu(*(uint32_t*)(p + 4));
                break;
            case 1: // IOAPIC: use the one that serves GSI 0 (the ISA interrupts)
                g_acpi.ioapic_count++;
                if (*(uint32_t*)(p + 8) == 0 || g_acpi.ioapic_count == 1) {
                    g_acpi.ioapic_phys = *(uint32_t*)(p + 4);
                    g_acpi.ioapic_gsi_base = *(uint32_t*)(p + 8);
                }
                break;
            case 2: // interrupt source override
                if (g_acpi.iso_count < 16) {
                    auto& o = g_acpi.iso[g_acpi.iso_count++];
                    o.source = p[3];
                    o.gsi = *(uint32_t*)(p + 4);
                    o.flags = *(uint16_t*)(p + 8);
                }
                break;
            case 5:
                g_acpi.lapic_phys = *(uint64_t*)(p + 4);
                break;
            }
            p += len;
        }
    }
    if (g_acpi.cpu_count == 0) g_acpi.cpu_count = 1;
    if (g_cpus_ignored) LOG("acpi", "%d CPU(s) not used: the kernel supports %d", g_cpus_ignored, MAX_CPUS);
    g_acpi.fadt_phys = 0;
    g_acpi.has_8042 = true;
    if (auto* fadt = (SdtHeader*)acpi_find_table("FACP")) {
        g_acpi.fadt_phys = mm::virt_to_phys_direct(fadt);
        uint8_t* f = (uint8_t*)fadt;
        uint32_t len = fadt->length;
        uint32_t flags = len >= 116 ? *(uint32_t*)(f + 112) : 0;
        uint32_t port = len >= 80 ? *(uint32_t*)(f + 76) : 0;
        if (len >= 220 && f[208] == 1 && *(uint64_t*)(f + 212)) port = (uint32_t)*(uint64_t*)(f + 212); // X_PM_TMR_BLK (I/O)
        if (port && port < 0x10000) {
            g_acpi.pm_timer_port = (uint16_t)port;
            g_acpi.pm_timer_32bit = flags & (1u << 8); // TMR_VAL_EXT
        }
        if (fadt->rev >= 3 && len >= 111) g_acpi.has_8042 = *(uint16_t*)(f + 109) & 2;
    }
    LOG("acpi", "rev %u, %d CPU(s), LAPIC %lx, %d IOAPIC(s) (ISA: %lx, GSI %u), %d override(s), PM timer %x%s",
        g_rsdp->rev, g_acpi.cpu_count, g_acpi.lapic_phys, g_acpi.ioapic_count, g_acpi.ioapic_phys,
        g_acpi.ioapic_gsi_base, g_acpi.iso_count, g_acpi.pm_timer_port, g_acpi.pm_timer_32bit ? " (32-bit)" : "");
}

// \_S5 sleep type from the DSDT: the AML is not interpreted, but the package
// "Name (_S5, Package () { a, b, ... })" has a fixed encoding that is easy to find.
static bool s5_sleep_type(uint8_t* typa, uint8_t* typb) {
    uint8_t* f = mm::phys_to_virt<uint8_t>(g_acpi.fadt_phys);
    uint32_t flen = ((SdtHeader*)f)->length;
    uint64_t dsdt = *(uint32_t*)(f + 40);
    if (flen >= 148 && *(uint64_t*)(f + 140)) dsdt = *(uint64_t*)(f + 140);
    if (!dsdt) return false;
    auto* h = mm::phys_to_virt<SdtHeader>(dsdt);
    if (memcmp(h->sig, "DSDT", 4)) return false;
    uint8_t* p = (uint8_t*)h;
    for (uint32_t i = sizeof(SdtHeader); i + 12 < h->length; i++) {
        if (memcmp(p + i, "_S5_", 4) || p[i + 4] != 0x12) continue; // NameString, PackageOp
        uint8_t* q = p + i + 5;
        q += ((q[0] >> 6) & 3) + 1;  // PkgLength
        q++;                         // NumElements
        uint8_t v[2];
        for (int k = 0; k < 2; k++) {
            if (*q == 0x0A) { v[k] = q[1]; q += 2; }          // BytePrefix
            else if (*q == 0x00 || *q == 0x01) v[k] = *q++;    // ZeroOp, OneOp
            else if (*q == 0xFF) { v[k] = 0xFF; q++; }         // OnesOp
            else v[k] = *q++;
        }
        *typa = v[0] & 7;
        *typb = v[1] & 7;
        return true;
    }
    return false;
}

void acpi_poweroff() {
    // S5: SLP_TYP from the DSDT's \_S5 package (0 on QEMU) | SLP_EN (bit 13) to PM1a/PM1b_CNT.
    if (g_acpi.fadt_phys) {
        uint8_t* f = mm::phys_to_virt<uint8_t>(g_acpi.fadt_phys);
        uint8_t ta = 0, tb = 0;
        if (!acpi_s5_type(&ta, &tb)) s5_sleep_type(&ta, &tb);
        uint32_t pm1a = *(uint32_t*)(f + 64), pm1b = *(uint32_t*)(f + 68);
        if (pm1b) outw((uint16_t)pm1b, (uint16_t)(tb << 10 | 1 << 13));
        if (pm1a) outw((uint16_t)pm1a, (uint16_t)(ta << 10 | 1 << 13));
    }
    outw(0x604, 0x2000); // QEMU q35/pc fallback
}

// ---------------------------------------------------------------- reset
static void pci_cfg_write8(uint32_t dev, uint32_t fn, uint32_t off, uint8_t v) {
    outl(0xCF8, 0x80000000u | dev << 11 | fn << 8 | (off & 0xFC));
    outb((uint16_t)(0xCFC + (off & 3)), v);
}

void acpi_reboot() {
    cli();
    if (g_acpi.fadt_phys) {
        uint8_t* f = mm::phys_to_virt<uint8_t>(g_acpi.fadt_phys);
        uint32_t len = ((SdtHeader*)f)->length;
        uint32_t flags = len >= 116 ? *(uint32_t*)(f + 112) : 0;
        if (len >= 129 && (flags & (1u << 10))) { // RESET_REG_SUP: generic address at 116, value at 128
            uint8_t space = f[116];
            uint64_t addr = *(uint64_t*)(f + 120);
            uint8_t val = f[128];
            if (space == 1 && addr && addr < 0x10000) {
                outb((uint16_t)addr, val);
            } else if (space == 2) { // PCI configuration space of bus 0
                pci_cfg_write8((uint32_t)(addr >> 32) & 0x1F, (uint32_t)(addr >> 16) & 7, (uint32_t)addr & 0xFF, val);
            } else if (space == 0 && addr) {
                if (auto* p = (volatile uint8_t*)mm::map_mmio(addr, 1)) *p = val;
            }
            udelay(50000);
        }
    }
    // 8042 keyboard controller: pulse the reset line
    for (int i = 0; i < 100000 && (inb(0x64) & 2); i++) io_wait();
    outb(0x64, 0xFE);
    udelay(50000);
    // PCI reset control register (hard reset)
    outb(0xCF9, 0x02);
    udelay(10);
    outb(0xCF9, 0x06);
    udelay(50000);
    // triple fault: an empty IDT and an exception
    struct __attribute__((packed)) { uint16_t limit; uint64_t base; } idtr = {0, 0};
    asm volatile("lidt %0; int3" ::"m"(idtr));
    for (;;) asm volatile("hlt");
}

// ---------------------------------------------------------------- power button (SCI)
static uint16_t g_pm1a_evt, g_pm1b_evt, g_pm1_evt_len; // status at base, enable at base + len/2
static sched::Semaphore g_button_sem;
static void (*g_on_press)();
static volatile bool g_pressed;

static constexpr uint16_t PWRBTN = 1u << 8;

struct Pm1Blocks {
    uint16_t b[2];
    const uint16_t* begin() const { return b; }
    const uint16_t* end() const { return b + 2; }
};
static Pm1Blocks pm1_evt_blocks() { return {{g_pm1a_evt, g_pm1b_evt}}; }

static void button_pressed() {
    if (!g_pressed) {
        g_pressed = true;
        g_button_sem.up();
    }
}

static void sci_irq(InterruptFrame*) {
    uint16_t hit = 0;
    for (uint16_t blk : pm1_evt_blocks()) {
        if (!blk) continue;
        uint16_t st = inw(blk);
        uint16_t en = inw((uint16_t)(blk + g_pm1_evt_len / 2));
        if (st & en) outw(blk, st & en); // write 1 to clear what is enabled
        hit |= st & en;
    }
    acpi_gpe_sci();
    if (hit & PWRBTN) button_pressed();
}

static void button_thread(void*) {
    g_button_sem.down();
    LOG("acpi", "power button pressed");
    if (g_on_press) g_on_press();
    for (;;) sched::sleep_ms(1000);
}

bool acpi_power_button_init(void (*on_press)()) {
    if (!g_acpi.fadt_phys) return false;
    uint8_t* f = mm::phys_to_virt<uint8_t>(g_acpi.fadt_phys);
    uint32_t len = ((SdtHeader*)f)->length;
    if (len < 116) return false;
    uint32_t flags = *(uint32_t*)(f + 112);
    bool method_button = flags & (1u << 4);       // PWR_BUTTON: a control-method button (a GPE's method)
    if (method_button && !acpi_aml_ready()) return false;
    uint16_t sci = *(uint16_t*)(f + 46);
    uint32_t smi_cmd = *(uint32_t*)(f + 48);
    uint8_t acpi_enable = f[52];
    uint32_t evt_a = *(uint32_t*)(f + 56), evt_b = *(uint32_t*)(f + 60);
    uint32_t cnt_a = *(uint32_t*)(f + 64);
    uint8_t evt_len = f[88];
    uint32_t gpe0 = *(uint32_t*)(f + 80);
    uint8_t gpe0_len = f[92];
    if (sci >= 16 || sci == 1 || sci == 4 || sci == 12) return false; // vectors 0x20+n are ISA IRQs
    if (!evt_a || evt_a >= 0x10000 || evt_len < 4 || !cnt_a || cnt_a >= 0x10000) return false;
    // ACPI mode: SCI_EN (PM1 control bit 0)
    if (!(inw((uint16_t)cnt_a) & 1)) {
        uint32_t a, b, c, d;
        cpuid(1, 0, a, b, c, d);
        bool hypervisor = c & (1u << 31);
        if (!hypervisor || !smi_cmd || !acpi_enable) {
            LOG("acpi", "firmware left the machine in legacy mode: power button not handled");
            return false;
        }
        outb((uint16_t)smi_cmd, acpi_enable);
        for (int i = 0; i < 300 && !(inw((uint16_t)cnt_a) & 1); i++) udelay(1000);
        if (!(inw((uint16_t)cnt_a) & 1)) {
            LOG("acpi", "could not switch to ACPI mode");
            return false;
        }
    }
    g_pm1a_evt = (uint16_t)evt_a;
    g_pm1b_evt = evt_b < 0x10000 ? (uint16_t)evt_b : 0;
    g_pm1_evt_len = evt_len;
    g_on_press = on_press;
    // Only the events someone answers may raise the SCI (a level-triggered SCI left asserted
    // would storm): the fixed power button and the general-purpose events with an AML method.
    acpi_set_button_handler(button_pressed);
    int gpes = gpe0 && gpe0 < 0x10000 && gpe0_len >= 2 ? acpi_gpe_init((uint16_t)gpe0, gpe0_len) : 0;
    for (uint16_t blk : pm1_evt_blocks()) {
        if (!blk) continue;
        outw((uint16_t)(blk + evt_len / 2), method_button ? 0 : PWRBTN);
        outw(blk, 0xFFFF);                                // clear stale status
    }
    sched::start(sched::create_kernel_thread("acpi-button", button_thread, nullptr));
    uint8_t vec = (uint8_t)(VEC_IRQ_BASE + sci);
    set_handler(vec, sci_irq);
    bool iso = false;
    for (int i = 0; i < g_acpi.iso_count; i++) iso |= g_acpi.iso[i].source == sci;
    if (iso) ioapic_route_isa((uint8_t)sci, vec, 0);
    else ioapic_route_gsi(sci, vec, 0, true, true); // the SCI's default: level-triggered, active low
    LOG("acpi", "power button enabled (SCI %u, %d general-purpose event(s))", sci, gpes);
    return true;
}

} // namespace arch
