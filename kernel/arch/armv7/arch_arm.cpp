// ARMv7 architecture glue: exception dispatch, faults, threads, timer, SMP (PSCI), misc.
#include "arch/arch.h"
#include "arch/arm/platform.h"
#include "arch/arm/fdt.h"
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
extern "C" const uint32_t user_copy_fixup_table[];
extern "C" uint64_t g_secondary_ttbr1, g_secondary_stack, g_secondary_idx;
extern "C" uint32_t g_short_pt;   // boot.S
extern "C" volatile uint32_t g_cpu_start_step;   // boot.S: 1 running, 2 MMU on; 3.. below
extern "C" void arm_semihost(uint32_t op, void* arg);

namespace mm { bool arm_dirty_fault(uint64_t va); bool arm_access_fault(uint64_t va); uint64_t arm_ttbr1(); bool arm_short_pt(); }

namespace arch {

FaultFixup g_fixup;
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
    for (const uint32_t* e = user_copy_fixup_table; e[0]; e += 2)
        if (e[0] == pc) return e[1];
    return 0;
}

// ---------------------------------------------------------------- faults
// Long-descriptor fault status (DFSR/IFSR bits 5:0)
static const char* fsr_name(uint32_t st) {
    switch (st >> 2) {
    case 1: return "translation fault";
    case 2: return "access flag fault";
    case 3: return "permission fault";
    }
    switch (st) {
    case 0x10: return "synchronous external abort";
    case 0x11: return "asynchronous external abort";
    case 0x21: return "alignment fault";
    case 0x22: return "debug event";
    case 0x30: return "TLB conflict abort";
    default: return "abort";
    }
}

const char* frame_fault_name(const InterruptFrame* f) {
    switch (f->kind) {
    case FRAME_SVC: return "SVC";
    case FRAME_IRQ: return "IRQ";
    case FRAME_UND: return "undefined instruction";
    case FRAME_PABT: return frame_is_page_fault(f) ? "prefetch abort" : fsr_name(fsr_status(f));
    default: return frame_is_page_fault(f) ? "data abort" : fsr_name(fsr_status(f));
    }
}

FaultKind frame_fault_kind(const InterruptFrame* f) {
    if (frame_is_page_fault(f)) return FaultKind::Segv;
    if (f->kind == FRAME_DABT || f->kind == FRAME_PABT) {
        uint32_t st = fsr_status(f);
        if (st == 0x22) return FaultKind::Trap;
        return FaultKind::Bus;   // alignment, external aborts
    }
    if (f->kind == FRAME_UND) {
        // BKPT / UDF #0xfde (the Linux breakpoint) count as traps; everything else is illegal
        return FaultKind::Ill;
    }
    return FaultKind::Ill;
}

uint64_t frame_fault_code(const InterruptFrame* f) {
    uint64_t code = 0;
    if (!frame_is_page_fault(f)) return frame_from_user(f) ? PF_USER : 0;
    uint32_t st = fsr_status(f) >> 2;
    if (st == 2 || st == 3) code |= PF_PRESENT;    // access flag / permission
    if (f->kind == FRAME_PABT) code |= PF_FETCH;
    else if (f->fsr & (1u << 11)) code |= PF_WRITE;   // WnR
    if (frame_from_user(f)) code |= PF_USER;
    return code;
}

void dump_frame(const InterruptFrame* f) {
    using kern::kprintf;
    kprintf("  %s: fsr %08x far %08x pc %08x cpsr %08x sp %08x lr %08x\n", frame_fault_name(f), f->fsr, f->far,
            f->pc, f->cpsr, f->sp, f->lr);
    for (int i = 0; i < 13; i += 4) {
        kprintf(" ");
        for (int j = i; j < i + 4 && j < 13; j++) kprintf(" r%-2d %08x", j, f->r[j]);
        kprintf("\n");
    }
    if (!frame_from_user(f)) {
        // clang's ARM frame records: fp points at {fp, lr}
        kprintf("  backtrace: %08x %08x", f->pc, f->lr);
        uint32_t* fp = (uint32_t*)(uintptr_t)f->r[11];
        for (int i = 0; i < 12 && fp && (uintptr_t)fp >= 0x80000000u && !((uintptr_t)fp & 3); i++) {
            kprintf(" %08x", fp[1]);
            fp = (uint32_t*)(uintptr_t)fp[0];
        }
        kprintf("\n");
    }
}

