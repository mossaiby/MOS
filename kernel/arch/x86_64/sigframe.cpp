// x86-64 signal frames: what a handler is entered with and what SYS_SIGRETURN restores.
#include "arch/arch.h"
#include "arch/sigframe.h"
#include "syscall/uaccess.h"
#include "mos_common.h"

namespace arch {

bool sigframe_push(InterruptFrame* fr, mos_ucontext* uc, uint64_t handler, uint64_t restorer, int sig,
                   uint64_t stack_top) {
    static_assert(sizeof(mos_ucontext) % 16 == 0, "ucontext keeps the stack aligned");
    static_assert(__builtin_offsetof(mos_ucontext, fxstate) % 16 == 0, "FXSAVE area alignment");
    memcpy(uc, fr, 15 * sizeof(uint64_t)); // r15 .. rax, same order as the interrupt frame
    uc->rip = fr->rip;
    uc->rflags = fr->rflags;
    uc->rsp = fr->rsp;
    fx_save(uc->fxstate);
    uint64_t sp = stack_top ? stack_top & ~15ull : (fr->rsp - 128) & ~15ull; // skip the red zone
    uint64_t uc_addr = (sp - sizeof(mos_ucontext)) & ~15ull;
    sp = uc_addr - 8;                              // return address slot
    if (sys::copy_to_user((void*)uc_addr, uc, sizeof *uc) != 0 || sys::copy_to_user((void*)sp, &restorer, 8) != 0)
        return false;
    fr->rip = handler;
    fr->rsp = sp;
    fr->rdi = (uint64_t)sig;
    fr->rsi = uc_addr + __builtin_offsetof(mos_ucontext, info);
    fr->rdx = uc_addr;
    fr->rax = 0;
    fr->rflags &= ~0x500ull;                       // DF, TF
    return true;
}

bool sigframe_pop(InterruptFrame* fr, mos_ucontext* uc, int64_t* ret) {
    // the restorer runs with rsp at the ucontext
    if (sys::copy_from_user(uc, (const void*)fr->rsp, sizeof *uc) < 0 || uc->rip >= USER_HALF_END ||
        uc->rsp >= USER_HALF_END)
        return false;
    memcpy(fr, uc, 15 * sizeof(uint64_t));
    fr->rip = uc->rip;
    fr->rsp = uc->rsp;
    fr->rflags = uc->rflags;
    frame_sanitize_user(fr);
    fpu_sanitize(uc->fxstate);
    fx_restore(uc->fxstate);
    *ret = (int64_t)uc->rax;
    return true;
}

void frame_get_regs(const InterruptFrame* fr, mos_regs* r) {
    static_assert(sizeof(mos_regs) == 18 * 8, "r15 .. rax, rip, rflags, rsp");
    memcpy(r, fr, 15 * sizeof(uint64_t)); // r15 .. rax, same order as the interrupt frame
    r->rip = fr->rip;
    r->rflags = fr->rflags & ~0x100ull;   // the debugger's trap flag is not the program's
    r->rsp = fr->rsp;
}

bool frame_set_regs(InterruptFrame* fr, const mos_regs* r) {
    if (r->rip >= USER_HALF_END || r->rsp >= USER_HALF_END) return false; // iretq would fault
    bool step = fr->rflags & 0x100;
    memcpy(fr, r, 15 * sizeof(uint64_t));
    fr->rip = r->rip;
    fr->rsp = r->rsp;
    fr->rflags = r->rflags & ~0x100ull;
    frame_sanitize_user(fr);
    if (step) fr->rflags |= 0x100;
    return true;
}

void frame_set_step(InterruptFrame* fr, bool on) {
    if (on) fr->rflags |= 0x100;  // TF: #DB after the next instruction
    else fr->rflags &= ~0x100ull;
}

bool frame_step_armed(const InterruptFrame* fr) { return fr->rflags & 0x100; }

} // namespace arch
