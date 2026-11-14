// GDT/TSS (per CPU). Selector layout is fixed by SYSCALL/SYSRET requirements:
//   0x08 kernel code, 0x10 kernel data, 0x18 user data, 0x20 user code, 0x28 TSS.
#pragma once
#include <stdint.h>

namespace arch {

constexpr uint16_t KERNEL_CS = 0x08;
constexpr uint16_t KERNEL_DS = 0x10;
constexpr uint16_t USER_DS = 0x18 | 3;
constexpr uint16_t USER_CS = 0x20 | 3;
constexpr uint16_t TSS_SEL = 0x28;

struct __attribute__((packed)) Tss {
    uint32_t reserved0;
    uint64_t rsp0, rsp1, rsp2;
    uint64_t reserved1;
    uint64_t ist[7];
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;
};

struct CpuTables {
    uint64_t gdt[7];
    Tss tss;
};

// IST slots
constexpr int IST_DOUBLE_FAULT = 1;
constexpr int IST_NMI = 2;

void gdt_init(CpuTables& t, uint64_t df_stack_top, uint64_t nmi_stack_top);
void tss_set_kernel_stack(Tss& tss, uint64_t rsp0);

} // namespace arch
