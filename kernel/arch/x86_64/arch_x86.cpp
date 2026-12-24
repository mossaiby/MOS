// x86-64 parts of the architecture interface that are not inline (see arch/arch.h).
#include "arch/arch.h"
#include "core/log.h"
#include "syscall/uaccess.h"
#include "mos_common.h"

extern "C" void kthread_trampoline();
extern "C" void uthread_trampoline();
extern "C" void syscall_entry();

namespace arch {

FaultKind frame_fault_kind(const InterruptFrame* f) {
    switch (f->vector) {
    case 0: case 16: case 19: return FaultKind::Fpe;
    case 1: case 3: return FaultKind::Trap;
    case 6: return FaultKind::Ill;
    case 17: return FaultKind::Bus;
    default: return FaultKind::Segv;
    }
}

const char* frame_fault_name(const InterruptFrame* f) {
    return f->vector == 14 ? "page fault" : f->vector == 13 ? "general protection fault" : "exception";
}

void dump_user_regs(const InterruptFrame* f) {
    kern::kprintf("[proc]   rsp %lx rbp %lx rdi %lx rsi %lx rcx %lx", f->rsp, f->rbp, f->rdi, f->rsi, f->rcx);
    uint64_t w = 0;
    if (sys::copy_from_user(&w, (const void*)f->rsp, sizeof w) == 0) kern::kprintf(" [rsp] %lx", w);
}

void fpu_init_template(uint8_t* s) {
    asm volatile("fninit");
    fx_save(s);
    *(uint32_t*)(s + 24) = 0x1F80; // MXCSR default
}

// FXSAVE image: only MXCSR can make FXRSTOR fault; clear the bits this CPU reserves.
// The mask comes from the CPU, never from the user-supplied image.
void fpu_sanitize(uint8_t* s) {
    static uint32_t mask;
    if (!mask) {
        alignas(16) uint8_t probe[512];
        memset(probe, 0, sizeof probe);
        fx_save(probe);
        uint32_t m = *(uint32_t*)(probe + 28);
        mask = m ? m : 0xFFBF;
    }
    *(uint32_t*)(s + 24) &= mask;
}

static void push(uint64_t*& sp, uint64_t v) { *--sp = v; }

uint64_t thread_init_kernel(uint64_t kstack_top, void (*fn)(void*), void* arg) {
    uint64_t* sp = (uint64_t*)kstack_top;
    push(sp, 0);                       // alignment / fake return
    push(sp, (uint64_t)kthread_trampoline);
    push(sp, 0);                       // rbx
    push(sp, 0);                       // rbp
    push(sp, (uint64_t)fn);            // r12
    push(sp, (uint64_t)arg);           // r13
    push(sp, 0);                       // r14
    push(sp, 0);                       // r15
    return (uint64_t)sp;
}

uint64_t thread_init_user(uint64_t kstack_top, InterruptFrame** frame_out) {
    auto* fr = thread_user_frame(kstack_top);
    *fr = InterruptFrame{};
    uint64_t* sp = (uint64_t*)fr;
    push(sp, (uint64_t)uthread_trampoline);
    for (int i = 0; i < 6; i++) push(sp, 0);
    *frame_out = fr;
    return (uint64_t)sp;
}

void syscall_cpu_init() {
    wrmsr(MSR_EFER, rdmsr(MSR_EFER) | 1); // SCE
    wrmsr(MSR_STAR, (0x10ull << 48) | ((uint64_t)KERNEL_CS << 32));
    wrmsr(MSR_LSTAR, (uint64_t)syscall_entry);
    wrmsr(MSR_FMASK, 0x44700); // clear TF, IF, DF, NT and AC on entry
}

void cpu_init_bsp() {
    idt_init();
    g_cpus[0].id = 0;
    cpu_setup(&g_cpus[0]);
    g_cpus[0].online = true;
}

void platform_init() {
    acpi_init();
    pic_disable();
    lapic_init();
    g_cpus[0].apic_id = lapic_id();
    ioapic_init();
}

void set_resched_handler(InterruptHandler h) { set_handler(VEC_IPI_RESCHED, h); }

bool hw_random(uint64_t* out) {
    if (!g_rdrand) return false;
    for (int i = 0; i < 10; i++) { // the instruction may transiently fail (CF = 0)
        unsigned char ok;
        uint64_t v;
        asm volatile("rdrand %0; setc %1" : "=r"(v), "=qm"(ok) : : "cc");
        if (ok) { *out = v; return true; }
    }
    return false;
}

void cpu_brand(char vendor[16], char brand[49]) {
    uint32_t a, b, c, d;
    memset(vendor, 0, 16);
    memset(brand, 0, 49);
    cpuid(0, 0, a, b, c, d);
    memcpy(vendor, &b, 4);
    memcpy(vendor + 4, &d, 4);
    memcpy(vendor + 8, &c, 4);
    cpuid(0x80000000, 0, a, b, c, d);
    if (a >= 0x80000004) {
        uint32_t* w = (uint32_t*)brand;
        for (uint32_t leaf = 0; leaf < 3; leaf++)
            cpuid(0x80000002 + leaf, 0, w[leaf * 4], w[leaf * 4 + 1], w[leaf * 4 + 2], w[leaf * 4 + 3]);
    }
    char* p = brand; // drop leading blanks
    while (*p == ' ') p++;
    if (p != brand) memmove(brand, p, strlen(p) + 1);
}

} // namespace arch
