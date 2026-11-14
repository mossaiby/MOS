// Minimal ACPI table parsing: RSDP -> RSDT/XSDT -> MADT (CPUs, IOAPICs, overrides).
#pragma once
#include <stdint.h>

namespace arch {

constexpr int MAX_CPUS = 32;

struct IsoOverride {
    uint8_t source;  // ISA IRQ
    uint32_t gsi;
    uint16_t flags;  // MPS INTI flags (polarity bits 0-1, trigger bits 2-3)
};

struct AcpiInfo {
    bool found;
    uint64_t lapic_phys;
    int cpu_count;
    uint8_t cpu_apic_ids[MAX_CPUS];
    uint64_t ioapic_phys;
    uint32_t ioapic_gsi_base;
    int iso_count;
    IsoOverride iso[16];
    uint64_t fadt_phys;
};

extern AcpiInfo g_acpi;
void acpi_init();
// Look up a table by signature ("APIC", "FACP", "MCFG"...). Returns direct-mapped pointer.
void* acpi_find_table(const char sig[4]);
// ACPI power-off via the PM1a control register (S5). Best effort; QEMU supports it.
void acpi_poweroff();

} // namespace arch
