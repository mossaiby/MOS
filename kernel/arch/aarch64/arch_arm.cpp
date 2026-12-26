// AArch64 architecture glue: exception dispatch, faults, threads, timer, SMP (PSCI), misc.
#include "arch/arch.h"
#include "arch/aarch64/platform.h"
#include "arch/aarch64/fdt.h"
#include "core/log.h"
#include "core/kernel.h"
#include "core/time.h"
#include "mm/mm.h"
#include "sched/sched.h"
#include "syscall/syscall.h"
#include "mos_common.h"

extern "C" void kthread_trampoline();
extern "C" void uthread_trampoline();
extern "C" void secondary_entry();
extern "C" void spin_entry();
extern "C" const uint64_t user_copy_fixup_table[];
extern "C" uint64_t g_secondary_ttbr1, g_secondary_stack, g_secondary_idx;

namespace mm { bool arm_dirty_fault(uint64_t va); bool arm_access_fault(uint64_t va); }

namespace arch {

FaultFixup g_fixup;
bool g_pan_enabled;
Cpu g_cpus[MAX_CPUS];
int g_cpu_count = 1;
const IrqChip* g_irqchip;
Board g_board = Board::Unknown;
bool (*user_fault_hook)(InterruptFrame*, uint64_t) = nullptr;
bool (*page_fault_hook)(InterruptFrame*, uint64_t) = nullptr;
void (*user_return_hook)(InterruptFrame*) = nullptr;

static InterruptHandler g_handlers[MAX_IRQS];
static InterruptHandler g_syscall;
static void (*g_ctx_fn[MAX_IRQS])(void*);
static void* g_ctx[MAX_IRQS];

void set_handler(int irq, InterruptHandler h) {
    if (irq >= 0 && irq < MAX_IRQS) g_handlers[irq] = h;
}
void irq_enable(int irq) {
    if (g_irqchip) g_irqchip->enable(irq);
}
void set_syscall_trap(InterruptHandler h) { g_syscall = h; }

bool request_irq(int irq, void (*fn)(void*), void* ctx) {
    if (irq < 0 || irq >= MAX_IRQS || g_handlers[irq] || g_ctx_fn[irq]) return false;
    g_ctx[irq] = ctx;
    __atomic_store_n(&g_ctx_fn[irq], fn, __ATOMIC_RELEASE);
    irq_enable(irq);
    return true;
}

uint64_t user_copy_fixup(uint64_t pc) {
    for (const uint64_t* e = user_copy_fixup_table; e[0]; e += 2)
        if (e[0] == pc) return e[1];
    return 0;
}

// ---------------------------------------------------------------- faults
static const char* ec_name(uint32_t ec) {
    switch (ec) {
    case 0x00: return "undefined instruction";
    case 0x07: return "FP/SIMD access trap";
    case 0x0E: return "illegal execution state";
    case 0x15: return "SVC";
    case 0x18: return "system register trap";
    case 0x20: return "instruction abort (EL0)";
    case 0x21: return "instruction abort";
    case 0x22: return "PC alignment fault";
    case 0x24: return "data abort (EL0)";
    case 0x25: return "data abort";
    case 0x26: return "SP alignment fault";
    case 0x2C: return "FP exception";
    case 0x2F: return "SError";
    case 0x30: case 0x31: return "breakpoint";
    case 0x32: case 0x33: return "software step";
    case 0x34: case 0x35: return "watchpoint";
    case 0x3C: return "BRK instruction";
    default: return "exception";
    }
}

const char* frame_fault_name(const InterruptFrame* f) {
    if (f->kind == 3) return "SError";
    return ec_name(esr_class(f));
}

FaultKind frame_fault_kind(const InterruptFrame* f) {
    uint32_t ec = esr_class(f);
    if (frame_is_page_fault(f)) return (f->esr & 0x3F) == 0x21 ? FaultKind::Bus : FaultKind::Segv;
    switch (ec) {
    case 0x22: case 0x26: return FaultKind::Bus;
    case 0x2C: return FaultKind::Fpe;
    case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35: case 0x3C: return FaultKind::Trap;
    default: return FaultKind::Ill;
    }
}

uint64_t frame_fault_code(const InterruptFrame* f) {
    uint64_t code = 0;
    if (!frame_is_page_fault(f)) return frame_from_user(f) ? PF_USER : 0;
    uint32_t ec = esr_class(f), iss = (uint32_t)f->esr & 0x1FFFFFF, fsc = iss & 0x3F;
    if ((fsc & 0x3C) == 0x0C || (fsc & 0x3C) == 0x08) code |= PF_PRESENT;   // permission / access flag
    if (ec == 0x20 || ec == 0x21) code |= PF_FETCH;
    else if ((iss & (1u << 6)) && !(iss & (1u << 8))) code |= PF_WRITE;     // WnR, not a cache op
    if (frame_from_user(f)) code |= PF_USER;
    return code;
}

void dump_frame(const InterruptFrame* f) {
    using kern::kprintf;
    kprintf("  %s: esr %08lx far %016lx elr %016lx spsr %08lx sp %016lx\n", frame_fault_name(f), f->esr, f->far,
            f->elr, f->spsr, f->sp);
    for (int i = 0; i < 31; i += 4) {
        kprintf(" ");
        for (int j = i; j < i + 4 && j < 31; j++) kprintf(" x%-2d %016lx", j, f->x[j]);
        kprintf("\n");
    }
    if (!frame_from_user(f)) {
        // at link addresses (for addr2line on kernel.elf)
        uint64_t slide = mm::g_kernel_slide;
        if (slide) kprintf("  kaslr slide %lx: elr at link address %016lx\n", slide, f->elr - slide);
        kprintf("  backtrace: %lx", f->elr - slide);
        uint64_t* fp = (uint64_t*)f->x[29];
        for (int i = 0; i < 12 && fp && (uint64_t)fp >= 0xFFFF800000000000ull && !((uint64_t)fp & 7); i++) {
            kprintf(" %lx", fp[1] - slide);
            fp = (uint64_t*)fp[0];
        }
        kprintf("\n");
    }
}

void dump_user_regs(const InterruptFrame* f) {
    using kern::kprintf;
    kprintf("  pc %016lx sp %016lx lr %016lx esr %08lx far %016lx\n", f->elr, f->sp, f->x[30], f->esr, f->far);
    kprintf("  x0 %016lx x1 %016lx x2 %016lx x3 %016lx\n", f->x[0], f->x[1], f->x[2], f->x[3]);
}

// ---------------------------------------------------------------- dispatch
extern "C" char mos_semihost_hlt[];

static bool handle_sync(InterruptFrame* f) {
    bool user = frame_from_user(f);
    uint32_t ec = esr_class(f);
    // Semihosting call without a debugger behind it (real hardware, QEMU without
    // -semihosting): HLT is undefined, so step over it and carry on.
    if (ec == 0x00 && !user && f->elr == (uint64_t)mos_semihost_hlt) {
        f->elr += 4;
        return true;
    }
    if (ec == 0x15 && user) {
        f->orig_x0 = f->x[0];
        if (g_syscall) g_syscall(f);
        else f->x[0] = (uint64_t)-38;   // ENOSYS
        return true;
    }
    if (frame_is_page_fault(f)) {
        uint64_t far = f->far;
        uint64_t code = frame_fault_code(f);
        uint32_t fsc = (uint32_t)f->esr & 0x3F;
        // Writable user pages start read-only so the first store can mark them dirty.
        if ((code & PF_WRITE) && (fsc & 0x3C) == 0x0C && far < USER_HALF_END && mm::arm_dirty_fault(far))
            return true;
        // swap aging cleared the access flag of a user page
        if ((fsc & 0x3C) == 0x08 && far < USER_HALF_END && mm::arm_access_fault(far)) return true;
        if (!user && g_fixup.fault_rip && f->elr == g_fixup.fault_rip) {   // test probe
            g_fixup.hits = g_fixup.hits + 1;
            f->elr = g_fixup.resume_rip ? g_fixup.resume_rip : f->x[30];
            return true;
        }
        // a permission fault on a user page while PSTATE.PAN was set: a kernel bug, as on x86 SMAP
        if (!user && g_pan_enabled && (f->spsr & (1u << 22)) && esr_class(f) == 0x25 && (fsc & 0x3C) == 0x0C &&
            far < USER_HALF_END)
            kern::panic("PAN violation: kernel accessed user address %lx at pc %lx outside a user copy", far, f->elr);
        if (page_fault_hook && page_fault_hook(f, far)) return true;
    }
    if (user && user_fault_hook && user_fault_hook(f, frame_fault_addr(f))) return true;
    if (!user && frame_is_page_fault(f) && f->far < USER_HALF_END) {
        if (uint64_t resume = user_copy_fixup(f->elr)) {
            f->elr = resume;
            return true;
        }
    }
    return false;
}

static void handle_irq(InterruptFrame* f) {
    if (!g_irqchip) return;
    uint32_t ack = g_irqchip->ack();
    int irq = g_irqchip->irq_of(ack);
    if (irq < 0) return;
    // EOI first: handlers may context-switch away (interrupts stay masked meanwhile).
    g_irqchip->eoi(ack);
    if (irq < MAX_IRQS && g_handlers[irq]) g_handlers[irq](f);
    else if (irq < MAX_IRQS && g_ctx_fn[irq]) g_ctx_fn[irq](g_ctx[irq]);
    else kern::kprintf("[irq] unexpected interrupt %d\n", irq);
}

extern "C" void arm_exception_dispatch(InterruptFrame* f) {
    bool user = frame_from_user(f);
    switch (f->kind) {
    case 0:
        if (!handle_sync(f)) {
            kern::kprintf("\n*** CPU exception: %s\n", frame_fault_name(f));
            dump_frame(f);
            kern::panic("unhandled exception %s at %lx (far %lx)", frame_fault_name(f), f->elr, f->far);
        }
        break;
    case 1:
    case 2:
        handle_irq(f);
        break;
    default:
        kern::kprintf("\n*** %s exception\n", f->kind == 3 ? "SError" : "unexpected");
        dump_frame(f);
        kern::panic("fatal exception (kind %lu)", f->kind);
    }
    if (user && user_return_hook) user_return_hook(f);
}

// ---------------------------------------------------------------- FPU, threads
void fpu_init_template(uint8_t* s) { memset(s, 0, FPU_STATE_SIZE); }
void fpu_sanitize(uint8_t* s) {
    uint64_t* fpsr = (uint64_t*)(s + 512);
    uint64_t* fpcr = (uint64_t*)(s + 520);
    *fpsr &= 0xF800009Full;      // NZCV, QC, cumulative exception flags
    *fpcr &= 0x07C00000ull;      // AHP, DN, FZ, RMode; no trap enables
}

uint64_t thread_init_kernel(uint64_t kstack_top, void (*fn)(void*), void* arg) {
    uint64_t* sp = (uint64_t*)(kstack_top - 96);
    memset(sp, 0, 96);
    sp[0] = (uint64_t)fn;               // x19
    sp[1] = (uint64_t)arg;              // x20
    sp[11] = (uint64_t)kthread_trampoline;  // x30
    return (uint64_t)sp;
}

uint64_t thread_init_user(uint64_t kstack_top, InterruptFrame** frame_out) {
    InterruptFrame* f = thread_user_frame(kstack_top);
    *f = InterruptFrame{};
    uint64_t* sp = (uint64_t*)((uint64_t)f - 96);
    memset(sp, 0, 96);
    sp[11] = (uint64_t)uthread_trampoline;
    *frame_out = f;
    return (uint64_t)sp;
}

// ---------------------------------------------------------------- timer
static uint64_t g_timer_interval;
static InterruptHandler g_timer_handler;

static void timer_irq(InterruptFrame* f) {
    MOS_SYSREG_WRITE(cntv_tval_el0, g_timer_interval);
    if (g_timer_handler) g_timer_handler(f);
}

static void timer_start_cpu() {
    MOS_SYSREG_WRITE(cntv_tval_el0, g_timer_interval);
    MOS_SYSREG_WRITE(cntv_ctl_el0, 1);
    isb();
    irq_enable(IRQ_VTIMER);
}

void timer_start_periodic(uint32_t hz, InterruptHandler h) {
    g_timer_interval = cntfrq() / hz;
    g_timer_handler = h;
    set_handler(IRQ_VTIMER, timer_irq);
    timer_start_cpu();
    LOG("timer", "generic timer %lu Hz, tick every %lu counts", cntfrq(), g_timer_interval);
}

// ---------------------------------------------------------------- IPIs, TLB
void set_resched_handler(InterruptHandler h) { set_handler(IRQ_IPI_RESCHED, h); }
void send_resched_ipi(int cpu) {
    if (g_irqchip && cpu >= 0 && cpu < MAX_CPUS && g_cpus[cpu].online) g_irqchip->send_ipi(cpu, IRQ_IPI_RESCHED);
}
void flush_tlb_local() { asm volatile("dsb ishst; tlbi vmalle1; dsb ish; isb" ::: "memory"); }
// TLB maintenance broadcasts to the inner-shareable domain: no IPIs needed.
void tlb_shootdown() { asm volatile("dsb ishst; tlbi vmalle1is; dsb ish; isb" ::: "memory"); }

// ---------------------------------------------------------------- CPUs
static void cpu_setup(int idx) {
    Cpu* c = &g_cpus[idx];
    c->self = c;
    c->id = idx;
    c->mpidr = MOS_SYSREG_READ(mpidr_el1) & 0xFF00FFFFFFull;
    MOS_SYSREG_WRITE(tpidr_el1, c);
    // PAN: SCTLR_EL1.SPAN = 0 sets PSTATE.PAN on every exception taken to EL1
    bool pan = (MOS_SYSREG_READ(id_aa64mmfr1_el1) >> 20) & 0xF;
    if (idx == 0) {
        g_pan_enabled = pan;
        uint64_t pfr0 = MOS_SYSREG_READ(id_aa64pfr0_el1);
        LOG("cpu", "MIDR %08lx, PXN on, PAN %s, FP %s", MOS_SYSREG_READ(midr_el1), pan ? "on" : "unsupported (ARMv8.0)",
            ((pfr0 >> 16) & 0xF) != 0xF ? "yes" : "no");
    }
    if (g_pan_enabled && pan) {
        MOS_SYSREG_WRITE(sctlr_el1, MOS_SYSREG_READ(sctlr_el1) & ~(1ull << 23));
        isb();
        user_access_end();
    }
}

void cpu_init_bsp() {
    cpu_setup(0);
    g_cpus[0].online = true;
}

void platform_init() {
    if (!gic_probe() && !bcm_intc_probe()) kern::panic("no supported interrupt controller in the device tree");
}

// PSCI
static int g_psci_method;  // 0 none, 1 hvc, 2 smc

bool psci_available() {
    static bool probed;
    if (!probed) {
        probed = true;
        static const char* const compat[] = {"arm,psci-1.0", "arm,psci-0.2", "arm,psci", nullptr};
        fdt::Node n;
        for (int i = 0; compat[i]; i++)
            if (fdt::find_compatible(compat[i], 0, &n)) {
                const char* m = (const char*)fdt::prop(n, "method");
                g_psci_method = m && !strcmp(m, "smc") ? 2 : m && !strcmp(m, "hvc") ? 1 : 0;
                break;
            }
    }
    return g_psci_method != 0;
}

int64_t psci_call(uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2) {
    if (!psci_available()) return -1;
    register uint64_t x0 asm("x0") = fn;
    register uint64_t x1 asm("x1") = a0;
    register uint64_t x2 asm("x2") = a1;
    register uint64_t x3 asm("x3") = a2;
    if (g_psci_method == 1)
        asm volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)::"memory");
    else
        asm volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)::"memory");
    return (int64_t)x0;
}