void dump_user_regs(const InterruptFrame* f) {
    using kern::kprintf;
    kprintf("  pc %08x sp %08x lr %08x cpsr %08x fsr %08x far %08x\n", f->pc, f->sp, f->lr, f->cpsr, f->fsr, f->far);
    kprintf("  r0 %08x r1 %08x r2 %08x r3 %08x\n", f->r[0], f->r[1], f->r[2], f->r[3]);
}

// ---------------------------------------------------------------- dispatch
static bool handle_fault(InterruptFrame* f) {
    bool user = frame_from_user(f);
    if (frame_is_page_fault(f)) {
        uint64_t far = f->far;
        uint64_t code = frame_fault_code(f);
        uint32_t st = fsr_status(f) >> 2;
        // Writable user pages start read-only so the first store can mark them dirty.
        if ((code & PF_WRITE) && st == 3 && far < USER_HALF_END && mm::arm_dirty_fault(far)) return true;
        // swap aging cleared the access flag of a user page
        if (st == 2 && far < USER_HALF_END && mm::arm_access_fault(far)) return true;
        if (!user && g_fixup.fault_rip && f->pc == g_fixup.fault_rip) {   // test probe
            g_fixup.hits = g_fixup.hits + 1;
            f->pc = (uint32_t)(g_fixup.resume_rip ? g_fixup.resume_rip : f->lr);
            return true;
        }
        if (page_fault_hook && page_fault_hook(f, far)) return true;
    }
    if (user && user_fault_hook && user_fault_hook(f, frame_fault_addr(f))) return true;
    if (!user && frame_is_page_fault(f) && f->far < USER_HALF_END) {
        if (uint64_t resume = user_copy_fixup(f->pc)) {
            f->pc = (uint32_t)resume;
            return true;
        }
    }
    return false;
}

static void handle_irq(InterruptFrame* f) {
    if (!g_irqchip) return;
    uint32_t ack = g_irqchip->ack();
    int irq = g_irqchip->irq_of(ack);
    if (irq < 0) {
        static int spurious;
        if (++spurious <= 3) kern::kprintf("[irq] spurious acknowledge %x\n", ack);
        return;
    }
    // EOI first: handlers may context-switch away (interrupts stay masked meanwhile).
    g_irqchip->eoi(ack);
    if (irq < MAX_IRQS && g_handlers[irq]) g_handlers[irq](f);
    else if (irq < MAX_IRQS && g_ctx_fn[irq]) g_ctx_fn[irq](g_ctx[irq]);
    else kern::kprintf("[irq] unexpected interrupt %d\n", irq);
}

[[noreturn]] static void fatal(InterruptFrame* f) {
    kern::kprintf("\n*** CPU exception: %s\n", frame_fault_name(f));
    dump_frame(f);
    kern::panic("unhandled exception %s at %x (far %x)", frame_fault_name(f), f->pc, f->far);
}

extern "C" void arm_exception_dispatch(InterruptFrame* f) {
    bool user = frame_from_user(f);
    switch (f->kind) {
    case FRAME_SVC:
        // From SVC mode only arm_semihost's call (no debugger behind it): carry on.
        if (user) {
            if (g_syscall) g_syscall(f);
            else f->r[0] = (uint32_t)-38;   // ENOSYS
        }
        break;
    case FRAME_IRQ:
        handle_irq(f);
        break;
    case FRAME_DABT:
    case FRAME_PABT:
        if (!handle_fault(f)) fatal(f);
        break;
    case FRAME_UND:
        f->pc -= (f->cpsr & PSR_T) ? 2 : 4;    // the faulting instruction
        if (!(user && user_fault_hook && user_fault_hook(f, f->pc))) fatal(f);
        break;
    default:
        fatal(f);
    }
    if (user && user_return_hook) user_return_hook(f);
}

// ---------------------------------------------------------------- FPU, threads
void fpu_init_template(uint8_t* s) { memset(s, 0, FPU_STATE_SIZE); }
void fpu_sanitize(uint8_t* s) {
    uint32_t* fpscr = (uint32_t*)(s + 256);
    *fpscr &= 0xF7C0009Fu;      // NZCV, QC, AHP, DN, FZ, RMode, cumulative flags; no traps, no vectors
}

