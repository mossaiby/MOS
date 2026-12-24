// x86-64 CPU primitives (HAL). Architecture-independent code uses only these.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace arch {

static inline void outb(uint16_t p, uint8_t v) { asm volatile("outb %0, %1" ::"a"(v), "Nd"(p)); }
static inline void outw(uint16_t p, uint16_t v) { asm volatile("outw %0, %1" ::"a"(v), "Nd"(p)); }
static inline void outl(uint16_t p, uint32_t v) { asm volatile("outl %0, %1" ::"a"(v), "Nd"(p)); }
static inline uint8_t inb(uint16_t p) { uint8_t v; asm volatile("inb %1, %0" : "=a"(v) : "Nd"(p)); return v; }
static inline uint16_t inw(uint16_t p) { uint16_t v; asm volatile("inw %1, %0" : "=a"(v) : "Nd"(p)); return v; }
static inline uint32_t inl(uint16_t p) { uint32_t v; asm volatile("inl %1, %0" : "=a"(v) : "Nd"(p)); return v; }
static inline void io_wait() { outb(0x80, 0); }

static inline void cli() { asm volatile("cli" ::: "memory"); }
static inline void sti() { asm volatile("sti" ::: "memory"); }
static inline void hlt() { asm volatile("hlt" ::: "memory"); }
static inline void insw(uint16_t port, uint16_t* buf, uint64_t words) {
    asm volatile("rep insw" : "+D"(buf), "+c"(words) : "d"(port) : "memory");
}
static inline void pause() { asm volatile("pause"); }
// Device register access (uncached MMIO is strongly ordered on x86: compiler barriers only).
static inline uint32_t mmio_read32(const volatile void* p) {
    uint32_t v = *(const volatile uint32_t*)p;
    asm volatile("" ::: "memory");
    return v;
}
static inline void mmio_write32(volatile void* p, uint32_t v) {
    asm volatile("" ::: "memory");
    *(volatile uint32_t*)p = v;
}
static inline void mb() { asm volatile("mfence" ::: "memory"); }

static inline uint64_t read_flags() { uint64_t f; asm volatile("pushfq; popq %0" : "=r"(f)::"memory"); return f; }
static inline bool irqs_enabled() { return read_flags() & (1u << 9); }
// Save interrupt state and disable; restore with irq_restore.
static inline uint64_t irq_save() { uint64_t f = read_flags(); cli(); return f; }
static inline void irq_restore(uint64_t f) { if (f & (1u << 9)) sti(); }

static inline uint64_t rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}
static inline void wrmsr(uint32_t msr, uint64_t v) {
    asm volatile("wrmsr" ::"c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}
static inline uint64_t read_cr0() { uint64_t v; asm volatile("mov %%cr0, %0" : "=r"(v)); return v; }
static inline uint64_t read_cr2() { uint64_t v; asm volatile("mov %%cr2, %0" : "=r"(v)); return v; }
static inline uint64_t read_cr3() { uint64_t v; asm volatile("mov %%cr3, %0" : "=r"(v)); return v; }
static inline uint64_t read_cr4() { uint64_t v; asm volatile("mov %%cr4, %0" : "=r"(v)); return v; }
static inline void write_cr0(uint64_t v) { asm volatile("mov %0, %%cr0" ::"r"(v) : "memory"); }
static inline void write_cr3(uint64_t v) { asm volatile("mov %0, %%cr3" ::"r"(v) : "memory"); }
static inline void write_cr4(uint64_t v) { asm volatile("mov %0, %%cr4" ::"r"(v) : "memory"); }
static inline void invlpg(uint64_t va) { asm volatile("invlpg (%0)" ::"r"(va) : "memory"); }
// Supervisor-mode protections (cpu_setup): SMEP forbids executing user pages in ring 0,
// SMAP forbids ring-0 data access to user pages unless RFLAGS.AC is set (stac/clac).
extern "C" bool g_smap_enabled;
extern bool g_smep_enabled;
extern bool g_rdrand;
extern bool g_pat_wc;      // PAT entry 1 is write-combining (framebuffer mappings)
static inline void user_access_begin() { if (g_smap_enabled) asm volatile("stac" ::: "memory", "cc"); }
static inline void user_access_end() { if (g_smap_enabled) asm volatile("clac" ::: "memory", "cc"); }
// Recovery point for deliberately faulting probes (tests): a page fault in ring 0 at
// fault_rip resumes at resume_rip (or, with resume_rip == 0, returns to the caller).
struct FaultFixup {
    uint64_t fault_rip, resume_rip;
    volatile int hits;
};
extern FaultFixup g_fixup;
// Copies to or from user memory that survive a page fault the fault handler cannot resolve
// (e.g. another thread unmapped the buffer after it was checked). The caller brackets them
// with user_access_begin/end. arch_copy_user returns the number of bytes not copied (0 = all);
// arch_load_user_u32 returns 0, or nonzero on a fault.
extern "C" uint64_t arch_copy_user(void* dst, const void* src, size_t n);
extern "C" uint64_t arch_load_user_u32(const volatile uint32_t* p, uint32_t* out);
// For the page-fault handler: if rip is one of the instructions above, the address to resume at.
uint64_t user_copy_fixup(uint64_t rip);

static inline uint64_t rdtsc() { uint32_t lo, hi; asm volatile("rdtsc" : "=a"(lo), "=d"(hi)); return ((uint64_t)hi << 32) | lo; }

static inline void cpuid(uint32_t leaf, uint32_t sub, uint32_t& a, uint32_t& b, uint32_t& c, uint32_t& d) {
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(leaf), "c"(sub));
}

[[noreturn]] static inline void halt_forever() { for (;;) { cli(); hlt(); } }

constexpr uint32_t MSR_EFER = 0xC0000080;
constexpr uint32_t MSR_STAR = 0xC0000081;
constexpr uint32_t MSR_LSTAR = 0xC0000082;
constexpr uint32_t MSR_FMASK = 0xC0000084;
constexpr uint32_t MSR_FS_BASE = 0xC0000100;
constexpr uint32_t MSR_GS_BASE = 0xC0000101;
constexpr uint32_t MSR_KERNEL_GS_BASE = 0xC0000102;
constexpr uint32_t MSR_APIC_BASE = 0x1B;
constexpr uint32_t MSR_PAT = 0x277;

} // namespace arch