static volatile int g_online = 1;

extern "C" [[noreturn]] void arm_secondary_main(int idx) {
    cpu_setup(idx);
    Cpu* c = &g_cpus[idx];
    MOS_SYSREG_WRITE(ttbr0_el1, mm::kernel_space()->pml4_phys);   // drop the identity map
    flush_tlb_local();
    if (g_irqchip) g_irqchip->init_cpu(idx);
    sys::init();
    sched::init_ap(idx, c->kernel_rsp);
    timer_start_cpu();
    c->online = true;
    __atomic_add_fetch(&g_online, 1, __ATOMIC_SEQ_CST);
    sched::idle_loop();
}

static void clean_dcache(const void* p, size_t n) {
    for (uint64_t a = (uint64_t)p & ~63ull; a < (uint64_t)p + n; a += 64) asm volatile("dc civac, %0" ::"r"(a) : "memory");
    asm volatile("dsb sy" ::: "memory");
}

// Spin table (Raspberry Pi firmware, QEMU raspi): the CPU waits in WFE, with the MMU and
// caches off, until its release word holds an entry address.
static bool spin_release(uint64_t release_phys, uint64_t entry) {
    if (!release_phys) return false;
    auto* w = mm::phys_to_virt<volatile uint64_t>(release_phys);
    *w = entry;
    clean_dcache((const void*)w, 8);
    asm volatile("sev" ::: "memory");
    return true;
}

