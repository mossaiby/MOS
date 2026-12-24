// PXN and PAN enforcement: the AArch64 counterparts of the x86 SMEP/SMAP test.
#include "core/ktest.h"
#include "core/kernel.h"
#include "arch/arch.h"
#include "mm/mm.h"

extern "C" char pan_probe_insn[], pan_probe_done[];

// Reads *p; if the read faults (and the fixup is armed) returns 0xBAD.
__attribute__((noinline)) static uint64_t probe_read(const volatile uint64_t* p) {
    uint64_t v = 0xBAD;
    asm volatile(".globl pan_probe_insn\npan_probe_insn:\n\tldr %0, [%1]\n.globl pan_probe_done\npan_probe_done:"
                 : "+r"(v)
                 : "r"(p)
                 : "memory");
    return v;
}

KTEST("late", pxn_pan_enforced) {
    // a user page in the lower half of the kernel's own tables (TTBR0 of kernel threads)
    constexpr uint64_t VA = 0x10000000;
    uint64_t pa = mm::alloc_page();
    KEXPECT(pa && mm::map_page(mm::kernel_space(), VA, pa, mm::PTE_USER | mm::PTE_WRITE));
    uint32_t* k = mm::phys_to_virt<uint32_t>(pa);
    k[0] = 0xd65f03c0;                   // ret
    *(uint64_t*)(k + 2) = 0x1234567890ull;
    asm volatile("dc cvau, %0; dsb ish; ic iallu; dsb ish; isb" ::"r"(k) : "memory");
    if (arch::g_pan_enabled) {
        arch::g_fixup = {(uint64_t)pan_probe_insn, (uint64_t)pan_probe_done, 0};
        uint64_t denied = probe_read((volatile uint64_t*)(VA + 8));
        arch::user_access_begin();
        uint64_t allowed = probe_read((volatile uint64_t*)(VA + 8));
        arch::user_access_end();
        int hits = arch::g_fixup.hits;
        arch::g_fixup = {0, 0, 0};
        kern::kprintf("  PAN: with PAN set %lx, cleared %lx\n", denied, allowed);
        KEXPECT(denied == 0xBAD && allowed == 0x1234567890ull && hits == 1);
    } else {
        kern::kprintf("  CPU has no PAN (ARMv8.0): only PXN checked\n");
    }
    // PXN: user pages are never executable at EL1
    arch::g_fixup = {VA, 0, 0};
    ((void (*)())VA)();
    int hits = arch::g_fixup.hits;
    arch::g_fixup = {0, 0, 0};
    kern::kprintf("  PXN: execution of a user page faulted %d time(s)\n", hits);
    KEXPECT(hits == 1);
    mm::unmap_page(mm::kernel_space(), VA);
    mm::free_page(pa);
    return true;
}
