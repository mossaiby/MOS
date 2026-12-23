// SMP bring-up (INIT-SIPI-SIPI) and cross-CPU TLB shootdown.
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/acpi.h"
#include "arch/x86_64/apic.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/cpu.h"
#include "sched/sched.h"
#include "syscall/syscall.h"
#include "core/log.h"
#include "core/spinlock.h"
#include "core/time.h"
#include "mm/mm.h"
#include "core/kernel.h"
#include "mos_common.h"

extern "C" uint8_t ap_trampoline_start[], ap_trampoline_end[];

namespace arch {

static volatile int g_online = 1;

extern "C" [[noreturn]] void ap_main(Cpu* c) {
    write_cr3(mm::kernel_space()->pml4_phys);   // drop the temporary identity map
    write_cr4(read_cr4() | (1 << 7));           // PGE
    cpu_setup(c);
    lapic_init();
    c->apic_id = lapic_id();
    sys::init();
    sched::init_ap(c->id, c->kernel_rsp);
    timer_start(kern::TIMER_HZ);
    c->online = true;
    __atomic_add_fetch(&g_online, 1, __ATOMIC_SEQ_CST);
    sched::idle_loop();
}

// ---- TLB shootdown
static volatile int g_tlb_pending;

static void flush_all_local() {
    uint64_t cr4 = read_cr4();
    write_cr4(cr4 & ~(1ull << 7)); // toggling PGE flushes global entries too
    write_cr4(cr4);
}

static void tlb_ipi(InterruptFrame*) {
    flush_all_local();
    __atomic_sub_fetch(&g_tlb_pending, 1, __ATOMIC_SEQ_CST);
}

void tlb_shootdown() {
    flush_all_local();
    if (g_online <= 1) return;
    static kern::Spinlock lock;
    lock.lock();
    g_tlb_pending = g_online - 1;
    lapic_send_ipi_all_but_self(VEC_IPI_TLB);
    uint64_t start = rdtsc();
    while (__atomic_load_n(&g_tlb_pending, __ATOMIC_SEQ_CST) > 0) {
        pause();
        if (rdtsc() - start > tsc_per_us() * 1000000) {
            kern::kprintf("[smp] TLB shootdown timeout\n");
            break;
        }
    }
    lock.unlock();
}

void smp_init() {
    set_handler(VEC_IPI_TLB, tlb_ipi);
    if (g_acpi.cpu_count <= 1) {
        LOG("smp", "single CPU");
        return;
    }
    // A free page below 1 MiB (the PMM keeps that range reserved): the UEFI loader allocates one,
    // the BIOS loader leaves 0x8000 free.
    uint64_t TRAMPOLINE_PHYS = kern::g_bootinfo.ap_trampoline ? kern::g_bootinfo.ap_trampoline : 0x8000;
    size_t tsize = ap_trampoline_end - ap_trampoline_start;
    if (tsize > 0xF00 || (TRAMPOLINE_PHYS & 0xFFF) || TRAMPOLINE_PHYS >= 0x100000)
        kern::panic("smp: bad AP start-up page %lx (code %lu bytes)", TRAMPOLINE_PHYS, tsize);
    memcpy(mm::phys_to_virt(TRAMPOLINE_PHYS), ap_trampoline_start, tsize);
    // Temporary PML4: kernel half + identity map of the first GiB for the mode switch.
    uint64_t pml4 = mm::alloc_pages_low(1), pdpt = mm::alloc_pages_low(1), pd = mm::alloc_pages_low(1);
    if (!pml4 || !pdpt || !pd) kern::panic("smp: no memory below 4 GiB for the trampoline page tables");
    uint64_t* p4 = mm::phys_to_virt<uint64_t>(pml4);
    uint64_t* kp4 = mm::phys_to_virt<uint64_t>(mm::kernel_space()->pml4_phys);
    for (int i = 256; i < 512; i++) p4[i] = kp4[i];
    p4[0] = pdpt | 3;
    mm::phys_to_virt<uint64_t>(pdpt)[0] = pd | 3;
    uint64_t* pdv = mm::phys_to_virt<uint64_t>(pd);
    for (int i = 0; i < 512; i++) pdv[i] = ((uint64_t)i << 21) | 0x83;

    uint64_t* params = mm::phys_to_virt<uint64_t>(TRAMPOLINE_PHYS + 8);
    uint32_t bsp = lapic_id();
    int idx = 1;
    for (int i = 0; i < g_acpi.cpu_count && idx < MAX_CPUS; i++) {
        uint32_t id = g_acpi.cpu_apic_ids[i];
        if (id == bsp) continue;
        Cpu* c = &g_cpus[idx];
        c->id = idx;
        c->apic_id = id;
        c->kernel_rsp = mm::alloc_kernel_stack(4);
        params[0] = pml4;
        params[1] = c->kernel_rsp;
        params[2] = (uint64_t)ap_main;
        params[3] = (uint64_t)c;
        asm volatile("mfence" ::: "memory");
        int before = g_online;
        lapic_send_init(id);
        udelay(10000);
        lapic_send_sipi(id, TRAMPOLINE_PHYS >> 12);
        udelay(200);
        if (g_online == before) lapic_send_sipi(id, TRAMPOLINE_PHYS >> 12);
        for (int w = 0; w < 1000 && g_online == before; w++) udelay(100);
        if (g_online == before) {
            kern::kprintf("[smp] CPU apic %u failed to start\n", id);
            lapic_send_init(id); // park it: the next CPU reuses this slot
            continue;
        }
        idx++;
    }
    g_cpu_count = g_online;
    mm::free_page(pd);
    mm::free_page(pdpt);
    mm::free_page(pml4);
    LOG("smp", "%d CPU(s) online", g_cpu_count);
}

} // namespace arch
