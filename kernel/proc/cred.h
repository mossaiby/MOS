// Process credentials and permission checks (classic Unix model).
//
// Every process has real, effective and saved user and group ids, up to MOS_NGROUPS
// supplementary groups, a umask and capability sets (mos/syscall.h, MOS_CAP_*). Effective ids
// decide file access; the real ids are used by access(). Privileges come from the effective
// capabilities, not from uid 0 itself: CAP_DAC_OVERRIDE passes read/write checks and
// executes a file if any execute bit is set, CAP_DAC_READ_SEARCH passes reads and searches.
// Kernel threads have every capability.
#pragma once
#include <stdint.h>
#include <mos/syscall.h>

namespace proc {

struct Process;

struct Cred {
    uint32_t uid, euid, suid;
    uint32_t gid, egid, sgid;
    uint32_t groups[MOS_NGROUPS];
    uint32_t ngroups;
    uint32_t umask;
    uint64_t cap_eff, cap_perm, cap_inh, cap_bnd;
    bool keepcaps;
};

const Cred* current_cred();               // the caller's credentials (root for kernel threads)
bool capable(const Cred* c, int cap);    // in the effective set
bool capable(int cap);                   // the caller
void cred_init_root(Cred* c);            // uid 0 with every capability (kernel-started processes)
// execve: set-user/group-id bits of the image (st, or none), then the capability rules
void cred_exec(Cred* c, const mos_stat* st);
bool in_group(const Cred* c, uint32_t gid, bool real = false);
// May `c` access an object with these attributes? want = MOS_R_OK | MOS_W_OK | MOS_X_OK.
// With real = true the real ids are used (access()). Returns 0 or -EACCES.
// Directory searches pass without checking (CAP_DAC_READ_SEARCH or CAP_DAC_OVERRIDE; for the
// real ids of access(), real uid 0 with the capability permitted).
bool search_override(const Cred* c, bool real = false);
int check_access(const Cred* c, uint32_t mode, uint32_t uid, uint32_t gid, int want, bool is_dir, bool real = false);
// The same with an access control list: the owning group's entry and named USER/GROUP entries
// (n = 0: plain mode bits); the group bits of mode are the mask.
int check_access_acl(const Cred* c, uint32_t mode, uint32_t uid, uint32_t gid, const mos_acl_entry* acl, int n,
                     int want, bool is_dir, bool real = false);

// system calls (cred.cpp)
int sys_setuid(uint32_t uid);
int sys_setgid(uint32_t gid);
int sys_setgroups(uint32_t n, const uint32_t* list);
uint32_t sys_umask(uint32_t mask);
int sys_capctl(int op, int pid, uint64_t arg);

} // namespace proc
