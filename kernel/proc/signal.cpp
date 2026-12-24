// POSIX signals: generation (kill, faults, ^C, SIGCHLD, SIGPIPE), per-thread masks,
// delivery on return to user mode, signal frames and sigreturn.
//
// Model: one pending set per process (standard, non-queued signals; the last siginfo
// wins), one blocked mask per thread. A signal is delivered to the first thread that
// does not block it. Handlers run on the thread's stack with a mos_ucontext frame
// (include/mos/syscall.h). Blocking system calls return EINTR when a deliverable signal
// arrives; the system call dispatcher restarts them when no handler ran (the process was
// stopped and continued) or the handler was installed with SA_RESTART.
//
// Job control: the default action of a stop signal sets Process::stopped and interrupts
// every thread; each parks in deliver_signals until SIGCONT or SIGKILL. SIGCONT continues
// the process when it is generated, whatever its disposition.
#include "proc/process.h"
#include "syscall/uaccess.h"
#include "syscall/syscall.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/cpu.h"
#include "core/log.h"
#include "mos_common.h"

extern "C" void fx_save(void*);
extern "C" void fx_restore(const void*);

namespace proc {

static inline uint64_t sigbit(int s) { return 1ull << (s - 1); }
static constexpr uint64_t UNBLOCKABLE = (1ull << (MOS_SIGKILL - 1)) | (1ull << (MOS_SIGSTOP - 1));

static bool default_ignores(int s) {
    switch (s) {
    case MOS_SIGCHLD: case MOS_SIGCONT: case MOS_SIGURG: case MOS_SIGWINCH:
        return true;
    default:
        return false;
    }
}

static bool default_stops(int s) {
    return s == MOS_SIGSTOP || s == MOS_SIGTSTP || s == MOS_SIGTTIN || s == MOS_SIGTTOU;
}
static constexpr uint64_t STOP_SIGNALS = (1ull << (MOS_SIGSTOP - 1)) | (1ull << (MOS_SIGTSTP - 1)) |
                                         (1ull << (MOS_SIGTTIN - 1)) | (1ull << (MOS_SIGTTOU - 1));

// Tell the parent that p stopped or continued.
static void notify_parent_locked(Process* p, int wstatus) {
    Process* parent = p->ppid && !p->detached ? find_locked(p->ppid) : nullptr;
    if (!parent) return;
    sched::wake_all_locked(&parent->child_wq);
    if (parent->sigact[MOS_SIGCHLD].flags & MOS_SA_NOCLDSTOP) return;
    mos_siginfo info{};
    info.si_signo = MOS_SIGCHLD;
    info.si_code = MOS_SI_KERNEL;
    info.si_pid = p->pid;
    info.si_status = wstatus;
    post_signal_locked(parent, MOS_SIGCHLD, &info);
}

static void stop_locked(Process* p, int sig) {
    p->stopped = true;
    p->stop_signal = sig;
    p->report_stop = true;
    p->report_cont = false;
    list_for_each(n, p->threads) sched::wake_thread_locked(container_of(n, sched::Thread, proc_link), 2);
    notify_parent_locked(p, MOS_WSTATUS_STOP(sig));
}

static void continue_locked(Process* p) {
    if (!p->stopped) return;
    p->stopped = false;
    p->report_stop = false;
    p->report_cont = true;
    sched::wake_all_locked(&p->stop_wq);
    notify_parent_locked(p, MOS_WSTATUS_CONT);
}

static bool is_ignored(Process* p, int s) {
    uint64_t h = p->sigact[s].handler;
    return h == MOS_SIG_IGN || (h == MOS_SIG_DFL && default_ignores(s));
}

// Generate a signal for a process. Scheduler lock held.
void post_signal_locked(Process* p, int sig, const mos_siginfo* info) {
    if (!p || p->zombie || sig <= 0 || sig >= MOS_NSIG) return;
    if (sig == MOS_SIGKILL) {
        if (!p->killed) p->term_signal = MOS_SIGKILL;
        kill_locked(p, 128 + MOS_SIGKILL);
        return;
    }
    if (sig == MOS_SIGCONT) {
        p->sig_pending &= ~STOP_SIGNALS;
        continue_locked(p);
    } else if (sigbit(sig) & STOP_SIGNALS) {
        p->sig_pending &= ~sigbit(MOS_SIGCONT);
    }
    if (is_ignored(p, sig)) return; // discarded at generation
    p->sig_pending |= sigbit(sig);
    if (info) p->siginfo[sig] = *info;
    else {
        memset(&p->siginfo[sig], 0, sizeof(mos_siginfo));
        p->siginfo[sig].si_signo = sig;
        p->siginfo[sig].si_code = MOS_SI_KERNEL;
    }
    // Interrupt one thread that can take it (blocked threads return EINTR; running ones see
    // it on their next return to user mode, at the latest on the next timer tick).
    // A thread in sigsuspend is preferred, then one that is asleep: a running thread could
    // take the signal while a sleeper that waits for it is never woken.
    sched::Thread* pick = nullptr;
    int best = 0;
    list_for_each(n, p->threads) {
        sched::Thread* t = container_of(n, sched::Thread, proc_link);
        if (t->sig_blocked & sigbit(sig)) continue;
        bool asleep = t->state == sched::State::Blocked || t->state == sched::State::Sleeping;
        int score = t->sig_suspended ? 3 : asleep ? 2 : 1;
        if (score > best) {
            best = score;
            pick = t;
        }
    }
    if (pick) sched::wake_thread_locked(pick, 2);
}

void signal_group_locked(int pgid, int sig) {
    if (pgid <= 0) return;
    list_for_each(n, all_locked()) {
        Process* p = container_of(n, Process, all_link);
        if (p->pgid == pgid) post_signal_locked(p, sig, nullptr);
    }
}

// POSIX: root, or the sender's real/effective uid matches the target's real/saved uid.
// SIGCONT may go to any process of the sender's session (a shell resuming a setuid job).
static bool may_signal(const Process* me, const Process* p, int sig) {
    if (!me) return true;
    const Cred& s = me->cred;
    const Cred& t = p->cred;
    if (s.euid == 0 || s.uid == t.uid || s.uid == t.suid || s.euid == t.uid || s.euid == t.suid) return true;
    return sig == MOS_SIGCONT && me->sid == p->sid;
}

int send_signal(int pid, int sig, int code) {
    if (sig < 0 || sig >= MOS_NSIG) return -MOS_EINVAL;
    Process* me = current();
    mos_siginfo info{};
    info.si_signo = sig;
    info.si_code = code;
    info.si_pid = me ? me->pid : 0;
    int pgid = pid == 0 ? (me ? me->pgid : 0) : pid < -1 ? -pid : 0;
    int r = -MOS_ESRCH;
    uint64_t f = sched::lock();
    list_for_each(n, all_locked()) {
        Process* p = container_of(n, Process, all_link);
        if (p->zombie) continue;
        if (pid > 0 ? p->pid != pid : pid == -1 ? p->pid == 1 || p == me : p->pgid != pgid) continue;
        if (!may_signal(me, p, sig)) {
            if (r) r = -MOS_EPERM;
            continue;
        }
        if (sig) post_signal_locked(p, sig, &info);
        r = 0; // at least one process was signalled
    }
    sched::unlock(f);
    return r;
}

void signal_current(int sig) {
    Process* p = current();
    if (!p) return;
    uint64_t f = sched::lock();
    post_signal_locked(p, sig, nullptr);
    sched::unlock(f);
}

bool interrupted() {
    sched::Thread* t = sched::current();
    Process* p = t ? t->process : nullptr;
    if (!p) return false;
    return p->killed || p->stopped || (__atomic_load_n(&p->sig_pending, __ATOMIC_RELAXED) & ~t->sig_blocked);
}

[[noreturn]] static void terminate_by(int sig) {
    Process* p = current();
    uint64_t f = sched::lock();
    if (!p->killed) p->term_signal = sig;
    sched::unlock(f);
    exit_process(128 + sig);
}

// Push a signal frame and redirect the user frame to the handler. Interrupts enabled.
static bool setup_frame(arch::InterruptFrame* fr, int sig, const mos_sigaction& act, const mos_siginfo& info) {
    sched::Thread* t = sched::current();
    if (!(act.flags & MOS_SA_RESTORER) || !act.restorer) return false;
    if (t->restart_nr >= 0) { // the handler interrupted a system call
        if ((act.flags & MOS_SA_RESTART) && sys::restarts_after_handler(t->restart_nr)) sys::rewind_syscall(fr, t->restart_nr);
        t->restart_nr = -1;
    }
    t->restart_deadline = 0;
    static_assert(sizeof(mos_ucontext) % 16 == 0, "ucontext keeps the stack aligned");
    static_assert(__builtin_offsetof(mos_ucontext, fxstate) % 16 == 0, "FXSAVE area alignment");
    auto* uc = (mos_ucontext*)mm::kmalloc_aligned(sizeof(mos_ucontext), 16);
    if (!uc) return false;
    memset(uc, 0, sizeof *uc);
    memcpy(uc, fr, 15 * sizeof(uint64_t)); // r15 .. rax, same order as the interrupt frame
    uc->rip = fr->rip;
    uc->rflags = fr->rflags;
    uc->rsp = fr->rsp;
    uc->mask = t->sig_suspended ? t->sig_saved_mask : t->sig_blocked;
    t->sig_suspended = false;
    fx_save(uc->fxstate);
    uc->info = info;
    uint64_t sp = (fr->rsp - 128) & ~15ull;        // skip the red zone
    uint64_t uc_addr = (sp - sizeof(mos_ucontext)) & ~15ull;
    sp = uc_addr - 8;                              // return address slot
    bool ok = sys::copy_to_user((void*)uc_addr, uc, sizeof *uc) == 0 &&
              sys::copy_to_user((void*)sp, &act.restorer, 8) == 0;
    mm::kfree(uc);
    if (!ok) return false;
    fr->rip = act.handler;
    fr->rsp = sp;
    fr->rdi = (uint64_t)sig;
    fr->rsi = uc_addr + __builtin_offsetof(mos_ucontext, info);
    fr->rdx = uc_addr;
    fr->rax = 0;
    fr->rflags &= ~0x500ull;                       // DF, TF
    sched::fpu_reset();
    uint64_t f = sched::lock();
    t->sig_blocked |= act.mask;
    if (!(act.flags & MOS_SA_NODEFER)) t->sig_blocked |= sigbit(sig);
    t->sig_blocked &= ~UNBLOCKABLE;
    if (act.flags & MOS_SA_RESETHAND) current()->sigact[sig].handler = MOS_SIG_DFL;
    sched::unlock(f);
    return true;
}

void deliver_signals(arch::InterruptFrame* fr) {
    sched::Thread* t = sched::current();
    Process* p = t ? t->process : nullptr;
    if (!p || !(fr->cs & 3)) return;
    for (int guard = 0; guard < MOS_NSIG; guard++) {
        uint64_t f = sched::lock();
        while (p->stopped && !p->killed) sched::block_locked(&p->stop_wq);
        uint64_t ready = p->sig_pending & ~t->sig_blocked;
        if (!ready || p->killed) {
            sched::unlock(f);
            break;
        }
        int sig = __builtin_ctzll(ready) + 1;
        p->sig_pending &= ~sigbit(sig);
        mos_sigaction act = p->sigact[sig];
        mos_siginfo info = p->siginfo[sig];
        if (act.handler == MOS_SIG_DFL && default_stops(sig)) {
            // an orphaned group has no shell to continue it: only SIGSTOP stops it
            if (sig == MOS_SIGSTOP || !group_orphaned_locked(p->pgid)) stop_locked(p, sig);
            sched::unlock(f);
            continue;                  // parks at the top of the loop
        }
        sched::unlock(f);
        if (act.handler == MOS_SIG_IGN) continue;
        if (act.handler == MOS_SIG_DFL) {
            if (default_ignores(sig)) continue;
            terminate_by(sig);
        }
        if (!setup_frame(fr, sig, act, info)) {
            LOG("signal", "%s (pid %d): cannot deliver signal %d (bad stack or no restorer)", p->name, p->pid, sig);
            terminate_by(MOS_SIGSEGV);
        }
        break; // one handler per return; others follow when it returns
    }
    if (t->sig_suspended) { // sigsuspend ended without running a handler
        t->sig_blocked = t->sig_saved_mask;
        t->sig_suspended = false;
    }
}

// Interrupt/exception return path (interrupts disabled on entry and exit).
static void user_return_hook(arch::InterruptFrame* fr) {
    if (!interrupted()) return;
    arch::sti();
    if (current()->killed) sched::exit_current(-1);
    deliver_signals(fr);
    if (current()->killed) sched::exit_current(-1); // SIGKILL while stopped
    arch::cli();
}

static int fault_signal(uint64_t vector) {
    switch (vector) {
    case 0: case 16: case 19: return MOS_SIGFPE;
    case 1: case 3: return MOS_SIGTRAP;
    case 6: return MOS_SIGILL;
    case 17: return MOS_SIGBUS;
    default: return MOS_SIGSEGV;
    }
}

// CPU exception in user mode: deliver the synchronous signal or terminate.
static bool user_fault(arch::InterruptFrame* fr) {
    Process* p = current();
    if (!p) return false;
    int sig = fault_signal(fr->vector);
    uint64_t addr = fr->vector == 14 ? arch::read_cr2() : fr->rip;
    arch::sti();
    mos_sigaction act = p->sigact[sig];
    sched::Thread* t = sched::current();
    bool catchable = act.handler != MOS_SIG_DFL && act.handler != MOS_SIG_IGN && !(t->sig_blocked & sigbit(sig));
    if (catchable) {
        mos_siginfo info{};
        info.si_signo = sig;
        info.si_code = MOS_SI_KERNEL;
        info.si_addr = addr;
        if (setup_frame(fr, sig, act, info)) {
            arch::cli();
            return true;
        }
    }
    // ignored, blocked or default: a synchronous fault cannot be skipped -> terminate
    kern::kprintf("[proc] %s (pid %d): %s at rip %lx, addr %lx, error %lx -> signal %d\n", p->name, p->pid,
                  fr->vector == 14 ? "page fault" : fr->vector == 13 ? "general protection fault" : "exception",
                  fr->rip, addr, fr->error, sig);
    // Where it came from: the word at rsp (the return address when a leaf function such as
    // memcpy faults) and the frame-pointer chain, so the caller can be found with addr2line.
    kern::kprintf("[proc]   rsp %lx rbp %lx rdi %lx rsi %lx rcx %lx; callers:", fr->rsp, fr->rbp, fr->rdi,
                  fr->rsi, fr->rcx);
    uint64_t w = 0;
    if (sys::copy_from_user(&w, (const void*)fr->rsp, sizeof w) == 0) kern::kprintf(" [rsp] %lx", w);
    uint64_t fp = fr->rbp;
    for (int i = 0; i < 8 && fp && !(fp & 7); i++) {
        uint64_t frame[2];
        if (sys::copy_from_user(frame, (const void*)fp, sizeof frame) < 0) break;
        kern::kprintf(" %lx", frame[1]);
        if (frame[0] <= fp) break;
        fp = frame[0];
    }
    kern::kprintf("\n");
    if (fr->vector == 14 && addr < mm::USER_TOP) {
        uint64_t e[4];
        int n = mm::walk_entries(p->as, addr, e);
        kern::kprintf("[proc]   page walk:");
        for (int i = 0; i < n; i++) kern::kprintf(" %lx", e[i]);
        kern::kprintf("\n");
    }
    terminate_by(sig);
}

void signals_init() {
    arch::user_fault_hook = user_fault;
    arch::user_return_hook = user_return_hook;
}

// ---- system calls

int sys_sigaction(int sig, uint64_t uact, uint64_t uold) {
    if (sig <= 0 || sig >= MOS_NSIG) return -MOS_EINVAL;
    Process* p = current();
    mos_sigaction act;
    if (uact) {
        if (sig == MOS_SIGKILL || sig == MOS_SIGSTOP) return -MOS_EINVAL;
        if (sys::copy_from_user(&act, (const void*)uact, sizeof act) < 0) return -MOS_EFAULT;
        if (act.handler > MOS_SIG_IGN && act.handler >= mm::USER_TOP) return -MOS_EFAULT;
    }
    uint64_t f = sched::lock();
    mos_sigaction old = p->sigact[sig];
    if (uact) {
        act.mask &= ~UNBLOCKABLE;
        p->sigact[sig] = act;
        if (is_ignored(p, sig)) p->sig_pending &= ~sigbit(sig);
    }
    sched::unlock(f);
    if (uold && sys::copy_to_user((void*)uold, &old, sizeof old) < 0) return -MOS_EFAULT;
    return 0;
}

int sys_sigprocmask(int how, uint64_t uset, uint64_t uold) {
    sched::Thread* t = sched::current();
    uint64_t set = 0;
    if (uset && sys::copy_from_user(&set, (const void*)uset, 8) < 0) return -MOS_EFAULT;
    uint64_t f = sched::lock();
    uint64_t old = t->sig_blocked;
    int r = 0;
    if (uset) {
        if (how == MOS_SIG_BLOCK) t->sig_blocked |= set;
        else if (how == MOS_SIG_UNBLOCK) t->sig_blocked &= ~set;
        else if (how == MOS_SIG_SETMASK) t->sig_blocked = set;
        else r = -MOS_EINVAL;
        t->sig_blocked &= ~UNBLOCKABLE;
    }
    sched::unlock(f);
    if (r) return r;
    if (uold && sys::copy_to_user((void*)uold, &old, 8) < 0) return -MOS_EFAULT;
    return 0;
}

int sys_sigpending(uint64_t uset) {
    sched::Thread* t = sched::current();
    uint64_t v = current()->sig_pending & t->sig_blocked;
    return sys::copy_to_user((void*)uset, &v, 8) < 0 ? -MOS_EFAULT : 0;
}

int sys_sigsuspend(uint64_t mask) {
    sched::Thread* t = sched::current();
    uint64_t f = sched::lock();
    t->sig_saved_mask = t->sig_blocked;
    t->sig_suspended = true;
    t->sig_blocked = mask & ~UNBLOCKABLE;
    // checked and blocked under the lock: a signal posted in between cannot be missed
    static sched::WaitQueue wq;
    while (!interrupted()) sched::block_locked(&wq, 1000); // woken by signal generation
    sched::unlock(f);
    return -MOS_EINTR;                             // mask restored by deliver_signals
}

// MXCSR bits FXRSTOR accepts on this CPU (FXSAVE offset 28; 0 there means 0xFFBF)
static uint32_t cpu_mxcsr_mask() {
    static uint32_t mask;
    if (!mask) {
        alignas(16) uint8_t probe[512];
        memset(probe, 0, sizeof probe);
        fx_save(probe);
        uint32_t m = *(uint32_t*)(probe + 28);
        mask = m ? m : 0xFFBF;
    }
    return mask;
}

int64_t sys_sigreturn(arch::InterruptFrame* fr) {
    auto* uc = (mos_ucontext*)mm::kmalloc_aligned(sizeof(mos_ucontext), 16);
    if (!uc) terminate_by(MOS_SIGSEGV);
    if (sys::copy_from_user(uc, (const void*)fr->rsp, sizeof *uc) < 0 || uc->rip >= 0x800000000000ull ||
        uc->rsp >= 0x800000000000ull) {
        mm::kfree(uc);
        terminate_by(MOS_SIGSEGV);
    }
    memcpy(fr, uc, 15 * sizeof(uint64_t));
    fr->rip = uc->rip;
    fr->rsp = uc->rsp;
    fr->rflags = (uc->rflags & 0x40DD5) | 0x202;
    fr->cs = arch::USER_CS;
    fr->ss = arch::USER_DS;
    // FXSAVE image: only MXCSR can make FXRSTOR fault; clear the bits this CPU reserves.
    // The mask comes from the CPU, never from the user-supplied image.
    uint32_t* mxcsr = (uint32_t*)(uc->fxstate + 24);
    *mxcsr &= cpu_mxcsr_mask();
    fx_restore(uc->fxstate);
    sched::Thread* t = sched::current();
    uint64_t f = sched::lock();
    t->sig_blocked = uc->mask & ~UNBLOCKABLE;
    sched::unlock(f);
    int64_t rax = (int64_t)uc->rax;
    mm::kfree(uc);
    return rax; // the dispatcher stores this in rax: the interrupted context's value
}

} // namespace proc
