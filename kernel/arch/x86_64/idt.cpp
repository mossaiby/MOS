#include "arch/x86_64/idt.h"
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/apic.h"
#include "core/log.h"
#include "mm/mm.h"

extern "C" uint64_t isr_stub_table[256];

namespace arch {

struct __attribute__((packed)) IdtEntry {
    uint16_t off_lo;
    uint16_t sel;
    uint8_t ist;
    uint8_t type;
    uint16_t off_mid;
    uint32_t off_hi;
    uint32_t zero;
};

static IdtEntry g_idt[256];
static InterruptHandler g_handlers[256];
bool (*user_fault_hook)(InterruptFrame*, uint64_t) = nullptr;
bool (*page_fault_hook)(InterruptFrame*, uint64_t) = nullptr;
void (*user_return_hook)(InterruptFrame*) = nullptr;

static const char* const k_exc_names[32] = {
    "#DE divide error", "#DB debug", "NMI", "#BP breakpoint", "#OF overflow", "#BR bound range",
    "#UD invalid opcode", "#NM device not available", "#DF double fault", "coprocessor overrun",
    "#TS invalid TSS", "#NP segment not present", "#SS stack fault", "#GP general protection",
    "#PF page fault", "reserved", "#MF x87 FP", "#AC alignment check", "#MC machine check",
    "#XM SIMD FP", "#VE virtualization", "#CP control protection", "reserved", "reserved",
    "reserved", "reserved", "reserved", "reserved", "#HV", "#VC", "#SX security", "reserved"};

static void set_gate(int v, uint64_t addr, uint8_t type, uint8_t ist) {
    g_idt[v].off_lo = addr & 0xFFFF;
    g_idt[v].sel = KERNEL_CS;
    g_idt[v].ist = ist;
    g_idt[v].type = type;
    g_idt[v].off_mid = (addr >> 16) & 0xFFFF;
    g_idt[v].off_hi = addr >> 32;
    g_idt[v].zero = 0;
}

void idt_init() {
    for (int v = 0; v < 256; v++) set_gate(v, isr_stub_table[v], 0x8E, 0);
    set_gate(8, isr_stub_table[8], 0x8E, IST_DOUBLE_FAULT);
    set_gate(2, isr_stub_table[2], 0x8E, IST_NMI);
    set_gate(VEC_SYSCALL, isr_stub_table[VEC_SYSCALL], 0xEE, 0); // DPL3 interrupt gate
    set_gate(3, isr_stub_table[3], 0xEE, 0); // int3 from user mode: breakpoints (SIGTRAP)
    idt_load();
}

void idt_load() {
    struct __attribute__((packed)) {
        uint16_t limit;
        uint64_t base;
    } p{sizeof(g_idt) - 1, (uint64_t)g_idt};
    asm volatile("lidt %0" ::"m"(p));
}

void set_handler(int vector, InterruptHandler h) { g_handlers[vector] = h; }

void dump_frame(const InterruptFrame* f) {
    using kern::kprintf;
    kprintf("  vector %lu error %lx  rip %016lx cs %lx rflags %lx\n", f->vector, f->error, f->rip, f->cs,
            f->rflags);
    kprintf("  rsp %016lx ss %lx cr2 %016lx cr3 %016lx\n", f->rsp, f->ss, read_cr2(), read_cr3());
    kprintf("  rax %016lx rbx %016lx rcx %016lx rdx %016lx\n", f->rax, f->rbx, f->rcx, f->rdx);
    kprintf("  rsi %016lx rdi %016lx rbp %016lx r8  %016lx\n", f->rsi, f->rdi, f->rbp, f->r8);
    kprintf("  r9  %016lx r10 %016lx r11 %016lx r12 %016lx\n", f->r9, f->r10, f->r11, f->r12);
    kprintf("  r13 %016lx r14 %016lx r15 %016lx\n", f->r13, f->r14, f->r15);
    // frame-pointer backtrace (kernel only), at link addresses (for addr2line on kernel.elf)
    if ((f->cs & 3) == 0) {
        uint64_t slide = mm::g_kernel_slide;
        if (slide) kprintf("  kaslr slide %lx: rip at link address %016lx\n", slide, f->rip - slide);
        kprintf("  backtrace:");
        uint64_t* bp = (uint64_t*)f->rbp;
        for (int i = 0; i < 12 && bp && (uint64_t)bp >= 0xFFFF800000000000ull; i++) {
            kprintf(" %lx", bp[1] - slide);
            bp = (uint64_t*)bp[0];
        }
        kprintf("\n");
    }
}

} // namespace arch

extern "C" void interrupt_dispatch(arch::InterruptFrame* f) {
    using namespace arch;
    uint64_t v = f->vector;
    if (v == 1 && !(f->cs & 3)) {
        // a user watchpoint matched a kernel access (a system call writing a watched buffer):
        // only user accesses are reported
        asm volatile("mov %0, %%db6" ::"r"(0xFFFF0FF0ull));
        return;
    }
    if (v == 14 && !(f->cs & 3)) {
        uint64_t cr2 = read_cr2();
        if (g_fixup.fault_rip && (f->rip == g_fixup.fault_rip)) { // test probe
            g_fixup.hits = g_fixup.hits + 1;
            if (g_fixup.resume_rip) {
                f->rip = g_fixup.resume_rip;
            } else { // the faulting code was a call target: return to the caller
                f->rip = *(uint64_t*)f->rsp;
                f->rsp += 8;
            }
            return;
        }
        if (cr2 < 0x800000000000ull && (f->error & 1)) {
            if (g_smep_enabled && (f->error & 0x10))
                kern::panic("SMEP violation: kernel executed user page %lx", cr2);
            if (g_smap_enabled && !(f->rflags & (1ull << 18)))
                kern::panic("SMAP violation: kernel accessed user address %lx at rip %lx without stac", cr2, f->rip);
        }
    }
    if (v < 32) {
        // CR2 once, now: the hooks may enable interrupts, and a preemption or a move to another
        // CPU (whose CR2 belongs to some other fault) would leave a later read stale
        uint64_t fault_addr = v == 14 ? read_cr2() : f->rip;
        bool handled = (v == 14 && page_fault_hook && page_fault_hook(f, fault_addr)) ||
                       ((f->cs & 3) && user_fault_hook && user_fault_hook(f, fault_addr));
        // a kernel copy from or to user memory that hit an unusable page fails with EFAULT
        if (!handled && v == 14 && !(f->cs & 3) && fault_addr < 0x800000000000ull) {
            if (uint64_t resume = user_copy_fixup(f->rip)) {
                f->rip = resume;
                handled = true;
            }
        }
        if (!handled) {
            kern::kprintf("\n*** CPU exception: %s\n", k_exc_names[v]);
            dump_frame(f);
            kern::panic("unhandled exception %lu (%s) at %lx", v, k_exc_names[v], f->rip);
        }
    } else {
        // EOI first: handlers may context-switch away (interrupts stay masked via IF=0).
        if (v >= VEC_IRQ_BASE && v != VEC_SPURIOUS && v != VEC_SYSCALL) lapic_eoi();
        if (g_handlers[v]) {
            g_handlers[v](f);
        } else if (v != VEC_SPURIOUS) {
            kern::kprintf("[irq] unexpected interrupt vector %lu\n", v);
        }
    }
    if ((f->cs & 3) && user_return_hook) user_return_hook(f);
}