void smp_init() {
    bool psci = psci_available();
    fdt::Node cpus;
    if (!fdt::find_path("/cpus", &cpus)) return;
    struct Ctx { uint64_t ids[MAX_CPUS * 2], release[MAX_CPUS * 2]; int n; uint32_t cpus_off; } ctx{};
    ctx.cpus_off = cpus.off;
    fdt::for_each_node(
        [](const fdt::Node& n, void* p) {
            auto* c = (Ctx*)p;
            const char* t = (const char*)fdt::prop(n, "device_type");
            if (n.depth == 2 && n.anc[1] == c->cpus_off && t && !strcmp(t, "cpu") && fdt::okay(n)) {
                uint32_t len;
                const void* r = fdt::prop(n, "reg", &len);
                if (r && c->n < MAX_CPUS * 2) {
                    const char* m = (const char*)fdt::prop(n, "enable-method");
                    uint32_t rl;
                    const void* rel = fdt::prop(n, "cpu-release-addr", &rl);
                    c->release[c->n] = m && !strcmp(m, "spin-table") && rel ? fdt::cells(rel, rl >= 8 ? 2 : 1) : 0;
                    c->ids[c->n++] = fdt::cells(r, len >= 8 ? 2 : 1);
                }
            }
            return true;
        },
        &ctx);
    uint64_t me = g_cpus[0].mpidr & 0xFF00FFFFFFull;
    uint64_t entry = mm::kernel_virt_to_phys((const void*)secondary_entry);
    int idx = 1;
    for (int i = 0; i < ctx.n && idx < MAX_CPUS; i++) {
        if (ctx.ids[i] == me) continue;
        Cpu* c = &g_cpus[idx];
        c->kernel_rsp = mm::alloc_kernel_stack(4);
        g_secondary_ttbr1 = mm::kernel_space()->pml4_phys;
        g_secondary_stack = c->kernel_rsp;
        clean_dcache(&g_secondary_ttbr1, 8);
        g_secondary_idx = (uint64_t)idx;
        clean_dcache(&g_secondary_stack, 8);
        clean_dcache(&g_secondary_idx, 8);
        int before = g_online;
        if (psci) {
            int64_t r = psci_call(0xC4000003, ctx.ids[i], entry, (uint64_t)idx);   // CPU_ON
            if (r != 0) {
                kern::kprintf("[smp] PSCI CPU_ON %lx failed: %ld\n", ctx.ids[i], r);
                continue;
            }
        } else if (!spin_release(ctx.release[i], mm::kernel_virt_to_phys((const void*)spin_entry))) {
            continue;   // no way to start this CPU
        }
        for (int w = 0; w < 10000 && g_online == before; w++) udelay(100);
        if (g_online == before) {
            kern::kprintf("[smp] CPU %lx did not come up\n", ctx.ids[i]);
            break;   // its stack and the shared start-up words may still be in use
        }
        idx++;
    }
    g_cpu_count = g_online;
    LOG("smp", "%d CPU(s) online", g_cpu_count);
}