constexpr int SWITCH_WORDS = 10;   // pad, r4..r11, lr (vectors.S switch_context)

uint64_t thread_init_kernel(uint64_t kstack_top, void (*fn)(void*), void* arg) {
    uint32_t* sp = (uint32_t*)(uintptr_t)(kstack_top - SWITCH_WORDS * 4);
    memset(sp, 0, SWITCH_WORDS * 4);
    sp[1] = (uint32_t)(uintptr_t)fn;                    // r4
    sp[2] = (uint32_t)(uintptr_t)arg;                   // r5
    sp[9] = (uint32_t)(uintptr_t)kthread_trampoline;    // lr
    return (uintptr_t)sp;
}

uint64_t thread_init_user(uint64_t kstack_top, InterruptFrame** frame_out) {
    InterruptFrame* f = thread_user_frame(kstack_top);
    *f = InterruptFrame{};
    uint32_t* sp = (uint32_t*)((uintptr_t)f - SWITCH_WORDS * 4);
    memset(sp, 0, SWITCH_WORDS * 4);
    sp[9] = (uint32_t)(uintptr_t)uthread_trampoline;
    *frame_out = f;
    return (uintptr_t)sp;
}

// ---------------------------------------------------------------- timer
static uint32_t g_timer_interval;
static InterruptHandler g_timer_handler;

static void timer_irq(InterruptFrame* f) {
    MOS_CP15_WRITE(c14, c3, 0, g_timer_interval);   // CNTV_TVAL
    if (g_timer_handler) g_timer_handler(f);
}

void kpss_timer_start_cpu();   // lt29i.cpp

static void timer_start_cpu() {
    if (g_kpss_count) {
        kpss_timer_start_cpu();
        return;
    }
    MOS_CP15_WRITE(c14, c3, 0, g_timer_interval);
    MOS_CP15_WRITE(c14, c3, 1, 1);                  // CNTV_CTL: enabled, not masked
    isb();
    irq_enable(IRQ_VTIMER);
}

bool kpss_timer_start(uint32_t hz, InterruptHandler h);   // lt29i.cpp

void timer_start_periodic(uint32_t hz, InterruptHandler h) {
    if (g_kpss_count) {
        if (!kpss_timer_start(hz, h)) kern::panic("timer: the KPSS timer did not start");
        return;
    }
    g_timer_interval = (uint32_t)(cntfrq() / hz);
    g_timer_handler = h;
    set_handler(IRQ_VTIMER, timer_irq);
    timer_start_cpu();
    LOG("timer", "generic timer %lu Hz, tick every %u counts", cntfrq(), g_timer_interval);
}

// ---------------------------------------------------------------- IPIs, TLB
void set_resched_handler(InterruptHandler h) { set_handler(IRQ_IPI_RESCHED, h); }
void send_resched_ipi(int cpu) {
    if (g_irqchip && cpu >= 0 && cpu < MAX_CPUS && g_cpus[cpu].online) g_irqchip->send_ipi(cpu, IRQ_IPI_RESCHED);
}
void flush_tlb_local() { asm volatile("dsb ishst; mcr p15, 0, %0, c8, c7, 0; dsb nsh; isb" ::"r"(0) : "memory"); }
// TLB maintenance broadcasts to the inner-shareable domain (TLBIALLIS): no IPIs needed.
void tlb_shootdown() { asm volatile("dsb ishst; mcr p15, 0, %0, c8, c3, 0; dsb ish; isb" ::"r"(0) : "memory"); }

// ---------------------------------------------------------------- CPUs
static void cpu_setup(int idx) {
    Cpu* c = &g_cpus[idx];
    c->self = c;
    c->id = idx;
    c->mpidr = MOS_CP15_READ(c0, c0, 5) & 0xFFFFFFu;
    MOS_CP15_WRITE(c13, c0, 4, (uintptr_t)c);        // TPIDRPRW
    if (idx == 0) {
        uint32_t mvfr0;
        asm volatile(".fpu neon\n vmrs %0, mvfr0" : "=r"(mvfr0));
        LOG("cpu", "MIDR %08x, %s, VFP %s", MOS_CP15_READ(c0, c0, 0),
            mm::arm_short_pt() ? "short descriptors (no LPAE)" : "LPAE, PXN on",
            (mvfr0 & 0xF) == 2 ? "d32" : (mvfr0 & 0xF) == 1 ? "d16" : "none");
    }
}

