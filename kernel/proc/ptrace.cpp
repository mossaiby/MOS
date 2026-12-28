// Process tracing (ptrace) for debuggers.
//
// A traced process stops (a "trace stop") instead of acting on a signal, on a breakpoint or
// single-step trap, and right after a successful execve. One thread takes the stop; the other
// threads of the process park as in a job-control stop. The tracer collects the stop with
// waitpid (it need not be the parent, and needs no WUNTRACED), reads and writes the stopped
// thread's registers and the process's memory, and resumes it with a signal to deliver (0:
// none), optionally for one instruction only.
//
// Single step: the arch layer arms the CPU's trap (x86 TF, AArch64 SPSR.SS with
// MDSCR_EL1.SS) on the stopped thread's user frame. A system call instruction does not
// trap reliably, so the system call dispatcher reports a finished step itself.
//
// Hardware watchpoints (MOS_PTRACE_SETWATCH) belong to the process: the scheduler loads them
// into the debug registers whenever one of its threads runs. x86 reports the access after it
// happened; on AArch64 the watchpoint faults before it, so the kernel steps the instruction with
// the watchpoints off and reports when the step is done (proc/signal.cpp), the same on both.
//
// Memory writes go through the tracee's page tables to the physical frames, so breakpoints
// can be written into read-only code; a frame shared with another process (after fork) is
// first copied. PTE_SHARED pages (shared memory, the framebuffer) are refused.
#include "proc/process.h"
#include "syscall/uaccess.h"
#include "arch/arch.h"
#include "arch/sigframe.h"
#include "mm/mm.h"
#include "mos_common.h"

