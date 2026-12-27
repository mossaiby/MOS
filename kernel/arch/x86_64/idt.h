// IDT, interrupt frames and handler registration.
#pragma once
#include <stdint.h>

namespace arch {

struct InterruptFrame {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector, error;
    uint64_t rip, cs, rflags, rsp, ss;
};

using InterruptHandler = void (*)(InterruptFrame* f);

// Vector assignments
constexpr int VEC_IRQ_BASE = 0x20;     // ISA IRQ n -> 0x20 + n (IOAPIC)
constexpr int VEC_PCI_BASE = 0x30;     // PCI INTx 0x30..0x47 (GSI 0..23), MSI 0x48..0x57
constexpr int VEC_SYSCALL = 0x80;      // int 0x80 fallback syscall gate (DPL3)
constexpr int VEC_LAPIC_TIMER = 0xF0;
constexpr int VEC_IPI_RESCHED = 0xF1;
constexpr int VEC_IPI_HALT = 0xF2;
constexpr int VEC_IPI_TLB = 0xF3;
constexpr int VEC_SPURIOUS = 0xFF;

void idt_init();   // build the shared IDT (BSP)
void idt_load();   // load it on the current CPU
void set_handler(int vector, InterruptHandler h);
// Called for user-mode faults; returns true if handled (e.g. process killed).
// fault_addr: CR2 for page faults (read before anything can enable interrupts), else rip
extern bool (*user_fault_hook)(InterruptFrame* f, uint64_t fault_addr);
// Called for page faults before panicking; returns true if resolved.
extern bool (*page_fault_hook)(InterruptFrame* f, uint64_t addr);
// Called (interrupts disabled) before every return to user mode from an interrupt or
// exception: signal delivery.
extern void (*user_return_hook)(InterruptFrame* f);

void dump_frame(const InterruptFrame* f);

} // namespace arch
