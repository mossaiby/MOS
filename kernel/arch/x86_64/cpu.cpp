// Per-CPU setup: descriptor tables, GS base, CPU features (SSE for user code).
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/cpu.h"
#include "mm/mm.h"
#include "core/log.h"

namespace arch {

Cpu g_cpus[32];
int g_cpu_count = 1;
extern "C" { bool g_smap_enabled; }
bool g_smep_enabled;
bool g_rdrand;
FaultFixup g_fixup;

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

    uint32_t a, b, cx, d;
    cpuid(0, 0, a, b, cx, d);
    uint32_t max_leaf = a;
    cpuid(1, 0, a, b, cx, d);
    bool rdrand = cx & (1u << 30);
    bool smep = false, smap = false;
    if (max_leaf >= 7) {
        cpuid(7, 0, a, b, cx, d);
        smep = b & (1u << 7);
        smap = b & (1u << 20);
    }
    uint64_t cr4 = read_cr4();
    if (smep) cr4 |= 1ull << 20;
    if (smap) cr4 |= 1ull << 21;
    write_cr4(cr4);
    if (c->id == 0) { // all CPUs of a machine report the same features
        g_smep_enabled = smep;
        g_smap_enabled = smap;
        g_rdrand = rdrand;
        LOG("cpu", "SMEP %s, SMAP %s, RDRAND %s", smep ? "on" : "unsupported", smap ? "on" : "unsupported",
            rdrand ? "yes" : "no");
    }
}

} // namespace arch