namespace proc {

// Tell the tracer that p entered a trace stop.
static void notify_tracer_locked(Process* p, int sig) {
    Process* tr = find_locked(p->tracer);
    if (!tr || tr->zombie) return;
    sched::wake_all_locked(&tr->child_wq);
    if (tr->sigact[MOS_SIGCHLD].flags & MOS_SA_NOCLDSTOP) return;
    mos_siginfo info{};
    info.si_signo = MOS_SIGCHLD;
    info.si_code = MOS_SI_KERNEL;
    info.si_pid = p->pid;
    info.si_status = MOS_WSTATUS_STOP(sig);
    post_signal_locked(tr, MOS_SIGCHLD, &info);
}

int trace_stop(arch::InterruptFrame* fr, int sig, const mos_siginfo* info) {
    sched::Thread* t = sched::current();
    Process* p = t->process;
    uint64_t f = sched::lock();
    while (p->trace_stopped && !must_exit(t)) sched::block_locked(&p->stop_wq); // one stop at a time
    if (!p->tracer || must_exit(t)) {
        sched::unlock(f);
        return sig;
    }
    p->trace_stopped = true;
    p->trace_resumed = false;
    p->trace_sig = sig;
    if (info) p->trace_info = *info;
    else {
        memset(&p->trace_info, 0, sizeof p->trace_info);
        p->trace_info.si_signo = sig;
        p->trace_info.si_code = MOS_SI_KERNEL;
    }
    p->trace_thread = t;
    p->trace_frame = fr;
    p->report_trace = true;
    arch::frame_set_step(fr, false);
    list_for_each(n, p->threads) { // the others park in deliver_signals
        sched::Thread* o = container_of(n, sched::Thread, proc_link);
        if (o != t) sched::wake_thread_locked(o, 2);
    }
    notify_tracer_locked(p, sig);
    while (!p->trace_resumed && !must_exit(t)) sched::block_locked(&p->stop_wq);
    int r = p->trace_resumed ? p->trace_resume_sig : sig;
    if (!p->tracer) t->trace_step = false; // detached
    bool step = t->trace_step;
    p->trace_stopped = false;
    p->trace_resumed = false;
    p->report_trace = false;
    p->trace_thread = nullptr;
    p->trace_frame = nullptr;
    sched::wake_all_locked(&p->stop_wq);
    sched::unlock(f);
    if (step) arch::frame_set_step(fr, true);
    return r;
}

// A signal the tracer asked to deliver on resume (not the one that stopped the process).
static void inject_signal(Process* p, int sig) {
    if (!sig) return;
    uint64_t f = sched::lock();
    post_signal_locked(p, sig, nullptr);
    sched::unlock(f);
}

void trace_syscall_exit(arch::InterruptFrame* fr) {
    sched::Thread* t = sched::current();
    Process* p = t->process;
    t->trace_step = false;
    t->trace_exec = false;
    arch::frame_set_step(fr, false);
    if (!p->tracer) return;
    int r = trace_stop(fr, MOS_SIGTRAP, nullptr);
    if (!must_exit(t)) inject_signal(p, r == MOS_SIGTRAP ? 0 : r);
}

bool trace_fault(arch::InterruptFrame* fr, int* sig, const mos_siginfo* info) {
    sched::Thread* t = sched::current();
    Process* p = t->process;
    if (*sig == MOS_SIGTRAP && t->trace_step) { // the single step finished
        t->trace_step = false;
        arch::frame_set_step(fr, false);
        if (!p->tracer) return true;     // the tracer went away meanwhile
    }
    if (!p->tracer) return false;
    int r = trace_stop(fr, *sig, info);
    if (must_exit(t) || r == 0) return true;
    if (r != *sig) {                     // the tracer replaced the fault by another signal
        inject_signal(p, r);
        return true;
    }
    return false;                        // deliver the fault signal as usual
}

// Stop tracing c; a stopped tracee resumes with signal sig.
static void detach_locked(Process* c, int sig) {
    c->tracer = 0;
    memset(c->watch, 0, sizeof c->watch); // its threads load the empty set at their next switch
    c->watch_on = false;
    c->report_trace = false;
    c->report_trace_exit = false;
    list_for_each(n, c->threads) container_of(n, sched::Thread, proc_link)->trace_step = false;
    if (c->trace_stopped && !c->trace_resumed) {
        c->trace_resumed = true;
        c->trace_resume_sig = sig;
    }
    sched::wake_all_locked(&c->stop_wq);
}

void trace_exit_locked(Process* p) {
    list_for_each(n, all_locked()) { // our tracees run on untraced
        Process* c = container_of(n, Process, all_link);
        if (c->tracer != p->pid) continue;
        int s = c->trace_sig;
        detach_locked(c, s == MOS_SIGTRAP || s == MOS_SIGSTOP ? 0 : s);
    }
    if (p->tracer) {
        Process* tr = find_locked(p->tracer);
        if (tr && tr->pid != p->ppid) { // the parent hears of the exit anyway
            p->report_trace_exit = true;
            sched::wake_all_locked(&tr->child_wq);
        }
    }
}

bool traced_by_unprivileged(Process* p) {
    uint64_t f = sched::lock();
    Process* tr = p->tracer ? find_locked(p->tracer) : nullptr;
    bool r = tr && !capable(&tr->cred, MOS_CAP_SYS_PTRACE);
    sched::unlock(f);
    return r;
}

void trace_wait_access(Process* p) {
    uint64_t f = sched::lock();
    while (p->trace_access) sched::block_locked(&p->stop_wq, 10);
    sched::unlock(f);
}

// ---- system call

// The tracee of the caller with that pid, in a trace stop (scheduler lock held).
static Process* stopped_tracee_locked(Process* me, int pid) {
    Process* p = find_locked(pid);
    if (!p || p->zombie || p->tracer != me->pid || !p->trace_stopped || p->trace_resumed) return nullptr;
    return p;
}

// Copy to or from the tracee's memory, page by page through its page tables.
// An mmap page the tracee has not touched yet is filled first.
static int access_memory(Process* t, mm::AddressSpace* as, uint64_t addr, void* buf, size_t len, bool write) {
    uint8_t* b = (uint8_t*)buf;
    while (len) {
        if (addr >= arch::USER_HALF_END) return -MOS_EIO;
        size_t n = mm::PAGE_SIZE - (addr & (mm::PAGE_SIZE - 1));
        if (n > len) n = len;
        uint64_t fl = 0;
        uint64_t pa = mm::translate(as, addr, &fl);
        if (!pa && vma_fault(t, addr, false) > 0) pa = mm::translate(as, addr, &fl);
        if (!pa || !(fl & mm::PTE_USER) || (fl & mm::PTE_SHARED) || (write && (fl & mm::PTE_PCACHE))) return -MOS_EIO;
        if (write) {
            uint64_t old = 0;
            if (!mm::unshare_page(as, addr, &old)) return -MOS_EIO;
            if (old) {
                arch::tlb_shootdown(); // nothing may still read the old frame through this space
                mm::free_page(old);
                pa = mm::translate(as, addr, &fl);
            }
            uint8_t* k = mm::phys_to_virt<uint8_t>(pa);
            memcpy(k, b, n);
            arch::sync_icache((uint64_t)k, n); // breakpoints go into code
        } else {
            memcpy(b, mm::phys_to_virt<uint8_t>(pa), n);
        }
        addr += n;
        b += n;
        len -= n;
    }
    return 0;
}

static bool may_attach(const Process* me, const Process* p) {
    const Cred& s = me->cred;
    const Cred& t = p->cred;
    if (capable(&s, MOS_CAP_SYS_PTRACE)) return true;
    if (t.cap_perm & ~s.cap_perm) return false; // the target holds capabilities the tracer lacks
    return t.uid == s.euid && t.euid == s.euid && t.suid == s.euid && t.gid == s.egid && t.egid == s.egid &&
           t.sgid == s.egid;
}

int64_t sys_ptrace(int64_t req, int pid, uint64_t addr, uint64_t data) {
    Process* me = current();
    if (req == MOS_PTRACE_TRACEME) {
        uint64_t f = sched::lock();
        Process* parent = me->ppid && !me->detached ? find_locked(me->ppid) : nullptr;
        int r = me->tracer ? -MOS_EPERM : !parent ? -MOS_EPERM : 0;
        if (!r) me->tracer = me->ppid;
        sched::unlock(f);
        return r;
    }
    if (req == MOS_PTRACE_ATTACH) {
        uint64_t f = sched::lock();
        Process* p = find_locked(pid);
        int r = 0;
        if (!p || p->zombie || p->killed) r = -MOS_ESRCH;
        else if (p == me || p->pid == 1 || p->tracer || !may_attach(me, p)) r = -MOS_EPERM;
        else {
            p->tracer = me->pid;
            mos_siginfo info{};
            info.si_signo = MOS_SIGSTOP;
            info.si_code = MOS_SI_USER;
            info.si_pid = me->pid;
            post_signal_locked(p, MOS_SIGSTOP, &info);
            if (p->stopped) { // job-control stopped: let it take the SIGSTOP as a trace stop
                p->stopped = false;
                p->report_stop = false;
                sched::wake_all_locked(&p->stop_wq);
            }
        }
        sched::unlock(f);
        return r;
    }
    if (req == MOS_PTRACE_KILL) {
        uint64_t f = sched::lock();
        Process* p = find_locked(pid);
        int r = !p || p->zombie || p->tracer != me->pid ? -MOS_ESRCH : 0;
        if (!r) {
            if (!p->killed) p->term_signal = MOS_SIGKILL;
            kill_locked(p, 128 + MOS_SIGKILL);
        }
        sched::unlock(f);
        return r;
    }

    switch (req) {
    case MOS_PTRACE_PEEKDATA:
    case MOS_PTRACE_POKEDATA: {
        uint64_t f = sched::lock();
        Process* p = stopped_tracee_locked(me, pid);
        mm::AddressSpace* as = p ? p->as : nullptr;
        if (p) p->trace_access++; // the space stays while we use it (exit and exec wait)
        sched::unlock(f);
        if (!p) return -MOS_ESRCH;
        uint64_t word = data;
        int r = access_memory(p, as, addr, &word, sizeof(uintptr_t), req == MOS_PTRACE_POKEDATA); // a long
        f = sched::lock();
        p->trace_access--;
        sched::wake_all_locked(&p->stop_wq);
        sched::unlock(f);
        if (r < 0) return r;
        if (req == MOS_PTRACE_PEEKDATA && sys::copy_to_user((void*)data, &word, sizeof(uintptr_t)) < 0) return -MOS_EFAULT;
        return 0;
    }
    case MOS_PTRACE_GETREGS:
    case MOS_PTRACE_GETSIGINFO: {
        mos_regs regs;
        mos_siginfo si;
        uint64_t f = sched::lock();
        Process* p = stopped_tracee_locked(me, pid);
        if (p) {
            arch::frame_get_regs(p->trace_frame, &regs);
            si = p->trace_info;
        }
        sched::unlock(f);
        if (!p) return -MOS_ESRCH;
        int r = req == MOS_PTRACE_GETREGS ? sys::copy_to_user((void*)data, &regs, sizeof regs)
                                          : sys::copy_to_user((void*)data, &si, sizeof si);
        return r < 0 ? -MOS_EFAULT : 0;
    }
    case MOS_PTRACE_SETREGS: {
        mos_regs regs;
        if (sys::copy_from_user(&regs, (const void*)data, sizeof regs) < 0) return -MOS_EFAULT;
        uint64_t f = sched::lock();
        Process* p = stopped_tracee_locked(me, pid);
        int r = !p ? -MOS_ESRCH : arch::frame_set_regs(p->trace_frame, &regs) ? 0 : -MOS_EIO;
        sched::unlock(f);
        return r;
    }
    case MOS_PTRACE_SETWATCH: {
        mos_watch w;
        if (sys::copy_from_user(&w, (const void*)data, sizeof w) < 0) return -MOS_EFAULT;
        if (addr >= MOS_WATCH_SLOTS) return -MOS_EINVAL;
        if (w.type != MOS_WATCH_OFF) {
            if (w.type != MOS_WATCH_WRITE && w.type != MOS_WATCH_RW) return -MOS_EINVAL;
            if ((w.len != 1 && w.len != 2 && w.len != 4 && w.len != 8) || (w.addr & (w.len - 1)) ||
                w.addr + w.len > arch::USER_HALF_END)
                return -MOS_EINVAL;
        } else {
            w = mos_watch{};
        }
        uint64_t f = sched::lock();
        Process* p = stopped_tracee_locked(me, pid);
        if (p) { // its threads are all off the CPUs and load the set when they run again
            p->watch[addr] = w;
            p->watch_on = false;
            for (int i = 0; i < MOS_WATCH_SLOTS; i++)
                if (p->watch[i].type) p->watch_on = true;
        }
        sched::unlock(f);
        return p ? 0 : -MOS_ESRCH;
    }
    case MOS_PTRACE_CONT:
    case MOS_PTRACE_SINGLESTEP:
    case MOS_PTRACE_DETACH: {
        if (data >= MOS_NSIG) return -MOS_EIO;
#if defined(__arm__)
        if (req == MOS_PTRACE_SINGLESTEP) return -MOS_EIO; // no hardware step: debuggers plant breakpoints
#endif
        uint64_t f = sched::lock();
        Process* p = stopped_tracee_locked(me, pid);
        if (!p) {
            sched::unlock(f);
            return -MOS_ESRCH;
        }
        if (req == MOS_PTRACE_DETACH) {
            detach_locked(p, (int)data);
        } else {
            p->trace_thread->trace_step = req == MOS_PTRACE_SINGLESTEP;
            p->trace_resumed = true;
            p->trace_resume_sig = (int)data;
            sched::wake_all_locked(&p->stop_wq);
        }
        sched::unlock(f);
        return 0;
    }
    default:
        return -MOS_EIO;
    }
}

} // namespace proc
