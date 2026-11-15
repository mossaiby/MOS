#include "proc/cred.h"
#include "proc/process.h"
#include "sched/sched.h"
#include "mos_common.h"

namespace proc {

static const Cred g_root_cred = {0, 0, 0, 0, 0, 0, {}, 0, 022};

const Cred* current_cred() {
    Process* p = current();
    return p ? &p->cred : &g_root_cred;
}

bool is_root(const Cred* c) { return c->euid == 0; }

bool in_group(const Cred* c, uint32_t gid, bool real) {
    if ((real ? c->gid : c->egid) == gid) return true;
    for (uint32_t i = 0; i < c->ngroups && i < MOS_NGROUPS; i++)
        if (c->groups[i] == gid) return true;
    return false;
}

int check_access(const Cred* c, uint32_t mode, uint32_t uid, uint32_t gid, int want, bool is_dir, bool real) {
    uint32_t who = real ? c->uid : c->euid;
    if (who == 0) {
        // root: everything, except executing a file that nobody may execute
        if ((want & MOS_X_OK) && !is_dir && !(mode & 0111)) return -MOS_EACCES;
        return 0;
    }
    uint32_t bits;
    if (who == uid) bits = (mode >> 6) & 7;
    else if (in_group(c, gid, real)) bits = (mode >> 3) & 7;
    else bits = mode & 7;
    return ((uint32_t)want & bits) == (uint32_t)want ? 0 : -MOS_EACCES;
}

int sys_setuid(uint32_t uid) {
    Process* p = current();
    uint64_t f = sched::lock();
    Cred& c = p->cred;
    int r = 0;
    if (c.euid == 0) c.uid = c.euid = c.suid = uid;     // root: change all three (drop privileges)
    else if (uid == c.uid || uid == c.suid) c.euid = uid; // switch between real and saved
    else r = -MOS_EPERM;
    sched::unlock(f);
    return r;
}

int sys_setgid(uint32_t gid) {
    Process* p = current();
    uint64_t f = sched::lock();
    Cred& c = p->cred;
    int r = 0;
    if (c.euid == 0) c.gid = c.egid = c.sgid = gid;
    else if (gid == c.gid || gid == c.sgid) c.egid = gid;
    else r = -MOS_EPERM;
    sched::unlock(f);
    return r;
}

int sys_setgroups(uint32_t n, const uint32_t* list) {
    Process* p = current();
    if (p->cred.euid != 0) return -MOS_EPERM;
    if (n > MOS_NGROUPS) return -MOS_EINVAL;
    uint64_t f = sched::lock();
    for (uint32_t i = 0; i < n; i++) p->cred.groups[i] = list[i];
    p->cred.ngroups = n;
    sched::unlock(f);
    return 0;
}

uint32_t sys_umask(uint32_t mask) {
    Process* p = current();
    uint32_t old = p->cred.umask;
    p->cred.umask = mask & 0777;
    return old;
}

} // namespace proc
