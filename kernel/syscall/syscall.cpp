// System call entry, dispatch and process/thread/memory system calls.
#include "drivers/devices.h"
#include "drivers/block.h"
#include "syscall/syscall.h"
#include "syscall/uaccess.h"
#include "proc/process.h"
#include "sched/sched.h"
#include "fs/file.h"
#include "fs/vfs.h"
#include "fs/pcache.h"
#include "arch/arch.h"
#include "core/log.h"
#include "core/time.h"
#include "core/random.h"
#include "core/version.h"
#include "drivers/rtc.h"
#include "mm/mm.h"
#include "mos_common.h"


namespace sys {

static SyscallFn g_table[SYS_COUNT];

void register_syscall(int num, SyscallFn fn) {
    if (num >= 0 && num < SYS_COUNT) g_table[num] = fn;
}

bool restarts_after_handler(int64_t nr) {
    switch (nr) {
    case SYS_READ: case SYS_WRITE: case SYS_WAITPID: case SYS_FUTEX_WAIT: case SYS_THREAD_JOIN: case SYS_IOCTL:
    case SYS_ACCEPT: case SYS_CONNECT: case SYS_SENDTO: case SYS_RECVFROM:
        return true;
    default:
        return false; // sleeps and poll report EINTR, as on other systems
    }
}

// Interrupted, but no handler ran (stopped and continued): invisible to the program.
static bool restarts_silently(int64_t nr) {
    return restarts_after_handler(nr) || nr == SYS_SLEEP_MS || nr == SYS_POLL || nr == SYS_EPOLL_WAIT || nr == SYS_SIGSUSPEND || nr == SYS_PORT_RECV || nr == SYS_SIGTIMEDWAIT;
}

void rewind_syscall(arch::InterruptFrame* f, int64_t nr) {
    arch::frame_rewind_syscall(f, nr);
}

uint64_t restart_deadline(uint64_t timeout_ms) {
    sched::Thread* t = sched::current();
    if (!t->restart_deadline) t->restart_deadline = kern::uptime_ms() + timeout_ms;
    return t->restart_deadline;
}

// Calls that undo everything when they fail with ENOMEM, so they may simply run again.
static bool retries_on_enomem(uint64_t nr) {
    switch (nr) {
    case SYS_FORK: case SYS_EXECVE: case SYS_SPAWN: case SYS_THREAD_CREATE: case SYS_MMAP: case SYS_PIPE:
    case SYS_PIPE2: case SYS_SHM_CREATE: case SYS_SOCKET: case SYS_SOCKETPAIR: case SYS_EPOLL_CREATE:
        return true;
    default:
        return false;
    }
}

uint64_t g_enomem_retries; // calls run again after reclaim (/proc/meminfo: SyscallReclaims)

extern "C" void syscall_dispatch(arch::InterruptFrame* f) {
    uint64_t n = arch::frame_syscall_nr(f);
    int64_t r = -MOS_ENOSYS;
    sched::Thread* t = sched::current();
    t->uframe = f;
    uint64_t a[6];
    arch::frame_syscall_args(f, a);
    if (n < SYS_COUNT && g_table[n]) r = g_table[n](a[0], a[1], a[2], a[3], a[4], a[5]);
    proc::Process* p = proc::current();
    // Short of memory: free some as a page fault would (cached pages, swap space, then the
    // OOM killer), asking for more each time, and try again. Only while memory is in fact
    // that short, so an ENOMEM for other reasons (no address range) frees nothing.
    for (int i = 0; i < 4 && r == -MOS_ENOMEM && p && retries_on_enomem(n) && arch::irqs_enabled(); i++) {
        uint64_t want = 256ull << i; // 1 MiB, then 2, 4 and 8
        if (mm::free_page_count() > mm::user_reserve_pages() + want) break;
        if (!proc::oom_recover(p, want)) break;
        __atomic_fetch_add(&g_enomem_retries, 1, __ATOMIC_RELAXED);
        r = g_table[n](a[0], a[1], a[2], a[3], a[4], a[5]);
    }
    arch::frame_set_ret(f, (uint64_t)r);
    t->uframe = nullptr;
    if (p && proc::must_exit(t)) sched::exit_current(-1);
    if (!p) return;
    if (t->trace_step || t->trace_exec) proc::trace_syscall_exit(f); // ptrace: step over it, exec stop
    // Only these calls return a real EINTR; sigreturn may return -EINTR as a restored value.
    t->restart_nr = r == -MOS_EINTR && restarts_silently((int64_t)n) ? (int64_t)n : -1;
    if (proc::interrupted()) proc::deliver_signals(f);
    if (proc::must_exit(t)) sched::exit_current(-1); // SIGKILL while stopped
    if (t->restart_nr >= 0) rewind_syscall(f, t->restart_nr); // no handler ran
    else t->restart_deadline = 0;
    t->restart_nr = -1;
}

static void int80_handler(arch::InterruptFrame* f) {
    arch::sti();
    syscall_dispatch(f);
    arch::cli();
}

int copy_string_vector(uint64_t uvec, char*** out, int max_count, size_t max_bytes) {
    *out = nullptr;
    if (!uvec) {
        char** v = (char**)mm::kcalloc(1, sizeof(char*));
        if (!v) return -MOS_ENOMEM;
        *out = v;
        return 0;
    }
    uint64_t ptrs[256];
    int count = 0;
    size_t total = 0;
    char tmp[1024];
    for (;; count++) {
        if (count >= max_count || count >= 256) return -MOS_E2BIG;
        uintptr_t p; // a user pointer: the same width as the kernel's on every MOS target
        if (copy_from_user(&p, (void*)(uintptr_t)(uvec + count * sizeof p), sizeof p) < 0) return -MOS_EFAULT;
        if (!p) break;
        int64_t len = strncpy_from_user(tmp, (const char*)p, sizeof tmp);
        if (len < 0) return (int)len;
        ptrs[count] = p;
        total += len + 1;
        if (total > max_bytes) return -MOS_E2BIG;
    }
    char** v = (char**)mm::kmalloc((count + 1) * sizeof(char*) + total);
    if (!v) return -MOS_ENOMEM;
    char* s = (char*)(v + count + 1);
    size_t left = total; // the strings may have changed since the first pass: never write past the block
    for (int i = 0; i < count; i++) {
        int64_t len = strncpy_from_user(s, (const char*)ptrs[i], left < sizeof tmp ? left : sizeof tmp);
        if (len < 0) { mm::kfree(v); return len == -MOS_ENAMETOOLONG ? -MOS_E2BIG : -MOS_EFAULT; }
        left -= len + 1;
        v[i] = s;
        s += len + 1;
    }
    v[count] = nullptr;
    *out = v;
    return count;
}

// ---------------------------------------------------------------- process calls
static int64_t sys_exit(uint64_t code, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    proc::exit_process((int)code);
}

static int64_t sys_getpid(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return proc::current()->pid;
}

static int64_t sys_getppid(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return proc::current()->ppid;
}

static int64_t sys_gettid(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return sched::current()->tid;
}

static int64_t sys_yield(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    sched::yield();
    return 0;
}

static int64_t sys_sleep_ms(uint64_t ms, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    if (proc::interrupted()) return -MOS_EINTR;
    uint64_t end = restart_deadline(ms), now = kern::uptime_ms();
    if (now < end || !ms) sched::sleep_ms(ms ? end - now : 0); // a signal wakes the sleeper early
    return proc::interrupted() ? -MOS_EINTR : 0;
}

// Thread of the calling process by id (0 = caller).
static sched::Thread* own_thread(uint64_t tid) {
    if (!tid) return sched::current();
    sched::Thread* t = sched::find_thread((int)tid);
    return t && t->process == proc::current() ? t : nullptr;
}

static int64_t sys_set_affinity(uint64_t tid, uint64_t mask, uint64_t, uint64_t, uint64_t, uint64_t) {
    sched::Thread* t = own_thread(tid);
    if (!t) return -MOS_ESRCH;
    return sched::set_affinity(t, mask);
}

static int64_t sys_get_affinity(uint64_t tid, uint64_t umask, uint64_t, uint64_t, uint64_t, uint64_t) {
    sched::Thread* t = own_thread(tid);
    if (!t) return -MOS_ESRCH;
    uint64_t mask = t->affinity & sched::online_mask();
    if (!umask) return (int64_t)mask; // original form: ambiguous with an error when CPU 63 is in the mask
    return copy_to_user((void*)umask, &mask, sizeof mask) < 0 ? -MOS_EFAULT : 0;
}

static int64_t sys_getcpu(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return arch::this_cpu()->id;
}

static int64_t sys_getrandom(uint64_t ubuf, uint64_t len, uint64_t, uint64_t, uint64_t, uint64_t) {
    if (len > 256) len = 256;
    uint8_t tmp[256];
    for (size_t i = 0; i < len; i += 8) {
        uint64_t r = kern::random64();
        memcpy(tmp + i, &r, len - i < 8 ? len - i : 8);
    }
    if (copy_to_user((void*)ubuf, tmp, len) < 0) return -MOS_EFAULT;
    return (int64_t)len;
}

// Kernel log ring (dmesg): readable by everyone, like the boot log on the console.
static int64_t sys_klog(uint64_t from, uint64_t ubuf, uint64_t len, uint64_t unext, uint64_t, uint64_t) {
    char tmp[1024];
    uint64_t done = 0, pos = from;
    while (done < len) {
        uint64_t want = len - done < sizeof tmp ? len - done : sizeof tmp;
        uint64_t n = kern::log_read(pos, tmp, want, &pos);
        if (!n) break;
        if (copy_to_user((void*)(ubuf + done), tmp, n) < 0) return -MOS_EFAULT;
        done += n;
    }
    if (!done) kern::log_read(from, tmp, 0, &pos);
    if (unext && copy_to_user((void*)unext, &pos, sizeof pos) < 0) return -MOS_EFAULT;
    return (int64_t)done;
}

static int64_t sys_fork(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return proc::fork(sched::current()->uframe);
}

static int64_t sys_execve(uint64_t upath, uint64_t uargv, uint64_t uenvp, uint64_t, uint64_t, uint64_t) {
    char path[256];
    int64_t r = strncpy_from_user(path, (const char*)upath, sizeof path);
    if (r < 0) return r;
    char **argv, **envp;
    r = copy_string_vector(uargv, &argv, 128, 64 * 1024);
    if (r < 0) return r;
    r = copy_string_vector(uenvp, &envp, 128, 64 * 1024);
    if (r < 0) { mm::kfree(argv); return r; }
    char full[512];
    r = fs::path_resolve(proc::current()->cwd, path, full, sizeof full);
    if (r >= 0) r = proc::exec(full, argv, envp, sched::current()->uframe);
    mm::kfree(argv);
    mm::kfree(envp);
    return r;
}

static int64_t sys_sigaction(uint64_t sig, uint64_t act, uint64_t old, uint64_t, uint64_t, uint64_t) {
    return proc::sys_sigaction((int)sig, act, old);
}
static int64_t sys_sigaltstack(uint64_t unew, uint64_t uold, uint64_t, uint64_t, uint64_t, uint64_t) {
    return proc::sys_sigaltstack(sched::current()->uframe, unew, uold);
}
static int64_t sys_sigprocmask(uint64_t how, uint64_t set, uint64_t old, uint64_t, uint64_t, uint64_t) {
    return proc::sys_sigprocmask((int)how, set, old);
}
static int64_t sys_sigpending(uint64_t set, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return proc::sys_sigpending(set);
}
static int64_t sys_sigsuspend(uint64_t mask, uint64_t mask_hi, uint64_t, uint64_t, uint64_t, uint64_t) {
#if defined(__arm__)
    mask = (uint32_t)mask | (uint64_t)(uint32_t)mask_hi << 32; // 32-bit registers: the mask in two
#endif
    return proc::sys_sigsuspend(mask);
}

static int64_t sys_sigqueue(uint64_t pid, uint64_t sig, uint64_t value, uint64_t, uint64_t, uint64_t) {
    return proc::sys_sigqueue((int)pid, (int)sig, value);
}

static int64_t sys_sigtimedwait(uint64_t set, uint64_t info, uint64_t timeout, uint64_t, uint64_t, uint64_t) {
    return proc::sys_sigtimedwait(set, info, (int64_t)timeout);
}
static int64_t sys_sigreturn(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return proc::sys_sigreturn(sched::current()->uframe);
}

static int64_t sys_uptime(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return (int64_t)kern::uptime_ms();
}

static int64_t sys_spawn(uint64_t upath, uint64_t uargv, uint64_t uenvp, uint64_t flags, uint64_t ustdio, uint64_t pgid) {
    char path[256];
    int64_t r = strncpy_from_user(path, (const char*)upath, sizeof path);
    if (r < 0) return r;
    char **argv, **envp;
    r = copy_string_vector(uargv, &argv, 128, 64 * 1024);
    if (r < 0) return r;
    r = copy_string_vector(uenvp, &envp, 128, 64 * 1024);
    if (r < 0) { mm::kfree(argv); return r; }
    proc::Process* me = proc::current();
    proc::SpawnArgs a{};
    a.argv = argv;
    a.envp = envp;
    a.ppid = me->pid;
    a.detach = flags & MOS_SPAWN_DETACH;
    a.flags = (uint32_t)flags;
    a.pgid = flags & MOS_SPAWN_PGROUP ? (int)pgid : 0;
    int stdio_fds[3] = {0, 1, 2};
    if (ustdio && copy_from_user(stdio_fds, (void*)ustdio, sizeof stdio_fds) < 0) r = -MOS_EFAULT;
    for (int i = 0; i < 3 && r >= 0; i++) {
        a.stdio[i] = proc::fd_get(me, stdio_fds[i]);
        if (!a.stdio[i] && stdio_fds[i] >= 0) r = -MOS_EBADF;
    }
    if (r >= 0) {
        // resolve relative paths against cwd
        char full[512];
        r = fs::path_resolve(me->cwd, path, full, sizeof full);
        if (r >= 0) r = proc::spawn_path(full, a);
    }
    for (int i = 0; i < 3; i++) fs::file_unref(a.stdio[i]);
    mm::kfree(argv);
    mm::kfree(envp);
    return r;
}

static int64_t sys_waitpid(uint64_t pid, uint64_t ustatus, uint64_t flags, uint64_t, uint64_t, uint64_t) {
    int status = 0;
    int r = proc::wait((int)pid, nullptr, (int)flags, &status);
    if (r > 0 && ustatus && copy_to_user((void*)ustatus, &status, sizeof status) < 0) return -MOS_EFAULT;
    return r;
}

static int64_t sys_ptrace(uint64_t req, uint64_t pid, uint64_t addr, uint64_t data, uint64_t, uint64_t) {
    return proc::sys_ptrace((int64_t)req, (int)pid, addr, data);
}

static int64_t sys_kill(uint64_t pid, uint64_t sig, uint64_t, uint64_t, uint64_t, uint64_t) {
    return proc::send_signal((int)pid, (int)sig, MOS_SI_USER);
}

static int64_t sys_setpgid(uint64_t pid, uint64_t pgid, uint64_t, uint64_t, uint64_t, uint64_t) {
    return proc::setpgid((int)pid, (int)pgid);
}
static int64_t sys_getpgid(uint64_t pid, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return proc::getpgid((int)pid);
}
static int64_t sys_setsid(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) { return proc::setsid(); }
static int64_t sys_getsid(uint64_t pid, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return proc::getsid((int)pid);
}

static int64_t sys_setitimer(uint64_t which, uint64_t unew, uint64_t uold, uint64_t, uint64_t, uint64_t) {
    if (which != MOS_ITIMER_REAL) return -MOS_EINVAL;
    mos_itimer set, old;
    if (unew && copy_from_user(&set, (const void*)unew, sizeof set) < 0) return -MOS_EFAULT;
    int r = proc::set_itimer(unew ? &set : nullptr, uold ? &old : nullptr);
    if (r == 0 && uold && copy_to_user((void*)uold, &old, sizeof old) < 0) return -MOS_EFAULT;
    return r;
}

// mmap(addr, len, prot, flags, fd, offset). Only a region is recorded: each page is filled
// when it is first touched (proc/vma.cpp), or at once with MOS_MAP_POPULATE.
// flags 0 or MOS_MAP_ANONYMOUS: zeroed memory; otherwise fd's pages from offset, either a
// private copy or MOS_MAP_SHARED (writes go back to the file: filemap.cpp).
static bool mmap_range_ok(uint64_t addr, uint64_t len) {
    return addr >= proc::USER_MMAP_BASE && addr + len <= proc::USER_THREAD_STACKS && addr + len >= addr;
}

static uint64_t prot_flags(uint64_t prot) {
    if (!prot) return mm::PTE_NX; // PROT_NONE: no access
    uint64_t fl = mm::PTE_USER;   // write and execute access imply read access
    if (prot & MOS_PROT_WRITE) fl |= mm::PTE_WRITE;
    if (!(prot & MOS_PROT_EXEC)) fl |= mm::PTE_NX;
    return fl;
}

// Fill the pages of [va, va+len) that are not present yet (stops at the first failure).
static int populate(proc::Process* p, uint64_t va, uint64_t len, bool write) {
    for (uint64_t o = 0; o < len; o += mm::PAGE_SIZE)
        if (!mm::translate(p->as, va + o) && proc::vma_fault(p, va + o, write) <= 0) return -MOS_ENOMEM;
    return 0;
}

static int64_t sys_mmap(uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags, uint64_t fd, uint64_t off) {
    proc::Process* p = proc::current();
    if (len == 0 || len > (1ull << 36)) return -MOS_EINVAL;
    if (flags & ~(uint64_t)(MOS_MAP_SHARED | MOS_MAP_PRIVATE | MOS_MAP_FIXED | MOS_MAP_ANONYMOUS | MOS_MAP_POPULATE))
        return -MOS_EINVAL;
    if (prot & ~(uint64_t)(MOS_PROT_READ | MOS_PROT_WRITE | MOS_PROT_EXEC)) return -MOS_EINVAL;
    bool anon = (flags & ~(uint64_t)MOS_MAP_POPULATE) == 0 || (flags & MOS_MAP_ANONYMOUS);
    bool shared = flags & MOS_MAP_SHARED;
    if (!anon && ((shared && (flags & MOS_MAP_PRIVATE)) || (!shared && !(flags & MOS_MAP_PRIVATE)))) return -MOS_EINVAL;
    len = mm::align_up(len, mm::PAGE_SIZE);
    // no overcommit beyond reason: a private mapping larger than all memory cannot be backed
    if ((anon || !shared) && len / mm::PAGE_SIZE > mm::total_pages()) return -MOS_ENOMEM;
    fs::File* file = nullptr;
    bool maywrite = true;
    if (!anon) {
        if (off & (mm::PAGE_SIZE - 1)) return -MOS_EINVAL;
        file = proc::fd_get(p, (int)fd);
        if (!file) return -MOS_EBADF;
        uint32_t acc = file->flags & MOS_O_ACCMODE;
        int err = 0;
        if (shared) maywrite = acc == MOS_O_RDWR && file->ops->write;
        if (file->type != MOS_FT_FILE || !file->ops->read) err = -MOS_ENODEV;
        else if (acc == MOS_O_WRONLY) err = -MOS_EACCES;
        else if ((prot & MOS_PROT_WRITE) && !maywrite) err = -MOS_EACCES;
        if (err) {
            fs::file_unref(file);
            return err;
        }
    }
    uint64_t va;
    if (flags & MOS_MAP_FIXED) {
        if ((addr & (mm::PAGE_SIZE - 1)) || !mmap_range_ok(addr, len)) {
            if (file) fs::file_unref(file);
            return -MOS_EINVAL;
        }
        va = addr;
        proc::filemap_remove(p, va, len);
        if (proc::vma_remove(p, va, len) < 0) {
            if (file) fs::file_unref(file);
            return -MOS_ENOMEM;
        }
        mm::unmap_user_range(p->as, va, len, true, p->live_threads > 1);
        fs::pcache_prune();
    } else {
        uint64_t f = sched::lock();
        va = p->mmap_next;
        p->mmap_next += len + mm::PAGE_SIZE; // guard gap
        sched::unlock(f);
    }
    int64_t err = proc::vma_add(p, va, len, prot_flags(prot), file, off, shared, maywrite);
    // shared and writable (now or after mprotect): dirty pages go back to the file
    if (!err && file && shared && maywrite) err = proc::filemap_add(p, va, len, file, off);
    if (file) fs::file_unref(file);
    if (!err && (flags & MOS_MAP_POPULATE) && prot) err = populate(p, va, len, false); // PROT_NONE: nothing to fill
    if (err) {
        proc::filemap_remove(p, va, len);
        proc::vma_remove(p, va, len);
        mm::unmap_user_range(p->as, va, len, true, p->live_threads > 1);
        fs::pcache_prune();
        return err;
    }
    return (int64_t)va;
}

static int64_t sys_munmap(uint64_t addr, uint64_t len, uint64_t, uint64_t, uint64_t, uint64_t) {
    if ((addr & 0xFFF) || addr < proc::USER_MMAP_BASE || len > proc::USER_THREAD_STACKS - addr) return -MOS_EINVAL;
    len = mm::align_up(len, mm::PAGE_SIZE);
    proc::Process* p = proc::current();
    proc::filemap_remove(p, addr, len); // shared file pages go back to their file first
    if (proc::vma_remove(p, addr, len) < 0) return -MOS_ENOMEM;
    // other CPUs may still cache the old entries: flush them before the frames are freed
    mm::unmap_user_range(p->as, addr, len, true, p->live_threads > 1);
    fs::pcache_prune();
    return 0;
}

// mprotect(addr, len, prot): only for mmap memory (the whole range must be mapped).
static int64_t sys_mprotect(uint64_t addr, uint64_t len, uint64_t prot, uint64_t, uint64_t, uint64_t) {
    if ((addr & 0xFFF) || (prot & ~(uint64_t)(MOS_PROT_READ | MOS_PROT_WRITE | MOS_PROT_EXEC))) return -MOS_EINVAL;
    if (len > (1ull << 47)) return -MOS_ENOMEM;
    len = mm::align_up(len, mm::PAGE_SIZE);
    if (len == 0) return 0;
    if (!mmap_range_ok(addr, len)) return -MOS_ENOMEM;
    proc::Process* p = proc::current();
    // a page that loses write access loses its dirty state on some CPUs: write it back first
    if (!(prot & MOS_PROT_WRITE)) proc::filemap_sync(p, addr, len);
    int r = proc::vma_protect(p, addr, len, prot_flags(prot));
    if (r < 0) return r;
    mm::protect_user_range(p->as, addr, len, prot != 0, prot & MOS_PROT_WRITE, prot & MOS_PROT_EXEC);
    if (p->live_threads > 1) arch::tlb_shootdown();
    return 0;
}

static int64_t sys_madvise(uint64_t addr, uint64_t len, uint64_t advice, uint64_t, uint64_t, uint64_t) {
    if (addr & 0xFFF) return -MOS_EINVAL;
    if (advice > MOS_MADV_DONTNEED) return -MOS_EINVAL;
    if (len > (1ull << 47)) return -MOS_ENOMEM;
    len = mm::align_up(len, mm::PAGE_SIZE);
    if (len == 0) return 0;
    proc::Process* p = proc::current();
    if (!mmap_range_ok(addr, len) || !proc::vma_covers(p, addr, len)) return -MOS_ENOMEM;
    if (advice <= MOS_MADV_SEQUENTIAL) {
        return proc::vma_advise(p, addr, len, (int)advice); // read-ahead of file pages on faults
    } else if (advice == MOS_MADV_WILLNEED) {
        populate(p, addr, len, false); // advice: what cannot be filled stays for later
    } else if (advice == MOS_MADV_DONTNEED) {
        proc::filemap_sync(p, addr, len); // a shared file mapping keeps its changes in the file
        mm::unmap_user_range(p->as, addr, len, true, p->live_threads > 1);
        fs::pcache_prune();
    }
    return 0;
}

static int64_t sys_msync(uint64_t addr, uint64_t len, uint64_t flags, uint64_t, uint64_t, uint64_t) {
    if ((addr & 0xFFF) || len > (1ull << 47) || addr + len < addr) return -MOS_EINVAL;
    if ((flags & MOS_MS_ASYNC) && (flags & MOS_MS_SYNC)) return -MOS_EINVAL;
    return proc::filemap_sync(proc::current(), addr, len); // always synchronous
}

static int64_t sys_thread_create(uint64_t entry, uint64_t arg, uint64_t stack, uint64_t, uint64_t, uint64_t) {
    proc::Process* p = proc::current();
    if (!user_range_ok(entry, 1, false)) return -MOS_EFAULT;
    if (!stack) {
        constexpr uint64_t SZ = 256 * 1024;
        uint64_t f = sched::lock();
        uint64_t base = p->thread_stack_next;
        p->thread_stack_next += SZ + 64 * 1024;
        sched::unlock(f);
        if (!mm::map_user_range(p->as, base, SZ, mm::PTE_WRITE | mm::PTE_NX)) return -MOS_ENOMEM;
        stack = base + SZ - 16;
    }
    stack &= ~15ull;
#if defined(__x86_64__)
    // The entry is an ordinary C function: the ABI wants rsp + 8 to be 16-aligned at its first
    // instruction, as if a call had just pushed the return address (it never returns).
    stack -= 8;
#endif
    sched::Thread* t = sched::create_user_thread(p, p->name, entry, stack, arg);
    if (!t) return -MOS_ENOMEM;
    t->detached = false;
    t->owner_pid = p->pid;
    t->exit_wq = (sched::WaitQueue*)mm::kcalloc(1, sizeof(sched::WaitQueue));
    uint64_t f = sched::lock();
    p->threads.push_back(&t->proc_link);
    p->live_threads++;
    int tid = t->tid;
    sched::unlock(f);
    sched::start(t);
    return tid;
}

static int64_t sys_thread_exit(uint64_t code, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    sched::exit_current((int)code);
}

static int64_t sys_thread_join(uint64_t tid, uint64_t ucode, uint64_t, uint64_t, uint64_t, uint64_t) {
    proc::Process* p = proc::current();
    uint64_t f = sched::lock();
    // Look the thread up and claim it under the lock: another joiner may free it at any time.
    sched::Thread* t = sched::find_thread_locked((int)tid);
    if (!t || t->detached || !t->exit_wq || t == sched::current() || t->owner_pid != p->pid) {
        sched::unlock(f);
        return -MOS_ESRCH;
    }
    if (t->join_claimed) { // only one joiner: the winner frees the thread
        sched::unlock(f);
        return -MOS_EINVAL;
    }
    t->join_claimed = true;
    while (t->state != sched::State::Dead) {
        sched::block_locked(t->exit_wq);
        if (t->state != sched::State::Dead && proc::interrupted()) {
            t->join_claimed = false;
            sched::unlock(f);
            return -MOS_EINTR;
        }
    }
    sched::unlock(f);
    int code = t->exit_code;
    // the reaper releases the kernel stack; wait for it before freeing the struct
    while (__atomic_load_n(&t->kstack_base, __ATOMIC_ACQUIRE)) sched::sleep_ms(1);
    sched::release_thread(t);
    if (ucode && copy_to_user((void*)ucode, &code, sizeof code) < 0) return -MOS_EFAULT;
    return 0;
}

// ---- futexes: wait queues hashed by (address space, user address)
static sched::WaitQueue g_futex[64];

static int64_t sys_futex_wait(uint64_t addr, uint64_t val, uint64_t timeout_ms, uint64_t, uint64_t, uint64_t) {
    if (addr & 3) return -MOS_EINVAL;
    uint32_t cur;
    if (copy_from_user(&cur, (void*)addr, 4) < 0) return -MOS_EFAULT;
    proc::Process* p = proc::current();
    uint64_t key = p->as->pml4_phys ^ addr;
    sched::WaitQueue* wq = &g_futex[(addr >> 2) % 64];
    uint64_t f = sched::lock();
    uint32_t now_val;
    if (user_read_u32((volatile uint32_t*)addr, &now_val) < 0) { // unmapped since the check
        sched::unlock(f);
        return -MOS_EFAULT;
    }
    if (now_val != (uint32_t)val) {
        sched::unlock(f);
        return -MOS_EAGAIN;
    }
    sched::current()->futex_key = key;
    int why = 1;
    uint64_t now = kern::uptime_ms(), end = timeout_ms ? restart_deadline(timeout_ms) : 0;
    if (proc::interrupted()) why = 2;
    else if (!timeout_ms || now < end) why = sched::block_locked(wq, timeout_ms ? end - now : 0);
    sched::current()->futex_key = 0;
    sched::unlock(f);
    if (why == 1) return -MOS_ETIMEDOUT;
    if (why == 2) return -MOS_EINTR;
    return 0;
}

static int64_t sys_futex_wake(uint64_t addr, uint64_t count, uint64_t, uint64_t, uint64_t, uint64_t) {
    proc::Process* p = proc::current();
    uint64_t key = p->as->pml4_phys ^ addr;
    sched::WaitQueue* wq = &g_futex[(addr >> 2) % 64];
    int woken = 0;
    uint64_t f = sched::lock();
    list_for_each(n, wq->waiters) {
        if ((uint64_t)woken >= count) break;
        sched::Thread* t = container_of(n, sched::Thread, run_link);
        if (t->futex_key == key) {
            sched::wake_thread_locked(t, 0);
            woken++;
        }
    }
    sched::unlock(f);
    return woken;
}

static int64_t sys_sysinfo(uint64_t uinfo, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    mos_sysinfo si;
    memset(&si, 0, sizeof si);
    si.total_mem = mm::total_pages() * mm::PAGE_SIZE;
    si.free_mem = mm::free_page_count() * mm::PAGE_SIZE;
    si.kernel_heap = mm::heap_stats().used_bytes;
    si.uptime_ms = kern::uptime_ms();
    si.cpus = arch::g_cpu_count;
    si.procs = proc::count();
    char brand[49];
    arch::cpu_brand(si.cpu_vendor, brand);
    memcpy(si.cpu_brand, brand, sizeof si.cpu_brand - 1);
    return copy_to_user((void*)uinfo, &si, sizeof si);
}

static int64_t sys_proc_list(uint64_t ubuf, uint64_t max, uint64_t, uint64_t, uint64_t, uint64_t) {
    if (max > 256) max = 256;
    mos_procinfo* tmp = (mos_procinfo*)mm::kmalloc(max * sizeof(mos_procinfo));
    if (!tmp) return -MOS_ENOMEM;
    int n = proc::list(tmp, (int)max);
    int r = copy_to_user((void*)ubuf, tmp, n * sizeof(mos_procinfo));
    mm::kfree(tmp);
    return r < 0 ? r : n;
}

static int64_t sys_uname(uint64_t ubuf, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    mos_utsname u;
    memset(&u, 0, sizeof u);
    strlcpy(u.sysname, "MOS", sizeof u.sysname);
    strlcpy(u.release, MOS_VERSION, sizeof u.release);
    strlcpy(u.version, "MOS " MOS_VERSION " " __DATE__, sizeof u.version);
    strlcpy(u.machine, arch::NAME, sizeof u.machine);
    return copy_to_user((void*)ubuf, &u, sizeof u);
}

static int64_t sys_debug_log(uint64_t ustr, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    char buf[256];
    int64_t r = strncpy_from_user(buf, (const char*)ustr, sizeof buf);
    if (r < 0) return r;
    kern::kprintf("[user:%d] %s\n", proc::current()->pid, buf);
    return 0;
}

static int64_t sys_getcred(uint64_t ucred, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    const proc::Cred& c = proc::current()->cred;
    mos_cred out{};
    out.uid = c.uid; out.euid = c.euid; out.suid = c.suid;
    out.gid = c.gid; out.egid = c.egid; out.sgid = c.sgid;
    out.ngroups = c.ngroups;
    out.umask = c.umask;
    for (uint32_t i = 0; i < c.ngroups && i < MOS_NGROUPS; i++) out.groups[i] = c.groups[i];
    return copy_to_user((void*)ucred, &out, sizeof out);
}

static int64_t sys_setuid(uint64_t uid, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return proc::sys_setuid((uint32_t)uid);
}
static int64_t sys_setgid(uint64_t gid, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return proc::sys_setgid((uint32_t)gid);
}
static int64_t sys_setgroups(uint64_t n, uint64_t ulist, uint64_t, uint64_t, uint64_t, uint64_t) {
    if (n > MOS_NGROUPS) return -MOS_EINVAL;
    uint32_t list[MOS_NGROUPS];
    if (n && copy_from_user(list, (const void*)ulist, n * sizeof(uint32_t)) < 0) return -MOS_EFAULT;
    return proc::sys_setgroups((uint32_t)n, list);
}
static int64_t sys_capctl(uint64_t op, uint64_t pid, uint64_t arg, uint64_t, uint64_t, uint64_t) {
    return proc::sys_capctl((int)op, (int)pid, arg);
}

static int64_t sys_umask(uint64_t mask, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return proc::sys_umask((uint32_t)mask);
}

void system_halt(bool reboot, uint32_t code) {
    proc::background_stop();         // kpaged writes nothing more
    fs::sync_all();                  // write-back cache and journal checkpoint
    fs::fsx_shutdown();
    dev::devices_shutdown();
    if (reboot) arch::reboot();
    kern::qemu_exit(code);           // test harness
    arch::power_off();
    kern::kprintf("MOS: power off failed; it is now safe to switch the machine off\n");
    arch::halt_forever();
}

void power_button_pressed() {
    kern::kprintf("MOS: power button: shutting down\n");
    proc::send_signal(-1, MOS_SIGTERM, 0);   // everyone but init
    for (int i = 0; i < 20 && proc::count() > 1; i++) sched::sleep_ms(100);
    system_halt(false, 0);
}

// CAP_SYS_BOOT, or a member of group "wheel" (gid 10): the desktop user may shut down
static bool may_halt() {
    const proc::Cred* c = proc::current_cred();
    return proc::capable(c, MOS_CAP_SYS_BOOT) || proc::in_group(c, 10);
}

static int64_t sys_poweroff(uint64_t code, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    if (!may_halt()) return -MOS_EPERM;
    kern::kprintf("MOS: power off requested by pid %d (code %lu)\n", proc::current()->pid, code);
    system_halt(false, (uint32_t)code);
}

static int64_t sys_reboot(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    if (!may_halt()) return -MOS_EPERM;
    kern::kprintf("MOS: reboot requested by pid %d\n", proc::current()->pid);
    system_halt(true, 0);
}

static int64_t sys_swapctl(uint64_t op, uint64_t arg, uint64_t out, uint64_t, uint64_t, uint64_t) {
    return proc::swapctl(op, arg, out);
}

static int64_t sys_set_tls(uint64_t base, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    if (base >= mm::USER_TOP) return -MOS_EINVAL;
    sched::current()->fs_base = base;
    arch::tls_write(base);
    return 0;
}

static int64_t sys_clock_realtime(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    return (int64_t)dev::rtc::now();
}

static int64_t sys_clock_set(uint64_t secs, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) {
    if (!proc::capable(proc::current_cred(), MOS_CAP_SYS_ADMIN)) return -MOS_EPERM;
    if (secs < 86400 || secs >> 40) return -MOS_EINVAL;
    dev::rtc::set(secs);
    return 0;
}

void register_process_syscalls() {
    register_syscall(SYS_CLOCK_REALTIME, sys_clock_realtime);
    register_syscall(SYS_CLOCK_SET, sys_clock_set);
    register_syscall(SYS_SET_TLS, sys_set_tls);
    register_syscall(SYS_EXIT, sys_exit);
    register_syscall(SYS_REBOOT, sys_reboot);
    register_syscall(SYS_SWAPCTL, sys_swapctl);
    register_syscall(SYS_GETPID, sys_getpid);
    register_syscall(SYS_GETPPID, sys_getppid);
    register_syscall(SYS_GETTID, sys_gettid);
    register_syscall(SYS_YIELD, sys_yield);
    register_syscall(SYS_SLEEP_MS, sys_sleep_ms);
    register_syscall(SYS_UPTIME_MS, sys_uptime);
    register_syscall(SYS_SPAWN, sys_spawn);
    register_syscall(SYS_WAITPID, sys_waitpid);
    register_syscall(SYS_KILL, sys_kill);
    register_syscall(SYS_PTRACE, sys_ptrace);
    register_syscall(SYS_SETPGID, sys_setpgid);
    register_syscall(SYS_GETPGID, sys_getpgid);
    register_syscall(SYS_SETSID, sys_setsid);
    register_syscall(SYS_GETSID, sys_getsid);
    register_syscall(SYS_SETITIMER, sys_setitimer);
    register_syscall(SYS_FORK, sys_fork);
    register_syscall(SYS_GETCRED, sys_getcred);
    register_syscall(SYS_SETUID, sys_setuid);
    register_syscall(SYS_SETGID, sys_setgid);
    register_syscall(SYS_SETGROUPS, sys_setgroups);
    register_syscall(SYS_UMASK, sys_umask);
    register_syscall(SYS_CAPCTL, sys_capctl);
    register_syscall(SYS_SET_AFFINITY, sys_set_affinity);
    register_syscall(SYS_GET_AFFINITY, sys_get_affinity);
    register_syscall(SYS_GETCPU, sys_getcpu);
    register_syscall(SYS_GETRANDOM, sys_getrandom);
    register_syscall(SYS_KLOG, sys_klog);
    register_syscall(SYS_EXECVE, sys_execve);
    register_syscall(SYS_SIGACTION, sys_sigaction);
    register_syscall(SYS_SIGPROCMASK, sys_sigprocmask);
    register_syscall(SYS_SIGALTSTACK, sys_sigaltstack);
    register_syscall(SYS_SIGPENDING, sys_sigpending);
    register_syscall(SYS_SIGSUSPEND, sys_sigsuspend);
    register_syscall(SYS_SIGQUEUE, sys_sigqueue);
    register_syscall(SYS_SIGTIMEDWAIT, sys_sigtimedwait);
    register_syscall(SYS_SIGRETURN, sys_sigreturn);
    register_syscall(SYS_MMAP, sys_mmap);
    register_syscall(SYS_MUNMAP, sys_munmap);
    register_syscall(SYS_THREAD_CREATE, sys_thread_create);
    register_syscall(SYS_THREAD_EXIT, sys_thread_exit);
    register_syscall(SYS_THREAD_JOIN, sys_thread_join);
    register_syscall(SYS_FUTEX_WAIT, sys_futex_wait);
    register_syscall(SYS_FUTEX_WAKE, sys_futex_wake);
    register_syscall(SYS_MSYNC, sys_msync);
    register_syscall(SYS_MPROTECT, sys_mprotect);
    register_syscall(SYS_MADVISE, sys_madvise);
    register_syscall(SYS_SYSINFO, sys_sysinfo);
    register_syscall(SYS_PROC_LIST, sys_proc_list);
    register_syscall(SYS_UNAME, sys_uname);
    register_syscall(SYS_DEBUG_LOG, sys_debug_log);
    register_syscall(SYS_POWEROFF, sys_poweroff);
}

void init() {
    static bool registered = false;
    if (!registered) {
        registered = true;
        arch::set_syscall_trap(int80_handler);
        register_process_syscalls();
        register_fs_syscalls();
        register_gui_syscalls();
        register_net_syscalls();
        register_epoll_syscalls();
    }
    arch::syscall_cpu_init(); // this CPU's fast system call entry
}

} // namespace sys
