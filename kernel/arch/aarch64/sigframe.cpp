// AArch64 signal frames: the handler is entered with x0 = signo, x1 = &info, x2 = &uc,
// x30 = restorer and sp = &uc; SYS_SIGRETURN restores everything from the ucontext at sp.
#include "arch/arch.h"
#include "arch/sigframe.h"
#include "syscall/uaccess.h"
#include "mos_common.h"

namespace arch {

bool sigframe_push(InterruptFrame* fr, mos_ucontext* uc, uint64_t handler, uint64_t restorer, int sig,
                   uint64_t stack_top) {
    static_assert(sizeof(mos_ucontext) % 16 == 0, "ucontext keeps the stack aligned");
    static_assert(__builtin_offsetof(mos_ucontext, fpstate) % 16 == 0, "FP area alignment");
    memcpy(uc->x, fr->x, sizeof uc->x);
    uc->sp = fr->sp;
    uc->pc = fr->elr;
    uc->pstate = fr->spsr;
    fpu_save_state(uc->fpstate);
    uint64_t uc_addr = ((stack_top ? stack_top : fr->sp) - sizeof(mos_ucontext)) & ~15ull;
    if (sys::copy_to_user((void*)uc_addr, uc, sizeof *uc) != 0) return false;
    fr->elr = handler;
    fr->sp = uc_addr;
    fr->x[0] = (uint64_t)sig;
    fr->x[1] = uc_addr + __builtin_offsetof(mos_ucontext, info);
    fr->x[2] = uc_addr;
    fr->x[30] = restorer;
    return true;
}

bool sigframe_pop(InterruptFrame* fr, mos_ucontext* uc, int64_t* ret) {
    if (sys::copy_from_user(uc, (const void*)fr->sp, sizeof *uc) < 0 || uc->pc >= USER_HALF_END ||
        uc->sp >= USER_HALF_END)
        return false;
    memcpy(fr->x, uc->x, sizeof fr->x);
    fr->sp = uc->sp;
    fr->elr = uc->pc;
    fr->spsr = uc->pstate;
    frame_sanitize_user(fr);
    fpu_sanitize(uc->fpstate);
    fpu_restore_state(uc->fpstate);
    *ret = (int64_t)uc->x[0];
    return true;
}

constexpr uint64_t SPSR_SS = 1ull << 21; // software step (MDSCR_EL1.SS is set on return, vectors.S)

void frame_get_regs(const InterruptFrame* fr, mos_regs* r) {
    static_assert(sizeof(mos_regs) == 34 * 8, "x0 .. x30, sp, pc, pstate");
    memcpy(r->x, fr->x, sizeof r->x);
    r->sp = fr->sp;
    r->pc = fr->elr;
    r->pstate = fr->spsr & ~SPSR_SS;
}

bool frame_set_regs(InterruptFrame* fr, const mos_regs* r) {
    if (r->pc >= USER_HALF_END || r->sp >= USER_HALF_END) return false;
    uint64_t step = fr->spsr & SPSR_SS;
    memcpy(fr->x, r->x, sizeof fr->x);
    fr->sp = r->sp;
    fr->elr = r->pc;
    fr->spsr = r->pstate;
    frame_sanitize_user(fr);
    fr->spsr |= step;
    return true;
}

void frame_set_step(InterruptFrame* fr, bool on) {
    if (on) fr->spsr |= SPSR_SS;
    else fr->spsr &= ~SPSR_SS;
}

bool frame_step_armed(const InterruptFrame* fr) { return fr->spsr & SPSR_SS; }

// DBGWVR<n>_EL1 holds a doubleword-aligned address, DBGWCR<n>_EL1 the byte select within it
// (BAS, bits 12:5), the access kind (LSC, bits 4:3: 10 stores, 11 both), EL0 only (PAC 10,
// bits 2:1) and the enable (bit 0); MDSCR_EL1.MDE (bit 15) turns watchpoints on. A watchpoint
// is a fault taken before the access: the instruction is stepped with them off (ptrace.cpp).
#define WRITE_W(n, v, c) asm volatile("msr dbgwvr" #n "_el1, %0\n msr dbgwcr" #n "_el1, %1" ::"r"(v), "r"(c))
void debug_load(const mos_watch* w) {
    uint64_t mdscr;
    asm volatile("mrs %0, mdscr_el1" : "=r"(mdscr));
    for (int i = 0; i < MOS_WATCH_SLOTS; i++) {
        uint64_t v = 0, c = 0;
        if (w && w[i].type) {
            v = w[i].addr & ~7ull;
            uint64_t bas = ((1ull << w[i].len) - 1) << (w[i].addr & 7);
            uint64_t lsc = w[i].type == MOS_WATCH_WRITE ? 2 : 3;
            c = bas << 5 | lsc << 3 | 2u << 1 | 1;
        }
        switch (i) {
        case 0: WRITE_W(0, v, c); break;
        case 1: WRITE_W(1, v, c); break;
        case 2: WRITE_W(2, v, c); break;
        default: WRITE_W(3, v, c); break;
        }
    }
    if (w) mdscr |= 1ull << 15;
    else mdscr &= ~(1ull << 15);
    asm volatile("msr mdscr_el1, %0\n isb" ::"r"(mdscr));
}

int debug_hit(const InterruptFrame* fr, const mos_watch* w, bool* before) {
    *before = true;
    if (((fr->esr >> 26) & 0x3F) != 0x34) return -1;
    if (!w) return 0;
    // FAR is an address the access touched, possibly below the watched bytes (a wide store)
    int any = -1;
    for (int i = 0; i < MOS_WATCH_SLOTS; i++) {
        if (!w[i].type) continue;
        if (any < 0) any = i;
        if (w[i].addr + w[i].len > fr->far && w[i].addr < fr->far + 64) return i;
    }
    return any < 0 ? 0 : any;
}

} // namespace arch
