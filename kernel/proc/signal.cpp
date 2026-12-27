// POSIX signals: generation (kill, faults, ^C, SIGCHLD, SIGPIPE), per-thread masks,
// delivery on return to user mode, signal frames and sigreturn.
//
// Model: one pending set per process (standard signals 1-31 are not queued: the last
// siginfo wins; real-time signals 32-64 are queued, each with its own siginfo, up to
// MOS_SIGQUEUE_MAX per process, and the lowest number goes first), one blocked mask per
// thread. A signal is delivered to the first thread that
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
#include "arch/arch.h"
#include "arch/sigframe.h"
#include "core/log.h"
#include "core/time.h"
#include "mos_common.h"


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

static bool is_rt(int s) { return s >= MOS_SIGRTMIN; }

// Make sig pending with this information (queued for a real-time signal). Scheduler lock.
static bool record_locked(Process* p, int sig, const mos_siginfo& info) {
    if (is_rt(sig)) {
        if (p->rtq_n >= MOS_SIGQUEUE_MAX) return false;
        p->rtq[p->rtq_n] = info;
        p->rtq[p->rtq_n++].si_signo = sig;
    } else {
        p->siginfo[sig] = info;
    }
    p->sig_pending |= sigbit(sig);
    return true;
}

// Take a pending sig off the set: its information (the oldest queued one). Scheduler lock.
static mos_siginfo take_locked(Process* p, int sig) {
    if (!is_rt(sig)) {
        p->sig_pending &= ~sigbit(sig);
        return p->siginfo[sig];
    }
    mos_siginfo info{};
    info.si_signo = sig;
    info.si_code = MOS_SI_KERNEL;
    bool found = false, more = false;
    int w = 0;
    for (int i = 0; i < p->rtq_n; i++) {
        if (p->rtq[i].si_signo == sig && !found) {
            info = p->rtq[i];
            found = true;
            continue;
        }
        if (p->rtq[i].si_signo == sig) more = true;
        p->rtq[w++] = p->rtq[i];
    }
    p->rtq_n = w;
    if (!more) p->sig_pending &= ~sigbit(sig);
    return info;
}

// Discard every pending instance of sig. Scheduler lock.
static void drop_locked(Process* p, int sig) {
    p->sig_pending &= ~sigbit(sig);
    if (!is_rt(sig)) return;
    int w = 0;
    for (int i = 0; i < p->rtq_n; i++)
        if (p->rtq[i].si_signo != sig) p->rtq[w++] = p->rtq[i];
    p->rtq_n = w;
}

// Generate a signal for a process. Scheduler lock held.
bool post_signal_locked(Process* p, int sig, const mos_siginfo* info) {
    if (!p || p->zombie || sig <= 0 || sig >= MOS_NSIG) return true;
    if (sig == MOS_SIGKILL) {
        if (!p->killed) p->term_signal = MOS_SIGKILL;
        kill_locked(p, 128 + MOS_SIGKILL);
        return true;
    }
    if (sig == MOS_SIGCONT) {
        p->sig_pending &= ~STOP_SIGNALS;
        continue_locked(p);
    } else if (sigbit(sig) & STOP_SIGNALS) {
        p->sig_pending &= ~sigbit(MOS_SIGCONT);
    }
    if (is_ignored(p, sig)) return true; // discarded at generation
    mos_siginfo k{};
    k.si_signo = sig;
    k.si_code = MOS_SI_KERNEL;
    if (!record_locked(p, sig, info ? *info : k)) return false;
    // Interrupt one thread that can take it (blocked threads return EINTR; running ones see
    // it on their next return to user mode, at the latest on the next timer tick).
    // A thread in sigtimedwait for it is preferred, then one in sigsuspend, then one that is
    // asleep: a running thread could take the signal while a sleeper that waits for it is
    // never woken.
    sched::Thread* pick = nullptr;
    int best = 0;
    list_for_each(n, p->threads) {
        sched::Thread* t = container_of(n, sched::Thread, proc_link);
        bool waits = t->sig_wait_set & sigbit(sig);
        if (!waits && (t->sig_blocked & sigbit(sig))) continue;
        bool asleep = t->state == sched::State::Blocked || t->state == sched::State::Sleeping;
        int score = waits ? 4 : t->sig_suspended ? 3 : asleep ? 2 : 1;
        if (score > best) {
            best = score;
            pick = t;
        }
    }
    if (pick) sched::wake_thread_locked(pick, 2);
    return true;
}

