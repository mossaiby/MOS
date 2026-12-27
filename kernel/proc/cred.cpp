#include "proc/cred.h"
#include "proc/process.h"
#include "sched/sched.h"
#include "mos_common.h"
#include "syscall/uaccess.h"

namespace proc {

static const Cred g_root_cred = {0, 0, 0, 0, 0, 0, {}, 0, 022, MOS_CAP_ALL, MOS_CAP_ALL, 0, MOS_CAP_ALL, false};

const Cred* current_cred() {
    Process* p = current();
    return p ? &p->cred : &g_root_cred;
}

bool capable(const Cred* c, int cap) { return (c->cap_eff >> cap) & 1; }
bool capable(int cap) { return capable(current_cred(), cap); }

void cred_init_root(Cred* c) {
    *c = g_root_cred;
}

void cred_exec(Cred* c, const mos_stat* st) {
    if (st && st->type == MOS_FT_FILE) {
        if (st->mode & MOS_S_ISUID) c->euid = c->suid = st->uid;
        if (st->mode & MOS_S_ISGID) c->egid = c->sgid = st->gid;
    }
    if (c->euid == 0 || c->uid == 0) {
        c->cap_perm = c->cap_bnd;
        c->cap_eff = c->euid == 0 ? c->cap_perm : 0;
    } else {
        c->cap_perm &= c->cap_inh & c->cap_bnd;
        c->cap_eff = c->cap_perm;
    }
    c->keepcaps = false;
}

// After a uid change (old ids o): the capability rules of the header.
static void caps_after_setuid(Cred& c, uint32_t ouid, uint32_t oeuid, uint32_t osuid) {
    bool was = ouid == 0 || oeuid == 0 || osuid == 0, is = c.uid == 0 || c.euid == 0 || c.suid == 0;
    if (was && !is && !c.keepcaps) c.cap_perm = c.cap_eff = 0;
    if (oeuid == 0 && c.euid != 0) c.cap_eff = 0;
    else if (oeuid != 0 && c.euid == 0) c.cap_eff = c.cap_perm;
}

// A capability for a DAC check; for the real-id checks of access() the permitted set counts,
// and only for real uid 0.
static bool dac_cap(const Cred* c, int cap, bool real) {
    return real ? c->uid == 0 && ((c->cap_perm >> cap) & 1) : capable(c, cap);
}

// Capabilities that grant the access by themselves.
static bool cap_grants(const Cred* c, uint32_t mode, int want, bool is_dir, bool real) {
    if (dac_cap(c, MOS_CAP_DAC_OVERRIDE, real))
        return !((want & MOS_X_OK) && !is_dir && !(mode & 0111)); // a file nobody may execute
    if (dac_cap(c, MOS_CAP_DAC_READ_SEARCH, real))
        return !(want & MOS_W_OK) && (is_dir || !(want & MOS_X_OK));
    return false;
}

bool search_override(const Cred* c, bool real) {
    return dac_cap(c, MOS_CAP_DAC_READ_SEARCH, real) || dac_cap(c, MOS_CAP_DAC_OVERRIDE, real);
}

bool in_group(const Cred* c, uint32_t gid, bool real) {
    if ((real ? c->gid : c->egid) == gid) return true;
    for (uint32_t i = 0; i < c->ngroups && i < MOS_NGROUPS; i++)
        if (c->groups[i] == gid) return true;
    return false;
}

int check_access(const Cred* c, uint32_t mode, uint32_t uid, uint32_t gid, int want, bool is_dir, bool real) {
    uint32_t who = real ? c->uid : c->euid;
    if (cap_grants(c, mode, want, is_dir, real)) return 0;
    uint32_t bits;
    if (who == uid) bits = (mode >> 6) & 7;
    else if (in_group(c, gid, real)) bits = (mode >> 3) & 7;
    else bits = mode & 7;
    return ((uint32_t)want & bits) == (uint32_t)want ? 0 : -MOS_EACCES;
}

int check_access_acl(const Cred* c, uint32_t mode, uint32_t uid, uint32_t gid, const mos_acl_entry* acl, int n,
                     int want, bool is_dir, bool real) {
    uint32_t who = real ? c->uid : c->euid;
    if (n <= 0 || who == uid || cap_grants(c, mode, want, is_dir, real))
        return check_access(c, mode, uid, gid, want, is_dir, real);
    uint32_t w = (uint32_t)want, mask = (mode >> 3) & 7;
    for (int i = 0; i < n; i++)
        if (acl[i].tag == MOS_ACL_USER && acl[i].id == who) return (w & acl[i].perm & mask) == w ? 0 : -MOS_EACCES;
    bool member = false; // in a group with an entry: those entries alone decide
    for (int i = 0; i < n; i++) {
        uint32_t g;
        if (acl[i].tag == MOS_ACL_GROUP_OBJ) g = gid;
        else if (acl[i].tag == MOS_ACL_GROUP) g = acl[i].id;
        else continue;
        if (!in_group(c, g, real)) continue;
        member = true;
        if ((w & acl[i].perm & mask) == w) return 0;
    }
    if (member) return -MOS_EACCES;
    return (w & mode & 7) == w ? 0 : -MOS_EACCES;
}

int sys_setuid(uint32_t uid) {
    Process* p = current();
    uint64_t f = sched::lock();
    Cred& c = p->cred;
    int r = 0;
    uint32_t ou = c.uid, oe = c.euid, os = c.suid;
    if (capable(&c, MOS_CAP_SETUID)) c.uid = c.euid = c.suid = uid; // change all three (drop privileges)
    else if (uid == c.uid || uid == c.suid) c.euid = uid;           // switch between real and saved
    else r = -MOS_EPERM;
    if (!r) caps_after_setuid(c, ou, oe, os);
    sched::unlock(f);
    return r;
}

int sys_setgid(uint32_t gid) {
    Process* p = current();
    uint64_t f = sched::lock();
    Cred& c = p->cred;
    int r = 0;
    if (capable(&c, MOS_CAP_SETGID)) c.gid = c.egid = c.sgid = gid;
    else if (gid == c.gid || gid == c.sgid) c.egid = gid;
    else r = -MOS_EPERM;
    sched::unlock(f);
    return r;
}

int sys_setgroups(uint32_t n, const uint32_t* list) {
    Process* p = current();
    if (!capable(&p->cred, MOS_CAP_SETGID)) return -MOS_EPERM;
    if (n > MOS_NGROUPS) return -MOS_EINVAL;
    uint64_t f = sched::lock();
    for (uint32_t i = 0; i < n; i++) p->cred.groups[i] = list[i];
    p->cred.ngroups = n;
    sched::unlock(f);
    return 0;
}

int sys_capctl(int op, int pid, uint64_t arg) {
    Process* me = current();
    if (op == MOS_CAP_GET) {
        mos_caps out{};
        uint64_t f = sched::lock();
        Process* p = pid ? find_locked(pid) : me;
        if (p) {
            out = {p->cred.cap_eff, p->cred.cap_perm, p->cred.cap_inh, p->cred.cap_bnd, p->cred.keepcaps, 0};
        }
        sched::unlock(f);
        if (!p) return -MOS_ESRCH;
        return sys::copy_to_user((void*)arg, &out, sizeof out);
    }
    if (pid) return -MOS_EINVAL; // only the caller's own sets change
    Cred& c = me->cred;
    if (op == MOS_CAP_SET) {
        mos_caps in;
        int r = sys::copy_from_user(&in, (const void*)arg, sizeof in);
        if (r) return r;
        uint64_t f = sched::lock();
        uint64_t inh_room = (capable(&c, MOS_CAP_SETPCAP) ? MOS_CAP_ALL : c.cap_inh | c.cap_perm) & c.cap_bnd;
        if ((in.permitted & ~c.cap_perm) || (in.effective & ~in.permitted) || (in.inheritable & ~inh_room) ||
            ((in.effective | in.permitted | in.inheritable) & ~MOS_CAP_ALL)) {
            r = -MOS_EPERM;
        } else {
            c.cap_perm = in.permitted;
            c.cap_eff = in.effective;
            c.cap_inh = in.inheritable;
        }
        sched::unlock(f);
        return r;
    }
    if (op == MOS_CAP_BOUND_DROP) {
        if (!capable(&c, MOS_CAP_SETPCAP)) return -MOS_EPERM;
        uint64_t f = sched::lock();
        c.cap_bnd &= ~arg;
        sched::unlock(f);
        return 0;
    }
    if (op == MOS_CAP_KEEPCAPS) {
        if (arg > 1) return -MOS_EINVAL;
        c.keepcaps = arg;
        return 0;
    }
    return -MOS_EINVAL;
}

uint32_t sys_umask(uint32_t mask) {
    Process* p = current();
    uint32_t old = p->cred.umask;
    p->cred.umask = mask & 0777;
    return old;
}

} // namespace proc
