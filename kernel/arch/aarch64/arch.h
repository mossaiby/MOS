// AArch64 implementation of the architecture interface (see arch/arch.h).
// The kernel runs at EL1 with TTBR1 holding the kernel half and TTBR0 the user half.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace sched { struct Thread; }

namespace arch {

constexpr const char* NAME = "aarch64";
constexpr uint16_t ELF_MACHINE = 183;  // EM_AARCH64
constexpr uint64_t USER_HALF_END = 0x800000000000ull;   // 48-bit TTBR0 range
constexpr size_t FPU_STATE_SIZE = 528;                  // q0..q31, fpsr, fpcr (+pad)
constexpr int MAX_CPUS = 64;

// ---- CPU primitives
static inline void cli() { asm volatile("msr daifset, #2" ::: "memory"); }
static inline void sti() { asm volatile("msr daifclr, #2" ::: "memory"); }
static inline void hlt() { asm volatile("wfi" ::: "memory"); }
static inline void pause() { asm volatile("yield"); }
static inline uint64_t read_daif() { uint64_t v; asm volatile("mrs %0, daif" : "=r"(v)::"memory"); return v; }
static inline bool irqs_enabled() { return !(read_daif() & (1u << 7)); }
static inline uint64_t irq_save() { uint64_t f = read_daif(); cli(); return f; }
static inline void irq_restore(uint64_t f) { if (!(f & (1u << 7))) sti(); }
[[noreturn]] static inline void halt_forever() { for (;;) { cli(); hlt(); } }
static inline void isb() { asm volatile("isb" ::: "memory"); }
static inline void dsb_sy() { asm volatile("dsb sy" ::: "memory"); }

#define MOS_SYSREG_READ(name) ({ uint64_t _v; asm volatile("mrs %0, " #name : "=r"(_v)::"memory"); _v; })
#define MOS_SYSREG_WRITE(name, v) asm volatile("msr " #name ", %0" ::"r"((uint64_t)(v)) : "memory")

// Privileged Access Never (ARMv8.1, the counterpart of x86 SMAP): with PSTATE.PAN set the kernel
// faults on any access to a user page; the user-copy routines clear it around their accesses.
// MSR PAN, #imm is written as an instruction word so the kernel still builds for ARMv8.0.
extern bool g_pan_enabled;
static inline void user_access_begin() { if (g_pan_enabled) asm volatile(".inst 0xd500409f" ::: "memory"); } // PAN = 0
static inline void user_access_end() { if (g_pan_enabled) asm volatile(".inst 0xd500419f" ::: "memory"); }   // PAN = 1
// Copies to or from user memory that survive a fault (see vectors.S); same contract as x86.
extern "C" uint64_t arch_copy_user(void* dst, const void* src, size_t n);
extern "C" uint64_t arch_load_user_u32(const volatile uint32_t* p, uint32_t* out);
uint64_t user_copy_fixup(uint64_t pc);
// Recovery point for deliberately faulting probes (tests), as on x86.
struct FaultFixup {
    uint64_t fault_rip, resume_rip;
    volatile int hits;
};
extern FaultFixup g_fixup;

static inline void invlpg(uint64_t va) {
    asm volatile("dsb ishst; tlbi vaae1is, %0; dsb ish; isb" ::"r"(va >> 12) : "memory");
}
static inline uint64_t cntfrq() { return MOS_SYSREG_READ(cntfrq_el0); }
static inline uint64_t cntvct() { isb(); return MOS_SYSREG_READ(cntvct_el0); }
// Busy-wait (generic timer).
static inline void udelay(uint64_t us) {
    uint64_t end = cntvct() + cntfrq() * us / 1000000;
    while (cntvct() < end) pause();
}

// Device register access, ordered against normal-memory accesses (DMA descriptors) the way
// Linux's readl/writel are: a write waits for earlier stores, later loads wait for a read.
static inline uint32_t mmio_read32(const volatile void* p) {
    uint32_t v = *(const volatile uint32_t*)p;
    asm volatile("dmb oshld" ::: "memory");
    return v;
}
static inline void mmio_write32(volatile void* p, uint32_t v) {
    asm volatile("dmb oshst" ::: "memory");
    *(volatile uint32_t*)p = v;
}
static inline void mb() { asm volatile("dsb sy" ::: "memory"); }

// ---- port I/O: the PCI host's I/O space window (arch/aarch64/pci_host.cpp); ports outside it
// read as all ones, like an empty bus.
extern volatile uint8_t* g_pci_io;
extern uint32_t g_pci_io_size;
template <typename T>
static inline T io_read(uint16_t port) {
    if (!g_pci_io || port + sizeof(T) > g_pci_io_size) return (T)~T(0);
    T v = *(volatile T*)(g_pci_io + port);
    asm volatile("dmb oshld" ::: "memory");
    return v;
}
template <typename T>
static inline void io_write(uint16_t port, T v) {
    if (!g_pci_io || port + sizeof(T) > g_pci_io_size) return;
    asm volatile("dmb oshst" ::: "memory");
    *(volatile T*)(g_pci_io + port) = v;
}
static inline uint8_t inb(uint16_t p) { return io_read<uint8_t>(p); }
static inline uint16_t inw(uint16_t p) { return io_read<uint16_t>(p); }
static inline void insw(uint16_t p, uint16_t* buf, uint64_t words) { while (words--) *buf++ = io_read<uint16_t>(p); }
static inline uint32_t inl(uint16_t p) { return io_read<uint32_t>(p); }
static inline void outb(uint16_t p, uint8_t v) { io_write(p, v); }
static inline void outw(uint16_t p, uint16_t v) { io_write(p, v); }
static inline void outl(uint16_t p, uint32_t v) { io_write(p, v); }

// ---- interrupt frame: built by vectors.S on every exception
struct InterruptFrame {
    uint64_t x[31];     // 0
    uint64_t sp;        // 248 SP_EL0 when from EL0, else the interrupted SP_EL1
    uint64_t elr;       // 256
    uint64_t spsr;      // 264
    uint64_t esr;       // 272
    uint64_t far;       // 280
    uint64_t kind;      // 288 0 sync, 1 irq, 2 fiq, 3 serror
    uint64_t orig_x0;   // 296 x0 at system call entry (for restarts)
};
static_assert(sizeof(InterruptFrame) == 304, "vectors.S frame layout");

using InterruptHandler = void (*)(InterruptFrame* f);

// Interrupt numbers are GIC INTIDs (SGI 0-15, PPI 16-31, SPI 32+).
constexpr int MAX_IRQS = 1024;
constexpr int IRQ_IPI_RESCHED = 1;   // SGI
constexpr int IRQ_IPI_TLB = 2;       // SGI
constexpr int IRQ_IPI_HALT = 3;      // SGI
constexpr int IRQ_VTIMER = 27;       // PPI: EL1 virtual timer
void set_handler(int irq, InterruptHandler h);
void irq_enable(int irq);            // unmask at the interrupt controller (this CPU for SGIs/PPIs)
// Device interrupt with a context pointer (one handler per line); also enables it.
bool request_irq(int irq, void (*fn)(void* ctx), void* ctx);
// i-th "virtio,mmio" transport window from the device tree; false past the last one.
bool virtio_mmio_window(int i, uint64_t* phys, int* irq);
extern bool (*user_fault_hook)(InterruptFrame* f, uint64_t fault_addr);
extern bool (*page_fault_hook)(InterruptFrame* f, uint64_t addr);
extern void (*user_return_hook)(InterruptFrame* f);
void dump_frame(const InterruptFrame* f);

// ---- per-CPU data (TPIDR_EL1)
struct Cpu {
    Cpu* self;
    uint64_t kernel_rsp;
    uint64_t user_rsp;
    int id;
    uint64_t mpidr;
    bool online;
    sched::Thread* current;
    sched::Thread* idle;
    uint64_t ticks;
    uint64_t idle_ticks;
    uint64_t busy_ticks;
};
extern Cpu g_cpus[];
extern int g_cpu_count;
static inline Cpu* this_cpu() { return (Cpu*)MOS_SYSREG_READ(tpidr_el1); }
void smp_init();
void tlb_shootdown();

// ---- frame accessors
inline uint64_t frame_pc(const InterruptFrame* f) { return f->elr; }
inline void frame_set_pc(InterruptFrame* f, uint64_t v) { f->elr = v; }
inline uint64_t frame_sp(const InterruptFrame* f) { return f->sp; }
inline void frame_set_sp(InterruptFrame* f, uint64_t v) { f->sp = v; }
inline uint64_t frame_fp(const InterruptFrame* f) { return f->x[29]; }
inline uint64_t frame_ret(const InterruptFrame* f) { return f->x[0]; }
inline void frame_set_ret(InterruptFrame* f, uint64_t v) { f->x[0] = v; }
inline bool frame_from_user(const InterruptFrame* f) { return (f->spsr & 0xF) == 0; }
inline bool frame_irqs_on(const InterruptFrame* f) { return !(f->spsr & (1u << 7)); }
inline void frame_init_user(InterruptFrame* f, uint64_t pc, uint64_t sp, uint64_t arg) {
    *f = InterruptFrame{};
    f->elr = pc;
    f->sp = sp;
    f->spsr = 0;        // EL0t, all exceptions unmasked
    f->x[0] = arg;
}
// Keep only the condition flags of a user-supplied SPSR: EL0t, interrupts on.
inline void frame_sanitize_user(InterruptFrame* f) { f->spsr &= 0xF0000000u; }
inline uint64_t frame_syscall_nr(const InterruptFrame* f) { return f->x[8]; }
inline void frame_syscall_args(const InterruptFrame* f, uint64_t a[6]) {
    for (int i = 0; i < 6; i++) a[i] = f->x[i];
}
inline void frame_rewind_syscall(InterruptFrame* f, int64_t nr) {
    f->x[8] = (uint64_t)nr;
    f->x[0] = f->orig_x0;
    f->elr -= 4;        // svc #0
}

// ---- faults
enum class FaultKind { Segv, Bus, Fpe, Ill, Trap };
constexpr uint64_t PF_PRESENT = 1, PF_WRITE = 2, PF_USER = 4, PF_FETCH = 16;
inline uint32_t esr_class(const InterruptFrame* f) { return (f->esr >> 26) & 0x3F; }
inline bool frame_is_page_fault(const InterruptFrame* f) {
    uint32_t ec = esr_class(f);
    return f->kind == 0 && (ec == 0x20 || ec == 0x21 || ec == 0x24 || ec == 0x25);
}
FaultKind frame_fault_kind(const InterruptFrame* f);
const char* frame_fault_name(const InterruptFrame* f);
uint64_t frame_fault_code(const InterruptFrame* f);    // x86-style PF_* bits from the syndrome
inline uint64_t frame_fault_addr(const InterruptFrame* f) { return frame_is_page_fault(f) ? f->far : f->elr; }
void dump_user_regs(const InterruptFrame* f);

// ---- FPU/SIMD state and TLS
extern "C" void fpu_save_state(void*);
extern "C" void fpu_restore_state(const void*);
inline void fpu_save(void* s) { fpu_save_state(s); }
inline void fpu_restore(const void* s) { fpu_restore_state(s); }
void fpu_init_template(uint8_t* s);
void fpu_sanitize(uint8_t* s);
inline uint64_t tls_read() { return MOS_SYSREG_READ(tpidr_el0); }
inline void tls_write(uint64_t v) { MOS_SYSREG_WRITE(tpidr_el0, v); }

// ---- threads
uint64_t thread_init_kernel(uint64_t kstack_top, void (*fn)(void*), void* arg);
uint64_t thread_init_user(uint64_t kstack_top, InterruptFrame** frame_out);
inline InterruptFrame* thread_user_frame(uint64_t kstack_top) {
    return (InterruptFrame*)(kstack_top - sizeof(InterruptFrame));
}
// Exceptions from EL0 land on SP_EL1, which equals the top of the thread's kernel stack
// whenever the thread runs in user mode; nothing to program.
inline void thread_set_kernel_stack(Cpu* c, uint64_t top) { c->kernel_rsp = top; }
inline void idle_wait() { asm volatile("wfi; msr daifclr, #2" ::: "memory"); }
void set_resched_handler(InterruptHandler h);
void send_resched_ipi(int cpu);
void flush_tlb_local();

void timer_start_periodic(uint32_t hz, InterruptHandler h);
void set_syscall_trap(InterruptHandler h);
inline void syscall_cpu_init() {}

// ---- devices (arch/aarch64/devices.cpp)
void probe_storage();      // platform hooks called from dev::probe_* (drivers/devices.h)
void probe_late();
void probe_network();
void devices_shutdown();

// ---- boot
void cpu_init_bsp();
void platform_init();

// ---- misc
inline uint64_t cycle_counter() { return cntvct(); }
bool hw_random(uint64_t* out);
void cpu_brand(char vendor[16], char brand[49]);
void power_off();
[[noreturn]] void reboot();
bool power_button_init(void (*on_press)());
void debug_exit(uint32_t code);    // QEMU semihosting exit (test runs)

// Make instruction fetches see newly written code (user program loading).
void sync_icache(uint64_t va, size_t len);

} // namespace arch
