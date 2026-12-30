#include "proc/process.h"
#include "proc/elf.h"
#include "fs/file.h"
#include "fs/vfs.h"
#include "fs/pcache.h"
#include "fs/flock.h"
#include "drivers/console.h"
#include "ipc/ipc.h"
#include "arch/arch.h"
#include "core/log.h"
#include "core/random.h"
#include "core/new.h"
#include "mos_common.h"


namespace proc {

bool g_aslr = true;

// setuid/setgid images: effective (and saved) ids become the file's owner/group; then the
// capability sets follow the new ids (proc/cred.cpp).
static void apply_setid(Process* p, const mos_stat* st) { cred_exec(&p->cred, st); }

// Randomised layout for a new image.
struct Layout {
    uint64_t stack_top, mmap_base, thread_stacks, image_base;
};
static Layout random_layout() {
    uint64_t r1 = g_aslr ? kern::random64() : 0, r2 = g_aslr ? kern::random64() : 0, r3 = g_aslr ? kern::random64() : 0;
    uint64_t r4 = g_aslr ? kern::random64() : 0;
    return {USER_STACK_TOP - (r1 % ASLR_STACK_PAGES) * mm::PAGE_SIZE,
            USER_MMAP_BASE + (r2 % ASLR_MMAP_PAGES) * mm::PAGE_SIZE,
            USER_THREAD_STACKS + (r3 % ASLR_TSTACK_PAGES) * mm::PAGE_SIZE,
            USER_IMAGE_BASE + (r4 % ASLR_IMAGE_PAGES) * mm::PAGE_SIZE};
}
static void apply_layout(Process* p, const Layout& l) {
    p->stack_top = l.stack_top;
    p->mmap_next = l.mmap_base;
    p->thread_stack_next = l.thread_stacks;
}

static List g_procs;          // protected by the scheduler lock
List& all_locked() { return g_procs; }
static int g_next_pid = 1;
static int g_count;

Process* current() {
    sched::Thread* t = sched::current();
    return t ? t->process : nullptr;
}

Process* find_locked(int pid) {
    list_for_each(n, g_procs) {
        Process* p = container_of(n, Process, all_link);
        if (p->pid == pid) return p;
    }
    return nullptr;
}

int list_pids_locked(int* out, int max) {
    int n = 0;
    list_for_each(nd, g_procs) {
        if (n == max) break;
        out[n++] = container_of(nd, Process, all_link)->pid;
    }
    for (int i = 1; i < n; i++) // the list is in creation order; keep it sorted anyway
        for (int j = i; j > 0 && out[j - 1] > out[j]; j--) {
            int t = out[j];
            out[j] = out[j - 1];
            out[j - 1] = t;
        }
    return n;
}

Process* find(int pid) {
    uint64_t f = sched::lock();
    Process* p = find_locked(pid);
    sched::unlock(f);
    return p;
}

static void free_process(Process* p) {
    mm::kfree(p);
}

static bool page_fault(arch::InterruptFrame* f, uint64_t addr) {
    if (!arch::frame_from_user(f) && addr >= arch::USER_HALF_END) return false; // kernel fault on kernel address
    // The interrupted code ran with interrupts on (always so in user mode): keep them on, so the
    // handler may wait for other CPUs (TLB shootdown) and be preempted like that code.
    bool irq = arch::frame_irqs_on(f);
    if (irq) arch::sti();
    bool ok = handle_user_page_fault(addr, arch::frame_fault_code(f));
    if (irq) arch::cli();
    return ok;
}

void init() {
    g_procs.init();
    arch::page_fault_hook = page_fault;
    signals_init();
}

// Out of memory: kill the process with the most pages (never init) and wait for its memory.
// Returns true when the fault may be retried; false when nothing could be freed or the
// faulting process itself was chosen.
uint64_t g_oom_kills;
static bool wait_gone(int vpid) { // up to 3 s for the process to release its memory
    for (int t = 0; t < 300; t++) {
        uint64_t f = sched::lock();
        Process* v = find_locked(vpid);
        bool gone = !v || v->zombie;
        sched::unlock(f);
        if (gone) return true;
        sched::sleep_ms(10);
    }
    return false;
}

bool oom_recover(Process* me, uint64_t want) {
    if (me && me->killed) return false; // on its way out: needs no memory
    static sched::Mutex lock; // one killer at a time: concurrent faults wait for its result
    sched::MutexGuard g(lock);
    int waits = 0, stuck = 0; // a dying process that did not go away in time is not waited for again
    for (int round = 0; round < 4; round++) {
        if (mm::free_page_count() > mm::user_reserve_pages() + want) return true; // freed meanwhile
        // a process killed earlier (perhaps the last victim, which then left this function at
        // once) is still releasing its memory: wait for it rather than choose another victim
        int dying = 0;
        uint64_t df = sched::lock();
        list_for_each(n, g_procs) {
            Process* p = container_of(n, Process, all_link);
            if (p != me && p->pid > 1 && p->pid != stuck && p->killed && !p->zombie &&
                p->as != mm::kernel_space()) {
                dying = p->pid;
                break;
            }
        }
        sched::unlock(df);
        if (dying && waits < 16) {
            waits++;
            if (wait_gone(dying)) round--; // its memory came back: waiting used up no round
            else stuck = dying;
            continue;
        }
        // drop unmapped page-cache pages, then write pages to swap space
        uint64_t enough = mm::user_reserve_pages() + want, target = enough + 64, fr = mm::free_page_count();
        uint64_t got = fr < target ? fs::pcache_shrink(target - fr) : 0;
        if (got && mm::free_page_count() > enough) return true;
        fr = mm::free_page_count();
        uint64_t out = fr < target ? swap_reclaim(target - fr) : 0;
        if (out && mm::free_page_count() > enough) return true;
        // Reclaim made progress but other allocations (another CPU, a process filling memory)
        // took it: try again before killing anything. Kill only after a round that freed nothing.
        if ((got || out) && round < 3) continue;
        Process* victim = nullptr;
        uint64_t most = 0;
        uint64_t f = sched::lock();
        list_for_each(n, g_procs) {
            Process* p = container_of(n, Process, all_link);
            if (p->pid <= 1 || p->zombie || p->killed || p->as == mm::kernel_space()) continue;
            uint64_t pages = mm::count_user_pages(p->as) + swapped_pages(p->as); // killing frees both
            if (pages > most || (pages == most && victim && p->pid > victim->pid)) {
                most = pages;
                victim = p;
            }
        }
        if (!victim) {
            sched::unlock(f);
            return false;
        }
        int vpid = victim->pid;
        char name[32];
        strlcpy(name, victim->name, sizeof name);
        victim->term_signal = MOS_SIGKILL;
        kill_locked(victim, 128 + MOS_SIGKILL);
        sched::unlock(f);
        g_oom_kills++;
        uint64_t st = 0, su = 0;
        swap_stats(&st, &su);
        kern::kprintf("[oom] out of memory: killed pid %d (%s), %lu KiB (free %lu KiB, round %d; pid %d wanted %lu KiB;"
                      " reclaimed %lu cache + %lu swap pages, swap %lu of %lu used)\n",
                      vpid, name, most * 4, mm::free_page_count() * 4, round, me ? me->pid : 0, want * 4, got, out,
                      su, st);
        if (victim == me) return false;
        wait_gone(vpid); // its memory is freed when its last thread has left (it becomes a zombie)
    }
    return mm::free_page_count() > mm::user_reserve_pages();
}

static bool may_sleep() { return arch::irqs_enabled(); }

bool resolve_cow(Process* p, uint64_t addr) {
    if (!vma_write_ok(p, addr)) return false; // mprotect took write access away
    uint64_t old = 0;
    while (!mm::cow_fault(p->as, addr, &old)) {
        uint64_t fl = 0;
        // still a copy-on-write page: the copy found no memory
        if (!mm::translate(p->as, addr, &fl) || !(fl & mm::PTE_COW) || !may_sleep() || !oom_recover(p)) return false;
    }
    if (old) {
        // Other threads' CPUs may still read the old frame through stale read-only entries:
        // flush them before our share of it is dropped (another owner may free it next).
        if (p->live_threads > 1 && arch::irqs_enabled()) arch::tlb_shootdown();
        mm::free_page(old);
    }
    return true;
}

bool handle_user_page_fault(uint64_t addr, uint64_t err) {
    Process* p = current();
    if (!p) return false;
    if (err & arch::PF_PRESENT) { // write to a present page (or an access-flag fault on ARM)
        if ((err & arch::PF_WRITE) && resolve_cow(p, addr)) return true;
        // The entry may have changed since the fault: another CPU wrote the page to swap space
        // (after aging cleared its access flag, say). A page no longer present is handled as a
        // not-present fault below; one still present was refused for good.
        if (mm::translate(p->as, addr)) return false;
    }
    // written to swap space: read it back (a write then retried may take the copy-on-write fault)
    if (int r = swap_in(p, addr)) return r > 0;
    if (addr >= USER_MMAP_BASE && addr < USER_THREAD_STACKS) {
        int r = vma_fault(p, addr, err & arch::PF_WRITE); // first touch of an mmap page
        if (r) return r > 0;
    }
    if (addr >= p->stack_top - USER_STACK_SIZE && addr < p->stack_top) {
        // map_user_range checks and maps under the page-table lock: two threads faulting on
        // the same page get one frame
        while (!mm::map_user_range(p->as, mm::align_down(addr, mm::PAGE_SIZE), mm::PAGE_SIZE,
                                   mm::PTE_WRITE | mm::PTE_NX))
            if (!may_sleep() || !oom_recover(p)) return false;
        return true;
    }
    return false;
}

// Build argc/argv/envp on the new process's stack. Returns initial rsp.
static uint64_t setup_stack(mm::AddressSpace* as, const char* const* argv, const char* const* envp,
                            const ElfInfo& info, uint64_t top) {
    if (!mm::map_user_range(as, top - USER_STACK_INITIAL, USER_STACK_INITIAL, mm::PTE_WRITE | mm::PTE_NX))
        return 0;
    int argc = 0, envc = 0;
    while (argv && argv[argc]) argc++;
    while (envp && envp[envc]) envc++;
    if (argc > 256 || envc > 256) return 0;
    uint64_t sp = top;
    uint64_t argv_ptrs[257], env_ptrs[257];
    for (int i = envc - 1; i >= 0; i--) {
        size_t n = strlen(envp[i]) + 1;
        sp -= n;
        copy_to_space(as, sp, envp[i], n);
        env_ptrs[i] = sp;
    }
    for (int i = argc - 1; i >= 0; i--) {
        size_t n = strlen(argv[i]) + 1;
        sp -= n;
        copy_to_space(as, sp, argv[i], n);
        argv_ptrs[i] = sp;
    }
    // copy of the program headers (for TLS discovery by libc)
    size_t phsize = (size_t)info.phnum * info.phentsize;
    sp = (sp - phsize) & ~15ull;
    copy_to_space(as, sp, info.phdrs, phsize);
    uint64_t phdr_va = sp;
    if (top - sp > USER_STACK_INITIAL / 2) return 0;
    sp &= ~15ull;
    // [argc][argv...][0][envp...][0][auxv pairs...][AT_NULL 0], in words of the user pointer size
    // (the kernel's: 32 bits on ARMv7)
    using uword = uintptr_t;
    constexpr size_t W = sizeof(uword);
    uword auxv[] = {MOS_AT_PHDR, (uword)phdr_va, MOS_AT_PHENT, (uword)info.phentsize, MOS_AT_PHNUM, (uword)info.phnum,
                    MOS_AT_PAGESZ, 4096, MOS_AT_ENTRY, (uword)info.entry, MOS_AT_BASE, (uword)info.bias, MOS_AT_NULL, 0};
    size_t words = 1 + argc + 1 + envc + 1 + sizeof(auxv) / W;
    sp -= words * W;
    sp &= ~15ull;
    uint64_t w = sp;
    uword v = (uword)argc;
    copy_to_space(as, w, &v, W); w += W;
    for (int i = 0; i < argc; i++, w += W) { v = (uword)argv_ptrs[i]; copy_to_space(as, w, &v, W); }
    v = 0;
    copy_to_space(as, w, &v, W); w += W;
    for (int i = 0; i < envc; i++, w += W) { v = (uword)env_ptrs[i]; copy_to_space(as, w, &v, W); }
    v = 0;
    copy_to_space(as, w, &v, W); w += W;
    copy_to_space(as, w, auxv, sizeof auxv);
    return sp;
}

int spawn_image(const char* name, const uint8_t* elf, size_t len, const SpawnArgs& args) {
    void* mem = mm::kcalloc(1, sizeof(Process));
    if (!mem) return -MOS_ENOMEM;
    Process* p = new (mem) Process();
    p->threads.init();
    strlcpy(p->name, name, sizeof p->name);
    p->as = mm::create_address_space();
    if (!p->as) {
        free_process(p);
        return -MOS_ENOMEM;
    }
    ElfInfo info;
    Layout layout = random_layout();
    apply_layout(p, layout);
    int r = elf_load(p->as, elf, len, &info, layout.image_base);
    uint64_t rsp = r == 0 ? setup_stack(p->as, args.argv, args.envp, info, p->stack_top) : 0;
    if (r == 0 && !rsp) r = -MOS_E2BIG;
    if (r < 0) {
        mm::destroy_address_space(p->as);
        free_process(p);
        return r;
    }
    p->image_end = info.image_end;
    p->image_bias = info.bias;
    p->ppid = args.ppid;
    p->detached = args.detach;
    Process* parent = args.ppid ? find(args.ppid) : nullptr;
    strlcpy(p->cwd, parent ? parent->cwd : "/", sizeof p->cwd);
    if (parent) p->cred = parent->cred;      // spawned processes inherit the credentials
    else cred_init_root(&p->cred);           // kernel-started processes run as root
    apply_setid(p, args.image);
    for (int i = 0; i < 3; i++) {
        fs::File* f = args.stdio[i];
        if (f) fs::file_ref(f);
        else if (parent) f = fd_get(parent, i);
        if (!f) f = dev::console::open();
        p->fds[i] = f;
    }
    if ((args.flags & MOS_SPAWN_INHERIT) && parent) {
        // as exec would keep them: the same open files at the same numbers (a make job server)
        sched::MutexGuard g(parent->fd_lock);
        for (int i = 3; i < MAX_FDS; i++)
            if (parent->fds[i] && !(parent->fd_cloexec >> i & 1)) {
                p->fds[i] = parent->fds[i];
                fs::file_ref(p->fds[i]);
            }
    }
    sched::Thread* t = sched::create_user_thread(p, name, info.entry, rsp, 0);
    if (!t) {
        for (int i = 0; i < MAX_FDS; i++)
            if (p->fds[i]) fs::file_unref(p->fds[i]);
        mm::destroy_address_space(p->as);
        free_process(p);
        return -MOS_ENOMEM;
    }
    uint64_t f = sched::lock();
    p->pid = g_next_pid++;
    p->pgid = parent ? parent->pgid : p->pid;
    p->sid = parent ? parent->sid : p->pid;
    if (args.flags & MOS_SPAWN_SETSID) {
        p->sid = p->pgid = p->pid;
        if (args.flags & MOS_SPAWN_CTTY) dev::console::acquire_locked(p->fds[0], p->sid, p->pgid);
    } else if (args.flags & MOS_SPAWN_PGROUP) {
        p->pgid = args.pgid && group_in_session_locked(args.pgid, p->sid) ? args.pgid : p->pid;
        if (args.flags & MOS_SPAWN_FOREGROUND) dev::console::hand_over_locked(p->sid, parent ? parent->pgid : 0, p->pgid);
    }
    p->threads.push_back(&t->proc_link);
    p->live_threads = 1;
    g_procs.push_back(&p->all_link);
    g_count++;
    int pid = p->pid;
    sched::unlock(f);
    sched::start(t);
    return pid;
}

// "#!interpreter [argument]" on the first line of an executable file (at most 255 bytes): the
// program run is the interpreter, its arguments the optional one (the rest of the line, blanks
// around it removed), the script's path and the script's own arguments after argv[0]. Returns
// the new argv (one kmalloc'd block, interpreter first) or null: *err is 0 when the file is
// not a script.
static char** script_argv(const char* path, const uint8_t* data, size_t len, const char* const* argv,
                          int* err) {
    *err = 0;
    if (len < 2 || data[0] != '#' || data[1] != '!') return nullptr;
    size_t e = 2;
    while (e < len && data[e] != '\n' && e < 256) e++;
    if (e >= 256) {
        *err = -MOS_ENOEXEC;
        return nullptr;
    }
    char line[256];
    memcpy(line, data + 2, e - 2);
    line[e - 2] = 0;
    for (size_t n = e - 2; n && (line[n - 1] == ' ' || line[n - 1] == '\t' || line[n - 1] == '\r'); n--)
        line[n - 1] = 0;
    char* s = line;
    while (*s == ' ' || *s == '\t') s++;
    char* ip = s;
    while (*s && *s != ' ' && *s != '\t') s++;
    if (s == ip) {
        *err = -MOS_ENOEXEC;
        return nullptr;
    }
    char* arg = nullptr;
    if (*s) {
        *s++ = 0;
        while (*s == ' ' || *s == '\t') s++;
        if (*s) arg = s;
    }
    int n = 0;
    if (argv)
        while (argv[n]) n++;
    int cnt = 2 + (arg ? 1 : 0) + (n > 1 ? n - 1 : 0);
    size_t strs = strlen(ip) + 1 + (arg ? strlen(arg) + 1 : 0) + strlen(path) + 1;
    char** v = (char**)mm::kmalloc((cnt + 1) * sizeof(char*) + strs);
    if (!v) {
        *err = -MOS_ENOMEM;
        return nullptr;
    }
    char* buf = (char*)(v + cnt + 1);
    int k = 0;
    auto put = [&](const char* x) {
        size_t l = strlen(x) + 1;
        memcpy(buf, x, l);
        v[k++] = buf;
        buf += l;
    };
    put(ip);
    if (arg) put(arg);
    put(path);
    for (int i = 1; i < n; i++) v[k++] = (char*)argv[i];
    v[k] = nullptr;
    return v;
}

static const int SCRIPT_DEPTH = 4; // an interpreter may itself be a script, this deep

static int spawn_path_depth(const char* path, const SpawnArgs& args, int depth) {
    uint8_t* data = nullptr;
    size_t len = 0;
    mos_stat st;
    int r = fs::read_exec_file(path, &data, &len, &st); // execute permission, not read
    SpawnArgs a2 = args;
    a2.image = &st;
    if (r < 0) return r;
    int err;
    if (char** sv = script_argv(path, data, len, args.argv, &err)) {
        mm::kfree(data);
        // the interpreter runs with its own owner and mode: a setuid script gains nothing
        SpawnArgs a3 = args;
        a3.argv = sv;
        r = depth < SCRIPT_DEPTH ? spawn_path_depth(sv[0], a3, depth + 1) : -MOS_ENOEXEC;
        mm::kfree(sv);
        return r;
    } else if (err) {
        mm::kfree(data);
        return err;
    }
    const char* base = strrchr(path, '/');
    base = base ? base + 1 : path;
    r = spawn_image(base, data, len, a2);
    mm::kfree(data);
    return r;
}

int spawn_path(const char* path, const SpawnArgs& args) { return spawn_path_depth(path, args, 0); }

void on_thread_exit(sched::Thread* t) {
    Process* p = t->process;
    uint64_t f = sched::lock();
    p->threads.remove(&t->proc_link);
    p->cpu_ticks += t->cpu_ticks;
    bool last = --p->live_threads == 0;
    if (!p->killed && last) p->exit_code = t->exit_code;
    if (p->exec_busy) sched::wake_all_locked(&p->exec_wq);
    sched::unlock(f);
    if (!last) return;

    f = sched::lock();
    p->alarm_at = 0;
    if (p->sid == p->pid) { // session leader: the terminal hangs up, stopped jobs are released
        dev::console::session_ended_locked(p->sid);
        session_ended_locked(p->sid);
    }
    sched::unlock(f);
    filemap_release_all(p); // shared file pages go back to their files while the space lives
    vma_release_all(p);
    fs::locks_process_exit(p->pid);
    for (int i = 0; i < MAX_FDS; i++) {
        if (p->fds[i]) {
            fs::file_unref(p->fds[i]);
            p->fds[i] = nullptr;
        }
    }
    ipc::on_process_exit(p, true); // ports, shared memory, display/input ownership
    trace_wait_access(p);           // a tracer reading our memory finishes first
    mm::switch_space(mm::kernel_space());
    mm::AddressSpace* as = p->as;
    f = sched::lock();
    p->as = mm::kernel_space(); // nothing of this process runs any more
    sched::unlock(f);
    swap_barrier(); // a page-out of this address space finishes first
    mm::destroy_address_space(as);
    fs::pcache_prune(); // pages only this process mapped

    f = sched::lock();
    p->zombie = true;
    trace_exit_locked(p);
    // orphan our children
    list_for_each(n, g_procs) {
        Process* c = container_of(n, Process, all_link);
        if (c->ppid == p->pid) {
            c->ppid = 0;
            c->detached = true;
            if (c->stopped && group_orphaned_locked(c->pgid)) { // nobody is left to continue it
                signal_group_locked(c->pgid, MOS_SIGHUP);
                signal_group_locked(c->pgid, MOS_SIGCONT);
            }
        }
    }
    // free orphaned zombies
    list_for_each(n2, g_procs) {
        Process* c = container_of(n2, Process, all_link);
        if (c->zombie && c->detached && c != p) {
            g_procs.remove(&c->all_link);
            g_count--;
            free_process(c);
        }
    }
    Process* parent = p->ppid ? find_locked(p->ppid) : nullptr;
    bool free_now = p->detached || (p->ppid != 0 && !parent); // ppid 0: kernel waits
    if (parent) {
        sched::wake_all_locked(&parent->child_wq);
        mos_siginfo info{};
        info.si_signo = MOS_SIGCHLD;
        info.si_code = MOS_SI_KERNEL;
        info.si_pid = p->pid;
        info.si_status = p->term_signal ? p->term_signal : MOS_WSTATUS_EXIT(p->exit_code);
        post_signal_locked(parent, MOS_SIGCHLD, &info);
    }
    if (free_now) {
        g_procs.remove(&p->all_link);
        g_count--;
    }
    t->process = nullptr;
    t->user = true; // still save FPU state on the final switch (harmless)
    int exited_pid = p->pid; // before the unlock: the parent may reap and free p at once
    sched::unlock(f);
    if (free_now) free_process(p);
    ipc::notify_exit(exited_pid); // e.g. the compositor drops the windows of a dead client
}

void kill_locked(Process* p, int code) {
    if (p->zombie) return;
    if (!p->killed) p->exit_code = code;
    p->killed = true;
    list_for_each(n, p->threads) {
        sched::Thread* t = container_of(n, sched::Thread, proc_link);
        sched::wake_thread_locked(t, 2);
    }
}

[[noreturn]] void exit_process(int code) {
    Process* p = current();
    uint64_t f = sched::lock();
    if (!p->killed) p->exit_code = code;
    kill_locked(p, code);
    sched::unlock(f);
    sched::exit_current(code);
}

int kill(int pid) {
    uint64_t f = sched::lock();
    Process* p = find_locked(pid);
    if (!p || p->zombie) {
        sched::unlock(f);
        return -MOS_ESRCH;
    }
    if (!p->killed) p->term_signal = MOS_SIGKILL;
    kill_locked(p, 128 + MOS_SIGKILL);
    sched::unlock(f);
    return 0;
}

int fork(arch::InterruptFrame* frame) {
    Process* p = current();
    sched::Thread* t = sched::current();
    void* mem = mm::kcalloc(1, sizeof(Process));
    if (!mem) return -MOS_ENOMEM;
    Process* c = new (mem) Process();
    c->threads.init();
    strlcpy(c->name, p->name, sizeof c->name);
    strlcpy(c->cwd, p->cwd, sizeof c->cwd);
    c->image_end = p->image_end;
    c->image_bias = p->image_bias;
    c->mmap_next = p->mmap_next;
    c->thread_stack_next = p->thread_stack_next;
    c->stack_top = p->stack_top;            // same layout as the parent (copy of its memory)
    c->ppid = p->pid;
    c->cred = p->cred;
    {
        sched::MutexGuard g(p->fd_lock);
        c->fd_cloexec = p->fd_cloexec;
        for (int i = 0; i < MAX_FDS; i++) {
            c->fds[i] = p->fds[i];
            if (c->fds[i]) fs::file_ref(c->fds[i]);
        }
    }
    uint64_t f = sched::lock();
    memcpy(c->sigact, p->sigact, sizeof c->sigact); // dispositions inherited, pending signals not
    sched::unlock(f);
    // shared file pages stay shared (PTE_PCACHE) and the child writes back what it changes;
    // write the parent's changes back first, which also covers files without a page cache
    // (the child gets a private copy of those)
    filemap_sync(p, 0, USER_THREAD_STACKS);
    // the regions first: a page a thread fills meanwhile is either copied or filled again
    c->as = vma_copy(c, p) == 0 && filemap_copy(c, p) == 0 ? mm::clone_address_space(p->as) : nullptr;
    sched::Thread* ct = nullptr;
    if (c->as) {
        // the parent's writable pages just became read-only: drop stale TLB entries
        arch::flush_tlb_local();
        if (p->live_threads > 1) arch::tlb_shootdown();
        alignas(16) uint8_t fx[arch::FPU_STATE_SIZE];
        arch::fpu_save(fx);
        arch::InterruptFrame cf = *frame;
        arch::frame_set_ret(&cf, 0); // fork() returns 0 in the child
        ct = sched::create_user_thread_from(c, t->name, cf, fx, arch::tls_read());
    }
    if (!ct) {
        for (int i = 0; i < MAX_FDS; i++)
            if (c->fds[i]) fs::file_unref(c->fds[i]);
        if (c->as) mm::destroy_address_space(c->as);
        filemap_discard(c);
        vma_release_all(c);
        fs::pcache_prune();
        free_process(c);
        return -MOS_ENOMEM;
    }
    ct->sig_blocked = t->sig_blocked;
    ct->altstack_base = t->altstack_base;   // the copied address space has the same stack
    ct->altstack_size = t->altstack_size;
    f = sched::lock();
    c->pid = g_next_pid++;
    c->pgid = p->pgid;
    c->sid = p->sid;
    c->threads.push_back(&ct->proc_link);
    c->live_threads = 1;
    g_procs.push_back(&c->all_link);
    g_count++;
    int pid = c->pid;
    sched::unlock(f);
    sched::start(ct);
    return pid;
}

// Make the calling thread the only one of its process (execve). The others are marked to exit
// and woken; each terminates at its next kernel exit or tick in user mode. Fails (-EINTR) if
// the process is killed meanwhile, or another thread is already doing the same.
static int become_single_threaded() {
    Process* p = current();
    sched::Thread* me = sched::current();
    uint64_t f = sched::lock();
    if (p->exec_busy || me->exit_requested || p->killed) {
        sched::unlock(f);
        return -MOS_EINTR;
    }
    if (p->live_threads > 1) {
        p->exec_busy = true;
        list_for_each(n, p->threads) {
            sched::Thread* t = container_of(n, sched::Thread, proc_link);
            if (t == me) continue;
            t->exit_requested = true;
            if (!t->join_claimed) t->detached = true; // nobody will join it now
            sched::wake_thread_locked(t, 2);
        }
        while (p->live_threads > 1 && !p->killed) sched::block_locked(&p->exec_wq);
        p->exec_busy = false;
    }
    bool killed = p->killed;
    sched::unlock(f);
    return killed ? -MOS_EINTR : 0;
}

static int exec_depth(const char* path, const char* const* argv, const char* const* envp,
                      arch::InterruptFrame* frame, int depth);

int exec(const char* path, const char* const* argv, const char* const* envp, arch::InterruptFrame* frame) {
    return exec_depth(path, argv, envp, frame, 0);
}

static int exec_depth(const char* path, const char* const* argv, const char* const* envp,
                      arch::InterruptFrame* frame, int depth) {
    Process* p = current();
    uint8_t* data = nullptr;
    size_t len = 0;
    mos_stat st;
    int r = fs::read_exec_file(path, &data, &len, &st);
    if (r < 0) return r;
    int err;
    if (char** sv = script_argv(path, data, len, argv, &err)) { // #!: exec the interpreter
        mm::kfree(data);
        r = depth < SCRIPT_DEPTH ? exec_depth(sv[0], sv, envp, frame, depth + 1) : -MOS_ENOEXEC;
        mm::kfree(sv); // still here: the exec failed, or it succeeded and copied sv first
        return r;
    } else if (err) {
        mm::kfree(data);
        return err;
    }
    mm::AddressSpace* as = mm::create_address_space();
    if (!as) {
        mm::kfree(data);
        return -MOS_ENOMEM;
    }
    ElfInfo info;
    Layout layout = random_layout();        // a fresh layout for the new image
    r = elf_load(as, data, len, &info, layout.image_base);
    uint64_t rsp = r == 0 ? setup_stack(as, argv, envp, info, layout.stack_top) : 0;
    mm::kfree(data);
    if (r == 0 && !rsp) r = -MOS_E2BIG;
    if (r == 0) r = become_single_threaded();
    if (r < 0) { // the old image is untouched
        mm::destroy_address_space(as);
        return r;
    }
    // point of no return
    filemap_release_all(p);
    vma_release_all(p);
    for (int i = 0; i < MAX_FDS; i++)
        if (p->fd_cloexec >> i & 1) fd_close(p, i);
    ipc::on_process_exit(p, false); // shared mappings belong to the old image
    mm::AddressSpace* old = p->as;
    uint64_t f = sched::lock();
    p->as = as;
    sched::unlock(f);
    mm::switch_space(as);
    trace_wait_access(p);
    swap_barrier();
    mm::destroy_address_space(old);
    fs::pcache_prune();
    const char* base = strrchr(path, '/');
    strlcpy(p->name, base ? base + 1 : path, sizeof p->name);
    p->image_end = info.image_end;
    p->image_bias = info.bias;
    apply_layout(p, layout);
    apply_setid(p, traced_by_unprivileged(p) ? nullptr : &st); // a debugger must not gain privileges
    f = sched::lock();
    for (int s = 1; s < MOS_NSIG; s++) // caught signals revert to the default, ignored stay ignored
        if (p->sigact[s].handler > MOS_SIG_IGN) memset(&p->sigact[s], 0, sizeof(mos_sigaction));
    sched::current()->altstack_size = 0;   // the old image's alternate stack is gone
    memset(p->watch, 0, sizeof p->watch);  // watchpoints were on the old image's addresses
    p->watch_on = false;
    sched::current()->watch_step = false;
    sched::unlock(f);
    sched::reload_debug();
    arch::frame_init_user(frame, info.entry, rsp, 0);
    arch::tls_write(0);
    sched::current()->fs_base = 0;
    sched::current()->trace_exec = p->tracer != 0; // traced: stop with SIGTRAP at the entry point
    sched::fpu_reset();
    return 0;
}

int wait(int pid, int* status, int flags, int* wstatus) {
    Process* me = current();
    int mypid = me ? me->pid : 0;
    uint64_t f = sched::lock();
    for (;;) {
        bool have_child = false;
        Process* found = nullptr;
        list_for_each(n, g_procs) {
            Process* c = container_of(n, Process, all_link);
            bool child = c->ppid == mypid && !c->detached;
            bool tracee = me && c->tracer == mypid; // the tracer waits for its tracees too
            if (!child && !tracee) continue;
            if (pid > 0 && c->pid != pid) continue;
            if (pid == 0 && c->pgid != (me ? me->pgid : 0)) continue;
            if (pid < -1 && c->pgid != -pid) continue;
            if (c->zombie && !child) {   // a tracee of ours exited; its parent reaps it
                if (!c->report_trace_exit) continue;
                c->report_trace_exit = false;
                c->tracer = 0;
                int r = c->pid, ws = c->term_signal ? c->term_signal : MOS_WSTATUS_EXIT(c->exit_code);
                sched::unlock(f);
                if (status) *status = c->exit_code;
                if (wstatus) *wstatus = ws;
                return r;
            }
            have_child = true;
            if (c->zombie) { found = c; break; }
            int ws = 0;
            if (tracee && c->report_trace) {
                c->report_trace = false;
                ws = MOS_WSTATUS_STOP(c->trace_sig);
            } else if ((flags & MOS_WUNTRACED || tracee) && c->report_stop) {
                c->report_stop = false;
                ws = MOS_WSTATUS_STOP(c->stop_signal);
            } else if ((flags & MOS_WCONTINUED) && c->report_cont) {
                c->report_cont = false;
                ws = MOS_WSTATUS_CONT;
            }
            if (ws) {
                int r = c->pid;
                sched::unlock(f);
                if (wstatus) *wstatus = ws;
                return r;
            }
        }
        if (found) {
            g_procs.remove(&found->all_link);
            g_count--;
            sched::unlock(f);
            int r = found->pid;
            if (status) *status = found->exit_code;
            if (wstatus) *wstatus = found->term_signal ? found->term_signal : MOS_WSTATUS_EXIT(found->exit_code);
            free_process(found);
            return r;
        }
        if (!have_child) { sched::unlock(f); return -MOS_ECHILD; }
        if (flags & MOS_WNOHANG) { sched::unlock(f); return 0; }
        if (!me) { // kernel thread waiting: poll
            sched::unlock(f);
            sched::sleep_ms(5);
            f = sched::lock();
            continue;
        }
        sched::block_locked(&me->child_wq);
        if (interrupted()) { sched::unlock(f); return -MOS_EINTR; }
    }
}

int fd_alloc(Process* p, fs::File* f, int min_fd, bool cloexec) {
    sched::MutexGuard g(p->fd_lock);
    for (int i = min_fd; i < MAX_FDS; i++) {
        if (!p->fds[i]) {
            p->fds[i] = f;
            if (cloexec) p->fd_cloexec |= 1ull << i;
            else p->fd_cloexec &= ~(1ull << i);
            return i;
        }
    }
    return -MOS_EMFILE;
}

fs::File* fd_get(Process* p, int fd) {
    if (fd < 0 || fd >= MAX_FDS) return nullptr;
    sched::MutexGuard g(p->fd_lock);
    fs::File* f = p->fds[fd];
    if (f) fs::file_ref(f);
    return f;
}

int fd_close(Process* p, int fd) {
    if (fd < 0 || fd >= MAX_FDS) return -MOS_EBADF;
    fs::File* f;
    {
        sched::MutexGuard g(p->fd_lock);
        f = p->fds[fd];
        p->fds[fd] = nullptr;
        p->fd_cloexec &= ~(1ull << fd);
    }
    if (!f) return -MOS_EBADF;
    fs::locks_file_closed(p->pid, f);
    fs::file_unref(f);
    return 0;
}

static void fill_info_locked(Process* p, mos_procinfo& i) {
    memset(&i, 0, sizeof i);
    i.pid = p->pid;
    i.ppid = p->ppid;
    i.threads = p->live_threads;
    i.state = p->zombie ? 1 : p->stopped ? 2 : 0;
    i.cpu_ticks = p->cpu_ticks;
    list_for_each(tn, p->threads) i.cpu_ticks += container_of(tn, sched::Thread, proc_link)->cpu_ticks;
    strlcpy(i.name, p->name, sizeof i.name);
    // the space cannot be torn down while the scheduler lock is held (exit and exec swap
    // p->as under it first); its own lock nests inside the scheduler lock
    i.mem_pages = p->zombie ? 0 : mm::count_user_pages(p->as);
}

bool snapshot(int pid, Snapshot* out) {
    memset(out, 0, sizeof *out);
    uint64_t f = sched::lock();
    Process* p = find_locked(pid);
    if (!p) {
        sched::unlock(f);
        return false;
    }
    fill_info_locked(p, out->info);
    out->pgid = p->pgid;
    out->sid = p->sid;
    out->cred = p->cred;
    strlcpy(out->cwd, p->cwd, sizeof out->cwd);
    for (int i = 0; i < MAX_FDS; i++)
        if (p->fds[i]) out->fds++;
    out->sig_pending = p->sig_pending;
    if (!p->threads.empty()) out->sig_blocked = container_of(p->threads.head.next, sched::Thread, proc_link)->sig_blocked;
    out->exit_code = p->exit_code;
    sched::unlock(f);
    return true;
}

namespace {
constexpr int MAPS_VMAS = 128;
struct MapsCtx {
    char* buf;
    size_t len, cap;
    uint64_t start, end, flags; // the run of present pages being built (end 0: none)
    uint64_t stack_lo, image_end;
    VmaInfo* vmas;              // the mmap regions, with their present pages counted
    uint64_t* resident;
    int nvmas, next_vma;        // regions printed so far
};
void maps_flush(MapsCtx* c) {
    if (!c->end || c->len + 96 > c->cap) return;
    const char* what = "";
    if (c->start >= c->stack_lo && c->start < USER_STACK_TOP) what = "[stack]";
    else if (c->start >= USER_THREAD_STACKS && c->start < USER_STACK_TOP - USER_STACK_SIZE - (ASLR_STACK_PAGES * mm::PAGE_SIZE)) what = "[thread stack]";
    else if (c->end <= c->image_end) what = "[image]";
    else if (c->start >= USER_MMAP_BASE) what = "[mmap]";
    c->len += kern::ksnprintf(c->buf + c->len, c->cap - c->len, "%012lx-%012lx %c%c%c%c %6lu %s\n", c->start, c->end,
                        'r', c->flags & mm::PTE_WRITE ? 'w' : '-', c->flags & mm::PTE_NX ? '-' : 'x',
                        c->flags & (mm::PTE_SHARED | mm::PTE_PCACHE) ? 's' : c->flags & mm::PTE_COW ? 'c' : 'p',
                        (c->end - c->start) / mm::PAGE_SIZE, what);
    c->end = 0;
}
// An mmap region: its size in pages, then how many of them are present (filled).
void maps_region(MapsCtx* c, int i) {
    const VmaInfo& v = c->vmas[i];
    if (c->len + 112 > c->cap) return;
    c->len += kern::ksnprintf(c->buf + c->len, c->cap - c->len, "%012lx-%012lx %c%c%c%c %6lu %s %lu present\n", v.va,
                        v.va + v.len, 'r', v.flags & mm::PTE_WRITE ? 'w' : '-', v.flags & mm::PTE_NX ? '-' : 'x',
                        v.shared ? 's' : 'p', v.len / mm::PAGE_SIZE, v.file ? "[mmap file]" : "[mmap]",
                        c->resident[i]);
}
int maps_region_of(MapsCtx* c, uint64_t va) {
    for (int i = 0; i < c->nvmas && c->vmas[i].va <= va; i++)
        if (va < c->vmas[i].va + c->vmas[i].len) return i;
    return -1;
}
} // namespace

int64_t maps_text(int pid, char** out) {
    MapsCtx c{};
    c.cap = 16384;
    c.buf = (char*)mm::kmalloc(c.cap);
    c.vmas = (VmaInfo*)mm::kmalloc(MAPS_VMAS * sizeof(VmaInfo));
    c.resident = (uint64_t*)mm::kcalloc(MAPS_VMAS, sizeof(uint64_t));
    if (!c.buf || !c.vmas || !c.resident) {
        mm::kfree(c.buf);
        mm::kfree(c.vmas);
        mm::kfree(c.resident);
        return -MOS_ENOMEM;
    }
    uint64_t f = sched::lock();
    Process* p = find_locked(pid);
    if (!p) {
        sched::unlock(f);
        mm::kfree(c.buf);
        mm::kfree(c.vmas);
        mm::kfree(c.resident);
        return -MOS_ENOENT;
    }
    c.stack_lo = p->stack_top - USER_STACK_SIZE;
    c.image_end = p->image_end;
    if (!p->zombie) {
        c.nvmas = vma_list(p, c.vmas, MAPS_VMAS);
        // first count the present pages of each region, then print in address order
        mm::walk_user_pages(p->as, [](void* ctx, uint64_t va, uint64_t) {
            MapsCtx* c = (MapsCtx*)ctx;
            int i = maps_region_of(c, va);
            if (i >= 0) c->resident[i]++;
        }, &c);
        mm::walk_user_pages(p->as, [](void* ctx, uint64_t va, uint64_t pte) {
            MapsCtx* c = (MapsCtx*)ctx;
            while (c->next_vma < c->nvmas && c->vmas[c->next_vma].va <= va) {
                maps_flush(c);
                maps_region(c, c->next_vma++);
            }
            if (maps_region_of(c, va) >= 0) return; // printed with its region
            uint64_t fl = pte & (mm::PTE_WRITE | mm::PTE_NX | mm::PTE_SHARED | mm::PTE_PCACHE | mm::PTE_COW);
            if (c->end == va && c->flags == fl) {
                c->end += mm::PAGE_SIZE;
                return;
            }
            maps_flush(c);
            c->start = va;
            c->end = va + mm::PAGE_SIZE;
            c->flags = fl;
        }, &c);
        maps_flush(&c);
        while (c.next_vma < c.nvmas) maps_region(&c, c.next_vma++);
    }
    sched::unlock(f);
    mm::kfree(c.vmas);
    mm::kfree(c.resident);
    *out = c.buf;
    return (int64_t)c.len;
}

int list(mos_procinfo* out, int max) {
    uint64_t f = sched::lock();
    int n = 0;
    list_for_each(node, g_procs) {
        if (n >= max) break;
        Process* p = container_of(node, Process, all_link);
        fill_info_locked(p, out[n++]);
    }
    sched::unlock(f);
    return n;
}

int count() { return g_count; }

} // namespace proc
