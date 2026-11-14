// Per-CPU setup: descriptor tables, GS base, CPU features (SSE for user code).
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/cpu.h"
#include "mm/mm.h"
#include "core/log.h"

namespace arch {

Cpu g_cpus[32];
int g_cpu_count = 1;

void cpu_setup(Cpu* c) {
    c->self = c;
    uint64_t df = mm::alloc_kernel_stack(4);
    uint64_t nmi = mm::alloc_kernel_stack(4);
    gdt_init(c->tables, df, nmi);
    idt_load();
    wrmsr(MSR_GS_BASE, (uint64_t)c);
    wrmsr(MSR_KERNEL_GS_BASE, 0);

    // Enable SSE/FXSR for user programs; the kernel itself is compiled without SSE.
    uint64_t cr0 = read_cr0();
    cr0 &= ~(1ull << 2);  // EM off
    cr0 |= (1ull << 1);   // MP
    write_cr0(cr0);
    write_cr4(read_cr4() | (1 << 9) | (1 << 10)); // OSFXSR | OSXMMEXCPT
    asm volatile("fninit");
}

} // namespace arch
