// ARMv7 signal frames: the handler is entered with r0 = signo, r1 = &info, r2 = &uc,
// lr = restorer and sp = &uc; SYS_SIGRETURN restores everything from the ucontext at sp.
#include "arch/arch.h"
#include "arch/sigframe.h"
#include "sched/sched.h"
#include "syscall/uaccess.h"
#include "mos_common.h"

namespace arch {

static void save_regs(const InterruptFrame* fr, uint32_t r[16], uint32_t* cpsr) {
    memcpy(r, fr->r, 13 * sizeof(uint32_t));
    r[13] = fr->sp;
    r[14] = fr->lr;
    r[15] = fr->pc;
    *cpsr = fr->cpsr;
}

static void load_regs(InterruptFrame* fr, const uint32_t r[16], uint32_t cpsr) {
    memcpy(fr->r, r, 13 * sizeof(uint32_t));
    fr->sp = r[13];
    fr->lr = r[14];
    fr->pc = r[15];
    fr->cpsr = cpsr;
    frame_sanitize_user(fr);
}

bool sigframe_push(InterruptFrame* fr, mos_ucontext* uc, uint64_t handler, uint64_t restorer, int sig,
                   uint64_t stack_top) {
    static_assert(sizeof(mos_ucontext) % 16 == 0, "ucontext keeps the stack aligned");
    static_assert(__builtin_offsetof(mos_ucontext, fpstate) % 16 == 0, "FP area alignment");
    save_regs(fr, uc->r, &uc->cpsr);
    fpu_save_state(uc->fpstate);
    uint64_t uc_addr = ((stack_top ? stack_top : fr->sp) - sizeof(mos_ucontext)) & ~15ull;
    if (sys::copy_to_user((void*)(uintptr_t)uc_addr, uc, sizeof *uc) != 0) return false;
    fr->pc = (uint32_t)handler & ~1u;
    // Thumb handler (odd address): enter in Thumb state with a clean IT state
    fr->cpsr = (fr->cpsr & ~(PSR_T | 0x0600FC00u)) | ((handler & 1) ? PSR_T : 0);
    fr->sp = (uint32_t)uc_addr;
    fr->r[0] = (uint32_t)sig;
    fr->r[1] = (uint32_t)(uc_addr + __builtin_offsetof(mos_ucontext, info));
    fr->r[2] = (uint32_t)uc_addr;
    fr->lr = (uint32_t)restorer;
    return true;
}

bool sigframe_pop(InterruptFrame* fr, mos_ucontext* uc, int64_t* ret) {
    if (sys::copy_from_user(uc, (const void*)(uintptr_t)fr->sp, sizeof *uc) < 0 || uc->r[15] >= USER_HALF_END ||
        uc->r[13] >= USER_HALF_END)
        return false;
    load_regs(fr, uc->r, uc->cpsr);
    fpu_sanitize(uc->fpstate);
    fpu_restore_state(uc->fpstate);
    *ret = (int32_t)uc->r[0];
    return true;
}

void frame_get_regs(const InterruptFrame* fr, mos_regs* r) {
    static_assert(sizeof(mos_regs) == 18 * 4, "r0 .. r15, cpsr, pad");
    save_regs(fr, r->r, &r->cpsr);
    r->pad0 = 0;
}

bool frame_set_regs(InterruptFrame* fr, const mos_regs* r) {
    if (r->r[15] >= USER_HALF_END || r->r[13] >= USER_HALF_END) return false;
    load_regs(fr, r->r, r->cpsr);
    return true;
}

// Hardware watchpoints through the cp14 debug registers (monitor debug mode).
// DBGWVRn holds a word or doubleword-aligned address and DBGWCRn the byte select (BAS, bits
// 12:5), the access kind (LSC, bits 4:3: 10 stores, 11 both), PL0 only (PAC 10, bits 2:1) and
// the enable (bit 0), as on AArch64; DBGDSCR.MDBGen (bit 15) turns them on. A watchpoint is a
// data abort taken before the access (DFSR status 0x22, a debug event). ARMv7 has no
// single-step, so the access is stepped with a breakpoint (DBGBVR0/DBGBCR0, an address match
// in user mode) on the next instruction while the watchpoints are off. A firmware that keeps
// the debug logic locked (phones) makes this silently do nothing.
#define WRITE_W(n, v, c) asm volatile("mcr p14, 0, %0, c0, c" #n ", 6\n mcr p14, 0, %1, c0, c" #n ", 7" ::"r"(v), "r"(c))

static uint32_t dbg_id() {
    uint32_t v;
    asm volatile("mrc p14, 0, %0, c0, c0, 0" : "=r"(v)); // DBGDIDR
    return v;
}

static void dbg_enable(bool on) {
    if (((dbg_id() >> 16) & 15) >= 5) // v7.1 debug: each CPU's OS lock is set at reset
        asm volatile("mcr p14, 0, %0, c1, c0, 4\n isb" ::"r"(0u)); // DBGOSLAR
    uint32_t dscr;
    asm volatile("mrc p14, 0, %0, c0, c2, 2" : "=r"(dscr)); // DBGDSCRext
    if (on) dscr |= 1u << 15;
    else dscr &= ~(1u << 15);
    asm volatile("mcr p14, 0, %0, c0, c2, 2\n isb" ::"r"(dscr));
}

void debug_load(const mos_watch* w) {
    int slots = (int)(dbg_id() >> 28) + 1;
    for (int i = 0; i < MOS_WATCH_SLOTS && i < slots; i++) {
        uint32_t v = 0, c = 0;
        if (w && w[i].type) {
            v = (uint32_t)w[i].addr & ~7u;
            uint32_t bas = ((1u << w[i].len) - 1) << (w[i].addr & 7);
            uint32_t lsc = w[i].type == MOS_WATCH_WRITE ? 2 : 3;
            c = bas << 5 | lsc << 3 | 2u << 1 | 1;
        }
        switch (i) {
        case 0: WRITE_W(0, v, c); break;
        case 1: WRITE_W(1, v, c); break;
        case 2: WRITE_W(2, v, c); break;
        default: WRITE_W(3, v, c); break;
        }
    }
    if (!w) debug_load_step(0);
    dbg_enable(w);
}

void debug_load_step(uintptr_t at) {
    uint32_t c = at ? 15u << 5 | 2u << 1 | 1 : 0; // all four bytes, PL0, enabled
    asm volatile("mcr p14, 0, %0, c0, c0, 4\n mcr p14, 0, %1, c0, c0, 5" ::"r"((uint32_t)at & ~3u), "r"(c));
    if (at) dbg_enable(true);
    else asm volatile("isb");
}

// The breakpoint goes on the next ARM instruction. An access that also loads the pc (ldm with
// the pc, ldr pc) is not followed: the watchpoints come back at the thread's next trap.
void frame_set_step(InterruptFrame* fr, bool on) {
    sched::Thread* t = sched::current();
    uintptr_t at = on ? (uintptr_t)fr->pc + ((fr->cpsr & 0x20) ? 2 : 4) : 0;
    t->step_at = at;
    sched::reload_debug();
}

bool frame_step_armed(const InterruptFrame*) { return sched::current()->step_at != 0; }

int debug_hit(const InterruptFrame* fr, const mos_watch* w, bool* before) {
    *before = true;
    if (fr->kind != FRAME_DABT || fsr_status(fr) != 0x22) return -1;
    if (!w) return 0;
    // DFAR is an address the access touched, possibly below the watched bytes (ldm, strd)
    int any = -1;
    for (int i = 0; i < MOS_WATCH_SLOTS; i++) {
        if (!w[i].type) continue;
        if (any < 0) any = i;
        if (w[i].addr + w[i].len > fr->far && w[i].addr < (uint64_t)fr->far + 64) return i;
    }
    return any < 0 ? 0 : any;
}

} // namespace arch
