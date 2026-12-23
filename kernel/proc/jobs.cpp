// Process groups, sessions and the ITIMER_REAL timers.
//
// A session (setsid) groups the jobs of one login; its terminal knows the session and the
// foreground process group (drivers/console.cpp). Everything here is protected by the
// scheduler lock, like the process list and signal state.
#include "proc/process.h"
#include "core/time.h"
#include "mos_common.h"

namespace proc {

bool group_in_session_locked(int pgid, int sid) {
    list_for_each(n, all_locked()) {
        Process* p = container_of(n, Process, all_link);
        if (p->pgid == pgid && p->sid == sid) return true;
    }
    return false;
}

bool group_orphaned_locked(int pgid) {
    list_for_each(n, all_locked()) {
        Process* p = container_of(n, Process, all_link);
        if (p->pgid != pgid || p->zombie || p->detached || !p->ppid) continue;
        Process* parent = find_locked(p->ppid);
        if (parent && !parent->zombie && parent->pgid != pgid && parent->sid == p->sid) return false;
    }
    return true;
}

void session_ended_locked(int sid) {
    list_for_each(n, all_locked()) {
        Process* p = container_of(n, Process, all_link);
        if (p->sid != sid || !p->stopped) continue;
        post_signal_locked(p, MOS_SIGHUP, nullptr);
        post_signal_locked(p, MOS_SIGCONT, nullptr);
    }
}

int setpgid(int pid, int pgid) {
    Process* me = current();
    if (pid < 0 || pgid < 0) return -MOS_EINVAL;
    uint64_t f = sched::lock();
    Process* p = pid ? find_locked(pid) : me;
    int r = 0;
    if (!p || (p != me && p->ppid != me->pid)) r = -MOS_ESRCH;
    else if (p->sid != me->sid || p->sid == p->pid) r = -MOS_EPERM; // other session, or a leader
    else {
        if (!pgid) pgid = p->pid;
        if (pgid != p->pid && !group_in_session_locked(pgid, p->sid)) r = -MOS_EPERM;
        else p->pgid = pgid;
    }
    sched::unlock(f);
    return r;
}

int getpgid(int pid) {
    uint64_t f = sched::lock();
    Process* p = pid ? find_locked(pid) : current();
    int r = p ? p->pgid : -MOS_ESRCH;
    sched::unlock(f);
    return r;
}

int getsid(int pid) {
    uint64_t f = sched::lock();
    Process* p = pid ? find_locked(pid) : current();
    int r = p ? p->sid : -MOS_ESRCH;
    sched::unlock(f);
    return r;
}

int setsid() {
    Process* me = current();
    uint64_t f = sched::lock();
    int r = me->pid;
    list_for_each(n, all_locked())
        if (container_of(n, Process, all_link)->pgid == me->pid) r = -MOS_EPERM; // already a group
    if (r > 0) me->sid = me->pgid = me->pid;
    sched::unlock(f);
    return r;
}

int tty_background_locked(int tty_sid, int tty_pgid, int sig) {
    Process* p = current();
    if (!p || !tty_pgid || p->sid != tty_sid || p->pgid == tty_pgid) return 0;
    uint64_t bit = 1ull << (sig - 1);
    if ((sched::current()->sig_blocked & bit) || p->sigact[sig].handler == MOS_SIG_IGN)
        return sig == MOS_SIGTTIN ? -MOS_EIO : 0;
    if (group_orphaned_locked(p->pgid)) return -MOS_EIO;
    signal_group_locked(p->pgid, sig);
    return -MOS_EINTR;
}

// ---- timers. The timer interrupt of CPU 0 compares g_next_timer with every tick and only
// walks the process list when something is due.
uint64_t g_next_timer = ~0ull;

static uint64_t us_to_ticks(uint64_t us) {
    constexpr uint64_t TICK_US = 1000000 / kern::TIMER_HZ;
    return us / TICK_US + (us % TICK_US != 0);
}

int set_itimer(const mos_itimer* set, mos_itimer* old) {
    constexpr uint64_t MAX_US = 1ull << 60;
    if (set && (set->value_us > MAX_US || set->interval_us > MAX_US)) return -MOS_EINVAL;
    Process* p = current();
    uint64_t f = sched::lock();
    uint64_t now = kern::ticks();
    if (old) {
        old->interval_us = p->alarm_interval * (1000000 / kern::TIMER_HZ);
        old->value_us = !p->alarm_at ? 0 : (p->alarm_at > now ? p->alarm_at - now : 1) * (1000000 / kern::TIMER_HZ);
    }
    if (set) {
        // one more tick: the current one is already partly over, and a timer must not be early
        p->alarm_at = set->value_us ? now + us_to_ticks(set->value_us) + 1 : 0;
        p->alarm_interval = set->value_us ? us_to_ticks(set->interval_us) : 0;
        if (p->alarm_at && p->alarm_at < g_next_timer) g_next_timer = p->alarm_at;
    }
    sched::unlock(f);
    return 0;
}

void timers_expire_locked(uint64_t now) {
    uint64_t next = ~0ull;
    list_for_each(n, all_locked()) {
        Process* p = container_of(n, Process, all_link);
        if (!p->alarm_at) continue;
        if (p->alarm_at <= now) {
            // expiries missed meanwhile merge into one signal; the period stays on its grid
            uint64_t due = p->alarm_at, step = p->alarm_interval;
            p->alarm_at = step ? due + ((now - due) / step + 1) * step : 0;
            post_signal_locked(p, MOS_SIGALRM, nullptr);
        }
        if (p->alarm_at && p->alarm_at < next) next = p->alarm_at;
    }
    g_next_timer = next;
}

} // namespace proc