void cpu_init_bsp() {
    cpu_setup(0);
    g_cpus[0].online = true;
}

bool bcm_intc_probe() { return false; }

void platform_init() {
    if (!gic_probe()) kern::panic("no supported interrupt controller in the device tree");
}

// PSCI (32-bit function IDs)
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
    register uint32_t r0 asm("r0") = (uint32_t)fn;
    register uint32_t r1 asm("r1") = (uint32_t)a0;
    register uint32_t r2 asm("r2") = (uint32_t)a1;
    register uint32_t r3 asm("r3") = (uint32_t)a2;
    if (g_psci_method == 1)
        asm volatile(".arch_extension virt\n hvc #0" : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3)::"memory");
    else
        asm volatile(".arch_extension sec\n smc #0" : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3)::"memory");
    return (int32_t)r0;
}

static volatile int g_online = 1;


extern "C" [[noreturn]] void arm_secondary_main(int idx) {
    g_cpu_start_step = 3;
    cpu_setup(idx);
    g_cpu_start_step = 4;
    Cpu* c = &g_cpus[idx];
    mm::switch_space(mm::kernel_space());          // drop the identity map
    flush_tlb_local();
    if (g_irqchip) g_irqchip->init_cpu(idx);
    sys::init();
    g_cpu_start_step = 5;
    sched::init_ap(idx, c->kernel_rsp);
    g_cpu_start_step = 6;
    timer_start_cpu();
    c->online = true;
    __atomic_add_fetch(&g_online, 1, __ATOMIC_SEQ_CST);
    sched::idle_loop();
}

static void clean_dcache(const void* p, size_t n) {
    for (uintptr_t a = (uintptr_t)p & ~63u; a < (uintptr_t)p + n; a += 64)
        asm volatile("mcr p15, 0, %0, c7, c14, 1" ::"r"(a) : "memory");   // DCCIMVAC
    asm volatile("dsb sy" ::: "memory");
}

bool lt29i_cpu_on(uint64_t mpidr, uint32_t entry_phys);   // lt29i.cpp
extern "C" void lt29i_secondary_entry();

void smp_init() {
    bool phone = g_kpss_count != nullptr;   // the LT29i: no PSCI, its secure monitor's calls
    if (!phone && !psci_available()) return;
    struct Ctx { uint64_t ids[MAX_CPUS * 2]; int n; uint32_t cpus_off; } ctx{};
    fdt::Node cpus;
    if (phone) {
        ctx.ids[0] = 0;
        ctx.ids[1] = 1;
        ctx.n = 2;
    } else if (!fdt::find_path("/cpus", &cpus)) {
        return;
    } else {
    ctx.cpus_off = cpus.off;
    fdt::for_each_node(
        [](const fdt::Node& n, void* p) {
            auto* c = (Ctx*)p;
            const char* t = (const char*)fdt::prop(n, "device_type");
            if (n.depth == 2 && n.anc[1] == c->cpus_off && t && !strcmp(t, "cpu") && fdt::okay(n)) {
                uint32_t len;
                const void* r = fdt::prop(n, "reg", &len);
                if (r && c->n < MAX_CPUS * 2) c->ids[c->n++] = fdt::cells(r, len >= 8 ? 2 : 1);
            }
            return true;
        },
        &ctx);
    }
    uint64_t me = g_cpus[0].mpidr;
    uint64_t entry = mm::kernel_virt_to_phys(phone ? (const void*)lt29i_secondary_entry : (const void*)secondary_entry);
    clean_dcache(&g_short_pt, 8);
    int idx = 1;
    for (int i = 0; i < ctx.n && idx < MAX_CPUS; i++) {
        if (ctx.ids[i] == me) continue;
        Cpu* c = &g_cpus[idx];
        c->kernel_rsp = mm::alloc_kernel_stack(4);
        g_secondary_ttbr1 = mm::arm_ttbr1();
        g_secondary_stack = c->kernel_rsp;
        g_secondary_idx = (uint64_t)idx;
        clean_dcache(&g_secondary_ttbr1, 8);
        clean_dcache(&g_secondary_stack, 8);
        clean_dcache(&g_secondary_idx, 8);
        int before = g_online;
        g_cpu_start_step = 0;
        clean_dcache((const void*)&g_cpu_start_step, 4);
        int64_t r = phone ? (lt29i_cpu_on(ctx.ids[i], (uint32_t)entry) ? 0 : -1)
                          : psci_call(0x84000003, ctx.ids[i], entry, (uint64_t)idx);   // CPU_ON
        if (r != 0) {
            kern::kprintf("[smp] CPU_ON %lx failed: %ld\n", ctx.ids[i], r);
            continue;
        }
        for (int w = 0; w < 10000 && g_online == before; w++) udelay(100);
        if (g_online == before) {
            asm volatile("mcr p15, 0, %0, c7, c14, 1; dsb sy" ::"r"((uintptr_t)&g_cpu_start_step & ~63u) : "memory");
            kern::kprintf("[smp] CPU %lx did not come up (step %u)\n", ctx.ids[i], g_cpu_start_step);
            break;   // its stack and the shared start-up words may still be in use
        }
        idx++;
    }
    g_cpu_count = g_online;
    LOG("smp", "%d CPU(s) online", g_cpu_count);
}

