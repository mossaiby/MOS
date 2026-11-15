// Local APIC, IOAPIC, legacy PIC and the APIC timer.
#pragma once
#include <stdint.h>

namespace arch {

void pic_disable();               // remap the 8259s to 0x20.. and mask everything
void lapic_init();                // per CPU
uint32_t lapic_id();
bool lapic_x2apic();               // registers accessed as MSRs (x2APIC mode)
void lapic_eoi();
void lapic_send_ipi(uint32_t apic_id, uint8_t vector);
void lapic_send_ipi_all_but_self(uint8_t vector);
void lapic_send_init(uint32_t apic_id);
void lapic_send_sipi(uint32_t apic_id, uint8_t page);

void ioapic_init();
// Route an ISA IRQ (honouring ACPI overrides) to a vector on a given CPU.
void ioapic_route_isa(uint8_t irq, uint8_t vector, uint32_t dest_apic);
// Route a GSI with explicit flags (PCI: level, active low).
void ioapic_route_gsi(uint32_t gsi, uint8_t vector, uint32_t dest_apic, bool level, bool active_low);
void ioapic_mask(uint32_t gsi, bool masked);

// Timer
void timer_calibrate();           // BSP: measure LAPIC timer and TSC (ACPI PM timer, else PIT)
void timer_start(uint32_t hz);    // per CPU: periodic LAPIC timer on VEC_LAPIC_TIMER
uint64_t tsc_per_us();
void udelay(uint64_t us);

} // namespace arch