void signal_group_locked(int pgid, int sig) {
    if (pgid <= 0) return;
    list_for_each(n, all_locked()) {
        Process* p = container_of(n, Process, all_link);
        if (p->pgid == pgid) post_signal_locked(p, sig, nullptr);
    }
}

// POSIX: CAP_KILL, or the sender's real/effective uid matches the target's real/saved uid.
// SIGCONT may go to any process of the sender's session (a shell resuming a setuid job).
static bool may_signal(const Process* me, const Process* p, int sig) {
    if (!me) return true;
    const Cred& s = me->cred;
    const Cred& t = p->cred;
    if (capable(&s, MOS_CAP_KILL) || s.uid == t.uid || s.uid == t.suid || s.euid == t.uid || s.euid == t.suid) return true;
    return sig == MOS_SIGCONT && me->sid == p->sid;
}

static int send_info(int pid, int sig, const mos_siginfo& info) {
    Process* me = current();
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
        if (sig && !post_signal_locked(p, sig, &info)) { // a full real-time queue
            if (pid > 0) r = -MOS_EAGAIN;
            continue;
        }
        r = 0; // at least one process was signalled
    }
    sched::unlock(f);
    return r;
}

int send_signal(int pid, int sig, int code) {
    if (sig < 0 || sig >= MOS_NSIG) return -MOS_EINVAL;
    Process* me = current();
    mos_siginfo info{};
    info.si_signo = sig;
    info.si_code = code;
    info.si_pid = me ? me->pid : 0;
    info.si_uid = me ? me->cred.uid : 0;
    return send_info(pid, sig, info);
}

int sys_sigqueue(int pid, int sig, uint64_t value) {
    if (sig < 0 || sig >= MOS_NSIG) return -MOS_EINVAL;
    if (pid <= 0) return -MOS_ESRCH;
    Process* me = current();
    mos_siginfo info{};
    info.si_signo = sig;
    info.si_code = MOS_SI_QUEUE;
    info.si_pid = me->pid;
    info.si_uid = me->cred.uid;
    info.si_value = value;
    return send_info(pid, sig, info);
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
    return p->killed || t->exit_requested || p->stopped || (p->trace_stopped && p->trace_thread != t) ||
           (__atomic_load_n(&p->sig_pending, __ATOMIC_RELAXED) & ~t->sig_blocked);
}

[[noreturn]] static void terminate_by(int sig) {
    Process* p = current();
    uint64_t f = sched::lock();
    if (!p->killed) p->term_signal = sig;
    sched::unlock(f);
    exit_process(128 + sig);
}

