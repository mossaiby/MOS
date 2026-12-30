// ARMv7-A implementation of the architecture interface (see arch/arch.h).
// The kernel runs in SVC mode with LPAE page tables: TTBR1 maps the kernel half (2-4 GiB),
// TTBR0 the user half (0-2 GiB). Every exception is handled in SVC mode on the thread's kernel
// stack (vectors.S switches there from the IRQ/abort/undefined modes).
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace sched { struct Thread; }

namespace arch {

constexpr const char* NAME = "armv7";
constexpr uint16_t ELF_MACHINE = 40;                    // EM_ARM
constexpr uint64_t USER_HALF_END = 0x80000000ull;       // TTBR0 range (T0SZ = 1)
constexpr size_t FPU_STATE_SIZE = 272;                  // d0..d31, fpscr (+pad)
constexpr int MAX_CPUS = 8;

// ---- CPU primitives
static inline void cli() { asm volatile("cpsid i" ::: "memory"); }
static inline void sti() { asm volatile("cpsie i" ::: "memory"); }
static inline void hlt() { asm volatile("wfi" ::: "memory"); }
static inline void pause() { asm volatile("yield"); }
static inline uint32_t read_cpsr() { uint32_t v; asm volatile("mrs %0, cpsr" : "=r"(v)::"memory"); return v; }
static inline bool irqs_enabled() { return !(read_cpsr() & (1u << 7)); }
static inline uint64_t irq_save() { uint64_t f = read_cpsr(); cli(); return f; }
static inline void irq_restore(uint64_t f) { if (!(f & (1u << 7))) sti(); }
[[noreturn]] static inline void halt_forever() { for (;;) { cli(); hlt(); } }
static inline void isb() { asm volatile("isb" ::: "memory"); }
static inline void dsb_sy() { asm volatile("dsb sy" ::: "memory"); }

// CP15 access: MOS_CP15_READ(c13, c0, 4) is "mrc p15, 0, r, c13, c0, 4"
#define MOS_CP15_READ(crn, crm, op2) ({ uint32_t _v; asm volatile("mrc p15, 0, %0, " #crn ", " #crm ", " #op2 : "=r"(_v)::"memory"); _v; })
#define MOS_CP15_WRITE(crn, crm, op2, v) asm volatile("mcr p15, 0, %0, " #crn ", " #crm ", " #op2 ::"r"((uint32_t)(v)) : "memory")

// ARMv7 has no PAN: the kernel half and user half are separated by the translation tables only.
static inline void user_access_begin() {}
static inline void user_access_end() {}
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

// TLBIMVAAIS: this page, every ASID, inner shareable
static inline void invlpg(uint64_t va) {
    asm volatile("dsb ishst; mcr p15, 0, %0, c8, c3, 3; dsb ish; isb" ::"r"((uint32_t)va & ~0xFFFu) : "memory");
}
static inline uint64_t cntfrq() { return MOS_CP15_READ(c14, c0, 0); }
static inline uint64_t cntvct() {
    uint32_t lo, hi;
    isb();
    asm volatile("mrrc p15, 1, %0, %1, c14" : "=r"(lo), "=r"(hi)::"memory");
    return ((uint64_t)hi << 32) | lo;
}
// The system counter: the generic timer's, or on a CPU without one (the LT29i's Krait) the
// KPSS debug timer, a 32-bit 6.75 MHz count widened to 64 bits (arch/armv7/lt29i.cpp).
extern volatile uint32_t* g_kpss_count;
uint64_t kpss_counter();
constexpr uint64_t KPSS_DGT_HZ = 6750000;
static inline uint64_t counter() { return g_kpss_count ? kpss_counter() : cntvct(); }
static inline uint64_t counter_hz() { return g_kpss_count ? KPSS_DGT_HZ : cntfrq(); }
// Busy-wait.
static inline void udelay(uint64_t us) {
    uint64_t end = counter() + counter_hz() * us / 1000000;
    while (counter() < end) pause();
}

// Device register access, ordered against normal-memory accesses (DMA descriptors) like
// Linux's readl/writel. ARMv7 has no load-only barrier, so reads use a full DMB.
static inline uint32_t mmio_read32(const volatile void* p) {
    uint32_t v = *(const volatile uint32_t*)p;
    asm volatile("dmb osh" ::: "memory");
    return v;
}
static inline void mmio_write32(volatile void* p, uint32_t v) {
    asm volatile("dmb oshst" ::: "memory");
    *(volatile uint32_t*)p = v;
}
static inline void mb() { asm volatile("dsb sy" ::: "memory"); }

// ---- port I/O: the PCI host's I/O space window (arch/arm/pci_host.cpp); ports outside it
// read as all ones, like an empty bus.
extern volatile uint8_t* g_pci_io;
extern uint32_t g_pci_io_size;
template <typename T>
static inline T io_read(uint16_t port) {
    if (!g_pci_io || port + sizeof(T) > g_pci_io_size) return (T)~T(0);
    T v = *(volatile T*)(g_pci_io + port);
    asm volatile("dmb osh" ::: "memory");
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

// ---- interrupt frame: built by vectors.S on every exception, on the SVC stack
struct InterruptFrame {
    uint32_t kind;      // 0   0 svc, 1 irq, 2 data abort, 3 prefetch abort, 4 undefined
    uint32_t fsr;       // 4   DFSR or IFSR (aborts)
    uint32_t far;       // 8   DFAR or IFAR (aborts)
    uint32_t orig_r0;   // 12  r0 at system call entry (for restarts)
    uint32_t pad;       // 16  keeps the frame 8-byte aligned
    uint32_t r[13];     // 20  r0..r12
    uint32_t sp;        // 72  interrupted SP (SP_usr from user mode, else SP_svc before the frame)
    uint32_t lr;        // 76  interrupted LR (LR_usr or LR_svc)
    uint32_t pc;        // 80  return address (srsdb)
    uint32_t cpsr;      // 84  interrupted CPSR (srsdb)
};
static_assert(sizeof(InterruptFrame) == 88, "vectors.S frame layout");
constexpr uint32_t FRAME_SVC = 0, FRAME_IRQ = 1, FRAME_DABT = 2, FRAME_PABT = 3, FRAME_UND = 4;

using InterruptHandler = void (*)(InterruptFrame* f);

// Interrupt numbers are GIC INTIDs (SGI 0-15, PPI 16-31, SPI 32+).
constexpr int MAX_IRQS = 1024;
constexpr int IRQ_IPI_RESCHED = 1;   // SGI
constexpr int IRQ_IPI_TLB = 2;       // SGI
constexpr int IRQ_IPI_HALT = 3;      // SGI
constexpr int IRQ_VTIMER = 27;       // PPI: virtual timer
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

// ---- per-CPU data (TPIDRPRW)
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
static inline Cpu* this_cpu() { return (Cpu*)MOS_CP15_READ(c13, c0, 4); }
void smp_init();
void tlb_shootdown();

// ---- frame accessors
constexpr uint32_t PSR_MODE_MASK = 0x1F, PSR_USR = 0x10, PSR_SVC = 0x13, PSR_T = 1u << 5;
inline uint64_t frame_pc(const InterruptFrame* f) { return f->pc; }
inline void frame_set_pc(InterruptFrame* f, uint64_t v) { f->pc = (uint32_t)v; }
inline uint64_t frame_sp(const InterruptFrame* f) { return f->sp; }
inline void frame_set_sp(InterruptFrame* f, uint64_t v) { f->sp = (uint32_t)v; }
inline uint64_t frame_fp(const InterruptFrame* f) { return f->r[11]; }
inline uint64_t frame_ret(const InterruptFrame* f) { return f->r[0]; }
inline void frame_set_ret(InterruptFrame* f, uint64_t v) { f->r[0] = (uint32_t)v; }
inline bool frame_from_user(const InterruptFrame* f) { return (f->cpsr & PSR_MODE_MASK) == PSR_USR; }
inline bool frame_irqs_on(const InterruptFrame* f) { return !(f->cpsr & (1u << 7)); }
inline void frame_init_user(InterruptFrame* f, uint64_t pc, uint64_t sp, uint64_t arg) {
    *f = InterruptFrame{};
    f->pc = (uint32_t)pc & ~1u;
    f->sp = (uint32_t)sp;
    f->cpsr = PSR_USR | ((pc & 1) ? PSR_T : 0);   // an odd entry point is Thumb code
    f->r[0] = (uint32_t)arg;
}
// Keep only the condition flags, GE bits and Thumb state of a user-supplied CPSR: user mode,
// interrupts on, little-endian.
inline void frame_sanitize_user(InterruptFrame* f) {
    f->cpsr = (f->cpsr & (0xF8000000u | 0x000F0000u | PSR_T | 0x0600FC00u)) | PSR_USR;
}
inline uint64_t frame_syscall_nr(const InterruptFrame* f) { return f->r[7]; }
inline void frame_syscall_args(const InterruptFrame* f, uint64_t a[6]) {
    // sign-extended: negative ints and longs (offsets, AT_FDCWD, -1 timeouts) keep their value;
    // user pointers are below 2 GiB, so they do not change
    for (int i = 0; i < 6; i++) a[i] = (uint64_t)(int64_t)(int32_t)f->r[i];
}
inline void frame_rewind_syscall(InterruptFrame* f, int64_t nr) {
    f->r[7] = (uint32_t)nr;
    f->r[0] = f->orig_r0;
    f->pc -= (f->cpsr & PSR_T) ? 2 : 4;   // svc #0
}

// ---- faults
enum class FaultKind { Segv, Bus, Fpe, Ill, Trap };
constexpr uint64_t PF_PRESENT = 1, PF_WRITE = 2, PF_USER = 4, PF_FETCH = 16;
// Long-descriptor fault status: translation (0b0001LL), access flag (0b0010LL), permission (0b0011LL).
// A short-descriptor status (FSR.LPAE clear: no LPAE, vmm.cpp) is converted to that form.
inline uint32_t fsr_status(const InterruptFrame* f) {
    if (f->fsr & (1u << 9)) return f->fsr & 0x3F;
    switch ((f->fsr & 0xF) | ((f->fsr >> 6) & 0x10)) {
    case 0x5: return 0x05;   // translation, section
    case 0x7: return 0x07;   // translation, page
    case 0x3: return 0x09;   // access flag, section
    case 0x6: return 0x0B;   // access flag, page
    case 0xD: return 0x0D;   // permission, section
    case 0xF: return 0x0F;   // permission, page
    case 0x1: return 0x21;   // alignment
    case 0x2: return 0x22;   // debug
    default: return 0x10;    // external abort and the rest
    }
}
inline bool frame_is_page_fault(const InterruptFrame* f) {
    if (f->kind != FRAME_DABT && f->kind != FRAME_PABT) return false;
    uint32_t st = fsr_status(f) >> 2;
    return st == 1 || st == 2 || st == 3;
}
FaultKind frame_fault_kind(const InterruptFrame* f);
const char* frame_fault_name(const InterruptFrame* f);
uint64_t frame_fault_code(const InterruptFrame* f);    // x86-style PF_* bits from the status
inline uint64_t frame_fault_addr(const InterruptFrame* f) { return frame_is_page_fault(f) ? f->far : f->pc; }
void dump_user_regs(const InterruptFrame* f);

// ---- FPU/SIMD state and TLS
extern "C" void fpu_save_state(void*);
extern "C" void fpu_restore_state(const void*);
inline void fpu_save(void* s) { fpu_save_state(s); }
inline void fpu_restore(const void* s) { fpu_restore_state(s); }
void fpu_init_template(uint8_t* s);
void fpu_sanitize(uint8_t* s);
// The user thread pointer is TPIDRURO (read-only to user code, set through a system call), as
// on Linux.
inline uint64_t tls_read() { return MOS_CP15_READ(c13, c0, 3); }
inline void tls_write(uint64_t v) { MOS_CP15_WRITE(c13, c0, 3, v); }

// ---- threads
uint64_t thread_init_kernel(uint64_t kstack_top, void (*fn)(void*), void* arg);
uint64_t thread_init_user(uint64_t kstack_top, InterruptFrame** frame_out);
inline InterruptFrame* thread_user_frame(uint64_t kstack_top) {
    return (InterruptFrame*)(uintptr_t)(kstack_top - sizeof(InterruptFrame));
}
// Exceptions from user mode land on SP_svc, which equals the top of the thread's kernel stack
// whenever the thread runs in user mode; nothing to program.
inline void thread_set_kernel_stack(Cpu* c, uint64_t top) { c->kernel_rsp = top; }
inline void idle_wait() { asm volatile("wfi; cpsie i" ::: "memory"); }
void set_resched_handler(InterruptHandler h);
void send_resched_ipi(int cpu);
void flush_tlb_local();

void timer_start_periodic(uint32_t hz, InterruptHandler h);
void set_syscall_trap(InterruptHandler h);
inline void syscall_cpu_init() {}

// ---- devices (arch/arm/devices.cpp)
void probe_storage();      // platform hooks called from dev::probe_* (drivers/devices.h)
void probe_late();
void probe_network();
void devices_shutdown();

// ---- boot
void cpu_init_bsp();
void platform_init();

// ---- misc
inline uint64_t cycle_counter() { return counter(); }
bool hw_random(uint64_t* out);
void cpu_brand(char vendor[16], char brand[49]);
void power_off();
[[noreturn]] void reboot();
bool power_button_init(void (*on_press)());
void debug_exit(uint32_t code);    // QEMU semihosting exit (test runs)

// Make instruction fetches see newly written code (user program loading).
void sync_icache(uint64_t va, size_t len);

} // namespace arch
