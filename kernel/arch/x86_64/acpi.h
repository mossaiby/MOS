// Minimal ACPI table parsing: RSDP -> RSDT/XSDT -> MADT (CPUs, IOAPICs, overrides).
#pragma once
#include <stdint.h>

namespace arch {

constexpr int MAX_CPUS = 64; // one bit each in sched::Thread::affinity

struct IsoOverride {
    uint8_t source;  // ISA IRQ
    uint32_t gsi;
    uint16_t flags;  // MPS INTI flags (polarity bits 0-1, trigger bits 2-3)
};

struct AcpiInfo {
    bool found;
    uint64_t lapic_phys;
    int cpu_count;
    uint32_t cpu_apic_ids[MAX_CPUS];
    uint64_t ioapic_phys;
    uint32_t ioapic_gsi_base;
    int iso_count;
    IsoOverride iso[16];
    uint64_t fadt_phys;
    uint16_t pm_timer_port;   // ACPI PM timer (3.579545 MHz), 0 if absent
    bool pm_timer_32bit;
    bool has_8042;            // FADT IAPC_BOOT_ARCH (ACPI 2+); true when unknown
    int ioapic_count;
};

extern AcpiInfo g_acpi;
void acpi_init();
// Look up a table by signature ("APIC", "FACP", "MCFG"...). Returns direct-mapped pointer.
void* acpi_find_table(const char sig[4]);
// ACPI power-off via the PM1a control register (S5). Best effort; QEMU supports it.
void acpi_poweroff();
// Reset the machine: FADT reset register, then the 8042, then port 0xCF9, then a triple fault.
[[noreturn]] void acpi_reboot();
// Enable the power button (an SCI): switches to ACPI mode where the firmware has not (only
// under a hypervisor: on real hardware MOS leaves legacy mode alone) and calls `on_press`
// from a kernel thread when the button is pressed. Returns false if unavailable.
bool acpi_power_button_init(void (*on_press)());

} // namespace arch
