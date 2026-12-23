#include "arch/x86_64/acpi.h"
#include "arch/x86_64/cpu.h"
#include "mm/mm.h"
#include "core/log.h"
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

void* acpi_find_table(const char sig[4]) {
    if (!g_rsdp) return nullptr;
    bool x = g_rsdp->rev >= 2 && g_rsdp->xsdt;
    auto* root = mm::phys_to_virt<SdtHeader>(x ? g_rsdp->xsdt : g_rsdp->rsdt);
    size_t n = (root->length - sizeof(SdtHeader)) / (x ? 8 : 4);
    uint8_t* ents = (uint8_t*)(root + 1);
    for (size_t i = 0; i < n; i++) {
        uint64_t pa = x ? *(uint64_t*)(ents + i * 8) : *(uint32_t*)(ents + i * 4);
        auto* h = mm::phys_to_virt<SdtHeader>(pa);
        if (!memcmp(h->sig, sig, 4)) return h;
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
        s5_sleep_type(&ta, &tb);
        uint32_t pm1a = *(uint32_t*)(f + 64), pm1b = *(uint32_t*)(f + 68);
        if (pm1b) outw((uint16_t)pm1b, (uint16_t)(tb << 10 | 1 << 13));
        if (pm1a) outw((uint16_t)pm1a, (uint16_t)(ta << 10 | 1 << 13));
    }
    outw(0x604, 0x2000); // QEMU q35/pc fallback
}

} // namespace arch