// ---------------------------------------------------------------- misc
bool hw_random(uint64_t*) { return false; }

void cpu_brand(char vendor[16], char brand[49]) {
    uint32_t midr = MOS_CP15_READ(c0, c0, 0);
    uint32_t impl = (midr >> 24) & 0xFF, part = (midr >> 4) & 0xFFF;
    const char* v = impl == 0x41 ? "ARM" : impl == 0x51 ? "Qualcomm" : "unknown";
    strncpy(vendor, v, 15);
    vendor[15] = 0;
    const char* p = nullptr;
    if (impl == 0x41) {
        switch (part) {
        case 0xC07: p = "Cortex-A7"; break;
        case 0xC08: p = "Cortex-A8"; break;
        case 0xC09: p = "Cortex-A9"; break;
        case 0xC0D: p = "Cortex-A12"; break;
        case 0xC0E: p = "Cortex-A17"; break;
        case 0xC0F: p = "Cortex-A15"; break;
        }
    } else if (impl == 0x51) {
        switch (part) {
        case 0x04D: p = "Krait"; break;
        case 0x06F: p = "Krait"; break;
        case 0x02D: p = "Scorpion"; break;
        }
    }
    if (p) kern::ksnprintf(brand, 49, "%s r%up%u", p, (midr >> 20) & 0xF, midr & 0xF);
    else kern::ksnprintf(brand, 49, "ARMv7 CPU (MIDR %08x)", midr);
}

void power_off() {
    if (g_board == Board::LT29i) lt29i_reboot();
    psci_call(0x84000008, 0, 0, 0);   // SYSTEM_OFF
}

void reboot() {
    if (g_board == Board::LT29i) lt29i_reboot();
    psci_call(0x84000009, 0, 0, 0);   // SYSTEM_RESET
    halt_forever();
}

// QEMU semihosting SYS_EXIT_EXTENDED (needs -semihosting); the exit status is code.
void debug_exit(uint32_t code) {
    if (g_board == Board::LT29i) lt29i_exit(code);   // no semihosting off QEMU
    static uint32_t block[2];
    block[0] = 0x20026;   // ADP_Stopped_ApplicationExit
    block[1] = code;
    arm_semihost(0x20, block);
}

void sync_icache(uint64_t va, size_t len) {
    if (!len) return;
    uint32_t ctr = MOS_CP15_READ(c0, c0, 1);
    uint32_t dline = 4u << ((ctr >> 16) & 0xF);
    for (uintptr_t a = (uintptr_t)va & ~(dline - 1); a < (uintptr_t)(va + len); a += dline)
        asm volatile("mcr p15, 0, %0, c7, c11, 1" ::"r"(a) : "memory");   // DCCMVAU
    asm volatile("dsb ish; mcr p15, 0, %0, c7, c1, 0; mcr p15, 0, %0, c7, c1, 6; dsb ish; isb" ::"r"(0)
                 : "memory");   // ICIALLUIS, BPIALLIS
}

} // namespace arch