static bool on_altstack(const sched::Thread* t, uint64_t sp) {
    return t->altstack_size && sp - t->altstack_base <= t->altstack_size; // the top itself counts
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
    auto* uc = (mos_ucontext*)mm::kmalloc_aligned(sizeof(mos_ucontext), 16);
    if (!uc) return false;
    memset(uc, 0, sizeof *uc);
    uc->mask = t->sig_suspended ? t->sig_saved_mask : t->sig_blocked;
    t->sig_suspended = false;
    uc->info = info;
    uint64_t stack_top = 0;   // SA_ONSTACK: the alternate stack, unless the thread is already on it
    if ((act.flags & MOS_SA_ONSTACK) && t->altstack_size && !on_altstack(t, arch::frame_sp(fr)))
        stack_top = t->altstack_base + t->altstack_size;
    bool ok = arch::sigframe_push(fr, uc, act.handler, act.restorer, sig, stack_top);
    mm::kfree(uc);
    if (!ok) return false;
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
    if (!p || !arch::frame_from_user(fr)) return;
    for (int guard = 0; guard < MOS_NSIG; guard++) {
        uint64_t f = sched::lock();
        while ((p->stopped || (p->trace_stopped && p->trace_thread != t)) && !must_exit(t))
            sched::block_locked(&p->stop_wq);
        uint64_t ready = p->sig_pending & ~t->sig_blocked;
        if (!ready || must_exit(t)) {
            sched::unlock(f);
            break;
        }
        int sig = __builtin_ctzll(ready) + 1;
        mos_siginfo info = take_locked(p, sig);
        if (p->tracer) { // the tracer sees the signal first and decides what is delivered
            sched::unlock(f);
            int r = trace_stop(fr, sig, &info);
            if (!r || must_exit(t)) continue;
            if (r != sig) {
                memset(&info, 0, sizeof info);
                info.si_signo = r;
                info.si_code = MOS_SI_USER;
            }
            sig = r;
            f = sched::lock();
            if (t->sig_blocked & sigbit(sig)) { // blocked by this thread: pending until unblocked
                record_locked(p, sig, info);
                sched::unlock(f);
                continue;
            }
        }
        mos_sigaction act = p->sigact[sig];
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
    if (must_exit(sched::current())) sched::exit_current(-1);
    deliver_signals(fr);
    if (must_exit(sched::current())) sched::exit_current(-1); // SIGKILL while stopped
    arch::cli();
}

static int fault_signal(const arch::InterruptFrame* fr) {
    switch (arch::frame_fault_kind(fr)) {
    case arch::FaultKind::Fpe: return MOS_SIGFPE;
    case arch::FaultKind::Trap: return MOS_SIGTRAP;
    case arch::FaultKind::Ill: return MOS_SIGILL;
    case arch::FaultKind::Bus: return MOS_SIGBUS;
    default: return MOS_SIGSEGV;
    }
}

// CPU exception in user mode: deliver the synchronous signal or terminate.
static bool user_fault(arch::InterruptFrame* fr, uint64_t addr) {
    Process* p = current();
    if (!p) return false;
    int sig = fault_signal(fr);
    sched::Thread* t = sched::current();
    int watch = -1; // a hardware watchpoint to report to the tracer
    if (sig == MOS_SIGTRAP && t->watch_step) {
        // AArch64: the watched access was stepped with the watchpoints off; report it now
        t->watch_step = false;
        arch::frame_set_step(fr, false);
        sched::reload_debug();
        if (p->tracer && p->watch_on) watch = t->watch_slot;
        else if (!t->trace_step) return true;
    } else if (sig == MOS_SIGTRAP) {
        bool before;
        int slot = arch::debug_hit(fr, p->watch_on ? p->watch : nullptr, &before);
        if (slot >= 0) {
            if (!p->tracer || !p->watch_on) { // cleared meanwhile (detach): not for us
                sched::reload_debug();
                if (!t->trace_step || before) return true;
            } else if (before) {              // let the access happen first, then report it
                t->watch_step = true;
                t->watch_slot = (int8_t)slot;
                sched::reload_debug();
                arch::frame_set_step(fr, true);
                return true;
            } else {
                watch = slot;
            }
        }
    }
    arch::sti();
    {
        mos_siginfo info{};
        info.si_signo = sig;
        info.si_code = MOS_SI_KERNEL;
        info.si_addr = addr;
        if (watch >= 0) {
            info.si_code = MOS_TRAP_HWBKPT;
            info.si_addr = p->watch[watch].addr;
            info.si_errno = watch;
        }
        if ((p->tracer || t->trace_step) && trace_fault(fr, &sig, &info)) {
            arch::cli();
            return true;
        }
    }
    mos_sigaction act = p->sigact[sig];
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
    kern::kprintf("[proc] %s (pid %d): %s at pc %lx, addr %lx, error %lx -> signal %d\n", p->name, p->pid,
                  arch::frame_fault_name(fr), arch::frame_pc(fr), addr, arch::frame_fault_code(fr), sig);
    // Where it came from: the registers (the return address when a leaf function such as
    // memcpy faults) and the frame-pointer chain, so the caller can be found with addr2line.
    arch::dump_user_regs(fr);
    kern::kprintf("; callers:");
    uint64_t fp = arch::frame_fp(fr);
    for (int i = 0; i < 8 && fp && !(fp & 7); i++) {
        uint64_t frame[2];
        if (sys::copy_from_user(frame, (const void*)fp, sizeof frame) < 0) break;
        kern::kprintf(" %lx", frame[1]);
        if (frame[0] <= fp) break;
        fp = frame[0];
    }
    kern::kprintf("\n");
    if (arch::frame_is_page_fault(fr) && addr < mm::USER_TOP) {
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
        if (is_ignored(p, sig)) drop_locked(p, sig);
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

// sigtimedwait/sigwaitinfo/sigwait: take a signal of the set from the pending set without
// running its handler (the set is normally blocked). EINTR when another signal is delivered.
int sys_sigtimedwait(uint64_t uset, uint64_t uinfo, int64_t timeout_ms) {
    uint64_t set;
    if (sys::copy_from_user(&set, (const void*)uset, 8) < 0) return -MOS_EFAULT;
    set &= ~UNBLOCKABLE;
    sched::Thread* t = sched::current();
    Process* p = current();
    uint64_t deadline = timeout_ms > 0 ? sys::restart_deadline((uint64_t)timeout_ms) : 0;
    static sched::WaitQueue wq;
    int r;
    mos_siginfo info{};
    uint64_t f = sched::lock();
    t->sig_wait_set = set;
    for (;;) {
        if (uint64_t ready = p->sig_pending & set) {
            r = __builtin_ctzll(ready) + 1;
            info = take_locked(p, r);
            break;
        }
        if (interrupted()) {
            r = -MOS_EINTR;
            break;
        }
        uint64_t now = kern::uptime_ms();
        if (timeout_ms == 0 || (timeout_ms > 0 && now >= deadline)) {
            r = -MOS_EAGAIN;
            break;
        }
        uint64_t wait = timeout_ms > 0 && deadline - now < 1000 ? deadline - now : 1000;
        sched::block_locked(&wq, wait); // woken by signal generation
    }
    t->sig_wait_set = 0;
    sched::unlock(f);
    if (r > 0 && uinfo && sys::copy_to_user((void*)uinfo, &info, sizeof info) < 0) return -MOS_EFAULT;
    return r;
}

int sys_sigaltstack(arch::InterruptFrame* fr, uint64_t unew, uint64_t uold) {
    sched::Thread* t = sched::current();
    bool on = fr && on_altstack(t, arch::frame_sp(fr));
    mos_stack ns;
    if (unew) {
        if (sys::copy_from_user(&ns, (const void*)unew, sizeof ns) < 0) return -MOS_EFAULT;
        if (on) return -MOS_EPERM;   // cannot change the stack the handler is running on
        if (ns.flags & ~MOS_SS_DISABLE) return -MOS_EINVAL;
        if (!(ns.flags & MOS_SS_DISABLE)) {
            if (ns.size < MOS_MINSIGSTKSZ) return -MOS_ENOMEM;
            if (ns.sp >= arch::USER_HALF_END || ns.size > arch::USER_HALF_END - ns.sp) return -MOS_EINVAL;
        }
    }
    if (uold) {
        mos_stack os = {};
        os.sp = t->altstack_base;
        os.size = t->altstack_size;
        os.flags = !t->altstack_size ? MOS_SS_DISABLE : on ? MOS_SS_ONSTACK : 0;
        if (sys::copy_to_user((void*)uold, &os, sizeof os) != 0) return -MOS_EFAULT;
    }
    if (unew) {
        bool off = ns.flags & MOS_SS_DISABLE;
        t->altstack_base = off ? 0 : ns.sp;
        t->altstack_size = off ? 0 : ns.size;
    }
    return 0;
}

int64_t sys_sigreturn(arch::InterruptFrame* fr) {
    auto* uc = (mos_ucontext*)mm::kmalloc_aligned(sizeof(mos_ucontext), 16);
    if (!uc) terminate_by(MOS_SIGSEGV);
    int64_t ret;
    if (!arch::sigframe_pop(fr, uc, &ret)) {
        mm::kfree(uc);
        terminate_by(MOS_SIGSEGV);
    }
    sched::Thread* t = sched::current();
    uint64_t f = sched::lock();
    t->sig_blocked = uc->mask & ~UNBLOCKABLE;
    sched::unlock(f);
    mm::kfree(uc);
    return ret; // the dispatcher stores this in the return register: the interrupted context's value
}

} // namespace proc
