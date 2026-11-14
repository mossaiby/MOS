#include "arch/x86_64/gdt.h"
#include "mos_common.h"

namespace arch {

struct __attribute__((packed)) DescPtr {
    uint16_t limit;
    uint64_t base;
};

void gdt_init(CpuTables& t, uint64_t df_stack_top, uint64_t nmi_stack_top) {
    memset(&t, 0, sizeof(t));
    t.gdt[0] = 0;
    t.gdt[1] = 0x00AF9A000000FFFFull; // kernel code64
    t.gdt[2] = 0x00CF92000000FFFFull; // kernel data
    t.gdt[3] = 0x00CFF2000000FFFFull; // user data (DPL3)
    t.gdt[4] = 0x00AFFA000000FFFFull; // user code64 (DPL3)
    uint64_t base = (uint64_t)&t.tss;
    uint64_t limit = sizeof(Tss) - 1;
    t.gdt[5] = (limit & 0xFFFF) | ((base & 0xFFFFFF) << 16) | (0x89ull << 40) |
               (((limit >> 16) & 0xF) << 48) | (((base >> 24) & 0xFF) << 56);
    t.gdt[6] = base >> 32;
    t.tss.iomap_base = sizeof(Tss);
    t.tss.ist[IST_DOUBLE_FAULT - 1] = df_stack_top;
    t.tss.ist[IST_NMI - 1] = nmi_stack_top;

    DescPtr p{(uint16_t)(sizeof(t.gdt) - 1), (uint64_t)t.gdt};
    asm volatile(
        "lgdt %0\n"
        "pushq $0x08\n"
        "leaq 1f(%%rip), %%rax\n"
        "pushq %%rax\n"
        "lretq\n"
        "1:\n"
        "movw $0x10, %%ax\n"
        "movw %%ax, %%ds\n"
        "movw %%ax, %%es\n"
        "movw %%ax, %%ss\n"
        "xorw %%ax, %%ax\n"
        "movw %%ax, %%fs\n"
        "movw %%ax, %%gs\n"
        "movw $0x28, %%ax\n"
        "ltr %%ax\n" ::"m"(p)
        : "rax", "memory");
}

void tss_set_kernel_stack(Tss& tss, uint64_t rsp0) { tss.rsp0 = rsp0; }

} // namespace arch