// ---------------------------------------------------------------- misc
bool hw_random(uint64_t* out) {
    if (((MOS_SYSREG_READ(id_aa64isar0_el1) >> 60) & 0xF) == 0) return false;
    uint64_t v;
    int ok;
    asm volatile("mrs %0, s3_3_c2_c4_0; cset %w1, ne" : "=r"(v), "=r"(ok)::"cc");   // RNDR
    if (!ok) return false;
    *out = v;
    return true;
}

void cpu_brand(char vendor[16], char brand[49]) {
    uint64_t midr = MOS_SYSREG_READ(midr_el1);
    uint32_t impl = (midr >> 24) & 0xFF, part = (midr >> 4) & 0xFFF;
    const char* v = impl == 0x41 ? "ARM" : impl == 0x42 ? "Broadcom" : impl == 0x51 ? "Qualcomm" : impl == 0x61 ? "Apple" : "unknown";
    strncpy(vendor, v, 15);
    vendor[15] = 0;
    const char* p = nullptr;
    if (impl == 0x41) {
        switch (part) {
        case 0xD03: p = "Cortex-A53"; break;
        case 0xD04: p = "Cortex-A35"; break;
        case 0xD05: p = "Cortex-A55"; break;
        case 0xD07: p = "Cortex-A57"; break;
        case 0xD08: p = "Cortex-A72"; break;
        case 0xD0B: p = "Cortex-A76"; break;
        case 0xD0C: p = "Neoverse-N1"; break;
        }
    }
    if (p) kern::ksnprintf(brand, 49, "%s r%lup%lu", p, (midr >> 20) & 0xF, midr & 0xF);
    else kern::ksnprintf(brand, 49, "ARMv8 CPU (MIDR %08lx)", midr);
}

