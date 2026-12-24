// Per-CPU setup: descriptor tables, GS base, CPU features (SSE for user code).
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/acpi.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/cpu.h"
#include "mm/mm.h"
#include "core/log.h"
#include "mos_common.h"

namespace arch {

Cpu g_cpus[MAX_CPUS];
int g_cpu_count = 1;
extern "C" { bool g_smap_enabled; }
bool g_smep_enabled;
bool g_rdrand;
bool g_pat_wc;
FaultFixup g_fixup;

// rep movsb leaves the remaining count in rcx when it faults: the fixup returns it.
asm(R"(
    .text
    .globl arch_copy_user, arch_copy_user_insn, arch_copy_user_fixup
    .globl arch_load_user_u32, arch_load_user_u32_insn, arch_load_user_u32_fixup
    .type arch_copy_user, @function
arch_copy_user:
    mov %rdx, %rcx
arch_copy_user_insn:
    rep movsb
    xor %eax, %eax
    ret
arch_copy_user_fixup:
    mov %rcx, %rax
    ret
    .type arch_load_user_u32, @function
arch_load_user_u32:
arch_load_user_u32_insn:
    movl (%rdi), %eax
    movl %eax, (%rsi)
    xor %eax, %eax
    ret
arch_load_user_u32_fixup:
    mov $1, %eax
    ret
)");

extern "C" char arch_copy_user_insn[], arch_copy_user_fixup[];
extern "C" char arch_load_user_u32_insn[], arch_load_user_u32_fixup[];

uint64_t user_copy_fixup(uint64_t rip) {
    if (rip == (uint64_t)arch_copy_user_insn) return (uint64_t)arch_copy_user_fixup;
    if (rip == (uint64_t)arch_load_user_u32_insn) return (uint64_t)arch_load_user_u32_fixup;
    return 0;
}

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
    // PAT entry 1 (PWT=1, PCD=0): write-back -> write-combining, for framebuffers. Entries 0, 2
    // and 3 keep their power-on meaning (WB, UC-, UC), which every other mapping relies on.
    bool pat = d & (1u << 16);
    if (pat) {
        uint64_t v = rdmsr(MSR_PAT);
        v = (v & ~0xFF00ull) | (0x01ull << 8);
        asm volatile("wbinvd" ::: "memory");
        wrmsr(MSR_PAT, v);
        write_cr3(read_cr3()); // flush the TLB
    }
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
        g_pat_wc = pat;
        char vendor[13];
        uint32_t va, vb, vc, vd;
        cpuid(0, 0, va, vb, vc, vd);
        memcpy(vendor, &vb, 4);
        memcpy(vendor + 4, &vd, 4);
        memcpy(vendor + 8, &vc, 4);
        vendor[12] = 0;
        LOG("cpu", "%s, SMEP %s, SMAP %s, RDRAND %s, PAT %s", vendor, smep ? "on" : "unsupported",
            smap ? "on" : "unsupported", rdrand ? "yes" : "no", pat ? "write-combining" : "unsupported");
    }
}

} // namespace arch
