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
                if ((*(uint32_t*)(p + 4) & 3) && g_acpi.cpu_count < MAX_CPUS)
                    g_acpi.cpu_apic_ids[g_acpi.cpu_count++] = p[3];
                break;
            case 1: // IOAPIC (use the first one)
                if (!g_acpi.ioapic_gsi_base && g_acpi.ioapic_phys == 0xFEC00000) {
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
    g_acpi.fadt_phys = 0;
    if (auto* fadt = acpi_find_table("FACP")) g_acpi.fadt_phys = mm::virt_to_phys_direct(fadt);
    LOG("acpi", "rev %u, %d CPU(s), LAPIC %lx, IOAPIC %lx (GSI %u), %d override(s)", g_rsdp->rev,
        g_acpi.cpu_count, g_acpi.lapic_phys, g_acpi.ioapic_phys, g_acpi.ioapic_gsi_base, g_acpi.iso_count);
}

void acpi_poweroff() {
    // QEMU PIIX4: PM1a_CNT at FADT offset 64; SLP_TYPa for S5 is 0 on QEMU's DSDT, SLP_EN = bit 13.
    if (g_acpi.fadt_phys) {
        uint8_t* f = mm::phys_to_virt<uint8_t>(g_acpi.fadt_phys);
        uint32_t pm1a = *(uint32_t*)(f + 64);
        if (pm1a) outw(pm1a, (0 << 10) | (1 << 13));
    }
    outw(0x604, 0x2000); // QEMU q35/pc fallback
}

} // namespace arch