void rpi_power_off();
[[noreturn]] void rpi_reboot();

void power_off() {
    psci_call(0x84000008, 0, 0, 0);   // SYSTEM_OFF
    if (g_board == Board::RaspberryPi3) rpi_power_off();
}

void reboot() {
    psci_call(0x84000009, 0, 0, 0);   // SYSTEM_RESET
    if (g_board == Board::RaspberryPi3) rpi_reboot();
    halt_forever();
}

// QEMU semihosting SYS_EXIT (needs -semihosting); the exit status is code.
void debug_exit(uint32_t code) {
    static uint64_t block[2];
    block[0] = 0x20026;   // ADP_Stopped_ApplicationExit
    block[1] = code;
    register uint64_t x0 asm("x0") = 0x18;
    register uint64_t x1 asm("x1") = (uint64_t)block;
    asm volatile(".globl mos_semihost_hlt\nmos_semihost_hlt: hlt #0xf000" : "+r"(x0) : "r"(x1) : "memory");
}

void sync_icache(uint64_t va, size_t len) {
    if (!len) return;
    uint64_t ctr = MOS_SYSREG_READ(ctr_el0);
    uint64_t dline = 4ull << ((ctr >> 16) & 0xF);
    for (uint64_t a = va & ~(dline - 1); a < va + len; a += dline) asm volatile("dc cvau, %0" ::"r"(a) : "memory");
    asm volatile("dsb ish; ic ialluis; dsb ish; isb" ::: "memory");
}

} // namespace arch
