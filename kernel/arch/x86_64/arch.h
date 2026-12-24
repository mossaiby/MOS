// x86-64 implementation of the architecture interface (see arch/arch.h).
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/apic.h"
#include "arch/x86_64/acpi.h"
#include "arch/x86_64/gdt.h"

struct mos_ucontext_s;

namespace arch {

constexpr const char* NAME = "x86_64";
constexpr uint16_t ELF_MACHINE = 62;   // EM_X86_64
// Instruction fetches see stores without help on x86.
inline void sync_icache(uint64_t, size_t) {}
constexpr uint64_t USER_HALF_END = 0x800000000000ull;   // first non-canonical user address
constexpr size_t FPU_STATE_SIZE = 512;                  // FXSAVE image

// ---- interrupt frame accessors (generic code never names registers)
inline uint64_t frame_pc(const InterruptFrame* f) { return f->rip; }
inline void frame_set_pc(InterruptFrame* f, uint64_t v) { f->rip = v; }
inline uint64_t frame_sp(const InterruptFrame* f) { return f->rsp; }
inline void frame_set_sp(InterruptFrame* f, uint64_t v) { f->rsp = v; }
inline uint64_t frame_fp(const InterruptFrame* f) { return f->rbp; }
inline uint64_t frame_ret(const InterruptFrame* f) { return f->rax; }
inline void frame_set_ret(InterruptFrame* f, uint64_t v) { f->rax = v; }
inline bool frame_from_user(const InterruptFrame* f) { return f->cs & 3; }
inline bool frame_irqs_on(const InterruptFrame* f) { return f->rflags & (1ull << 9); }
// A new user context at pc with stack sp and the first argument register = arg.
inline void frame_init_user(InterruptFrame* f, uint64_t pc, uint64_t sp, uint64_t arg) {
    *f = InterruptFrame{};
    f->rip = pc;
    f->cs = USER_CS;
    f->rflags = 0x202;
    f->rsp = sp;
    f->ss = USER_DS;
    f->rdi = arg;
}
// A frame copied from user-controlled or inherited state: force user mode and safe flags.
inline void frame_sanitize_user(InterruptFrame* f) {
    f->cs = USER_CS;
    f->ss = USER_DS;
    f->rflags = (f->rflags & 0x40DD5) | 0x202;
}
// System calls: number and arguments (SYSCALL / int 0x80 convention).
inline uint64_t frame_syscall_nr(const InterruptFrame* f) { return f->rax; }
inline void frame_syscall_args(const InterruptFrame* f, uint64_t a[6]) {
    a[0] = f->rdi; a[1] = f->rsi; a[2] = f->rdx; a[3] = f->r10; a[4] = f->r8; a[5] = f->r9;
}
// Make the interrupted system call `nr` run again when the frame returns.
inline void frame_rewind_syscall(InterruptFrame* f, int64_t nr) {
    f->rax = (uint64_t)nr;
    f->rip -= 2; // both `syscall` (0F 05) and `int 0x80` (CD 80) are two bytes
}

// ---- faults
enum class FaultKind { Segv, Bus, Fpe, Ill, Trap };
inline bool frame_is_page_fault(const InterruptFrame* f) { return f->vector == 14; }
FaultKind frame_fault_kind(const InterruptFrame* f);
const char* frame_fault_name(const InterruptFrame* f);
// x86 page-fault error code bits; other architectures translate their syndrome to these.
constexpr uint64_t PF_PRESENT = 1, PF_WRITE = 2, PF_USER = 4, PF_FETCH = 16;
inline uint64_t frame_fault_code(const InterruptFrame* f) { return f->error; }
inline uint64_t frame_fault_addr(const InterruptFrame* f) { return f->vector == 14 ? read_cr2() : f->rip; }
// Registers worth printing when a user program dies of a fault.
void dump_user_regs(const InterruptFrame* f);

// ---- FPU / SIMD state of user threads and thread-local storage
extern "C" void fx_save(void*);
extern "C" void fx_restore(const void*);
inline void fpu_save(void* s) { fx_save(s); }
inline void fpu_restore(const void* s) { fx_restore(s); }
void fpu_init_template(uint8_t* s);     // the state a new thread starts with
void fpu_sanitize(uint8_t* s);          // make a user-supplied image safe to load
inline uint64_t tls_read() { return rdmsr(MSR_FS_BASE); }
inline void tls_write(uint64_t v) { wrmsr(MSR_FS_BASE, v); }

// ---- threads
// Prepare a kernel stack so that the first switch to it runs fn(arg). Returns the saved stack pointer.
uint64_t thread_init_kernel(uint64_t kstack_top, void (*fn)(void*), void* arg);
// Prepare a kernel stack whose first switch returns to user mode through the frame at its top.
uint64_t thread_init_user(uint64_t kstack_top, InterruptFrame** frame_out);
inline InterruptFrame* thread_user_frame(uint64_t kstack_top) {
    return (InterruptFrame*)(kstack_top - sizeof(InterruptFrame));
}
inline void thread_set_kernel_stack(Cpu* c, uint64_t top) {
    c->kernel_rsp = top;
    tss_set_kernel_stack(c->tables.tss, top);
}
// Enable interrupts and wait for one, with no wake-up lost in between.
inline void idle_wait() { asm volatile("sti; hlt" ::: "memory"); }
void set_resched_handler(InterruptHandler h);
inline void send_resched_ipi(int cpu) { lapic_send_ipi(g_cpus[cpu].apic_id, VEC_IPI_RESCHED); }
inline void flush_tlb_local() { write_cr3(read_cr3()); }

// Periodic timer interrupt on every CPU that calls this (the BSP calibrates first).
inline void timer_start_periodic(uint32_t hz, InterruptHandler h) {
    set_handler(VEC_LAPIC_TIMER, h);
    timer_calibrate();
    timer_start(hz);
}

// System calls: the software-interrupt path (int 0x80) and this CPU's SYSCALL MSRs.
inline void set_syscall_trap(InterruptHandler h) { set_handler(VEC_SYSCALL, h); }
void syscall_cpu_init();

// ---- devices (arch/<arch>/devices.cpp)
void probe_storage();      // platform hooks called from dev::probe_* (drivers/devices.h)      // disks, before the root file system is mounted
void probe_late();         // input and hot-plug buses, after the root mount
void probe_network();      // network adapters
void devices_shutdown();   // flush and stop controllers before power-off

// ---- boot (arch/<arch>/...): kmain calls these in order
void cpu_init_bsp();       // exception vectors and the boot CPU's tables; after the heap
void platform_init();      // interrupt controllers and firmware tables; before the timer
void smp_init();           // start the other CPUs; after the scheduler

// ---- misc
inline uint64_t cycle_counter() { return rdtsc(); }
bool hw_random(uint64_t* out);          // false if the CPU has no random number instruction
void cpu_brand(char vendor[16], char brand[49]); // vendor and model strings
inline void power_off() { acpi_poweroff(); }
[[noreturn]] inline void reboot() { acpi_reboot(); }
inline bool power_button_init(void (*on_press)()) { return acpi_power_button_init(on_press); }
inline void debug_exit(uint32_t code) { outl(0xF4, code); } // QEMU isa-debug-exit

} // namespace arch
