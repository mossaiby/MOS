// Per-CPU data, reached through the GS base in kernel mode.
#pragma once
#include <stdint.h>
#include "arch/x86_64/gdt.h"

namespace sched { struct Thread; }

namespace arch {

struct Cpu {
    // Fixed offsets used by assembly (syscall entry): keep first.
    Cpu* self;              // gs:0
    uint64_t kernel_rsp;    // gs:8   top of current thread's kernel stack
    uint64_t user_rsp;      // gs:16  scratch for SYSCALL entry
    // ---
    int id;
    uint32_t apic_id;
    bool online;
    sched::Thread* current;
    sched::Thread* idle;
    uint64_t ticks;
    uint64_t idle_ticks;
    uint64_t busy_ticks;
    CpuTables tables;
};

extern Cpu g_cpus[];
extern int g_cpu_count;

static inline Cpu* this_cpu() {
    Cpu* c;
    asm volatile("movq %%gs:0, %0" : "=r"(c));
    return c;
}

void cpu_setup(Cpu* c);   // GDT/TSS/IDT/GS base/features for the calling CPU
void smp_init();          // start application processors
void tlb_shootdown();     // flush TLBs (incl. global pages) on all CPUs; call with IRQs enabled

} // namespace arch
