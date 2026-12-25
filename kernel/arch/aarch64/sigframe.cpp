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

} // namespace arch
