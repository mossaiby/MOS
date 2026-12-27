// /proc: system and process information as text files, generated when a file is opened
// (a reader sees one consistent snapshot however it splits its reads).
//
//   /proc/meminfo  cpuinfo  uptime  version  mounts  stat  swaps
//   /proc/<pid>/status  maps          /proc/self = the caller's directory
#include "fs/vfs.h"
#include "fs/file.h"
#include "fs/pcache.h"
#include "proc/process.h"
#include "syscall/syscall.h"
#include "mm/mm.h"
#include "core/log.h"
#include "core/time.h"
#include "core/version.h"
#include "arch/arch.h"
#include "mos_common.h"

namespace fs {

namespace {

enum Node { N_ROOT, N_MEMINFO, N_CPUINFO, N_UPTIME, N_VERSION, N_MOUNTS, N_STAT, N_SWAPS, N_PIDDIR, N_STATUS, N_MAPS, N_BAD };

const char* const k_top[] = {"meminfo", "cpuinfo", "uptime", "version", "mounts", "stat", "swaps"};
constexpr int N_TOP = 7;
const char* const k_pid[] = {"status", "maps"};
constexpr int N_PIDFILES = 2;

struct Text {
    size_t len, cap;
    char data[];
};

// Text builder: grows in kmalloc'd chunks.
struct Out {
    Text* t = nullptr;
    bool fail = false;
    void printf(const char* fmt, ...) __attribute__((format(printf, 2, 3))) {
        if (fail) return;
        for (int attempt = 0; attempt < 2; attempt++) {
            if (!t || t->cap - t->len < 64) grow(t ? t->cap * 2 : 2048);
            if (fail) return;
            va_list ap;
            va_start(ap, fmt);
            int n = mos_vsnprintf(t->data + t->len, t->cap - t->len, fmt, ap);
            va_end(ap);
            if (n >= 0 && (size_t)n < t->cap - t->len) {
                t->len += n;
                return;
            }
            grow(t->cap * 2 + (size_t)n);
        }
    }
    void grow(size_t cap) {
        Text* n = (Text*)mm::krealloc(t, sizeof(Text) + cap);
        if (!n) {
            fail = true;
            return;
        }
        if (!t) n->len = 0;
        n->cap = cap;
        t = n;
    }
};

// Parse "/<pid>[/<file>]" ("self" = the caller). Returns the node; *pid set.
Node parse(const char* rel, int* pid) {
    *pid = 0;
    if (!strcmp(rel, "/")) return N_ROOT;
    const char* s = rel + 1;
    const char* slash = strchr(s, '/');
    size_t l = slash ? (size_t)(slash - s) : strlen(s);
    if (!slash) {
        for (int i = 0; i < N_TOP; i++)
            if (strlen(k_top[i]) == l && !strncmp(s, k_top[i], l)) return (Node)(N_MEMINFO + i);
    }
    int p = 0;
    if (l == 4 && !strncmp(s, "self", 4)) {
        proc::Process* me = proc::current();
        if (!me) return N_BAD;
        p = me->pid;
    } else {
        if (!l || l > 9) return N_BAD;
        for (size_t i = 0; i < l; i++) {
            if (s[i] < '0' || s[i] > '9') return N_BAD;
            p = p * 10 + (s[i] - '0');
        }
    }
    proc::Snapshot snap;
    if (!proc::snapshot(p, &snap)) return N_BAD;
    *pid = p;
    if (!slash || !slash[1]) return N_PIDDIR;
    for (int i = 0; i < N_PIDFILES; i++)
        if (!strcmp(slash + 1, k_pid[i])) return (Node)(N_STATUS + i);
    return N_BAD;
}

void cpu_brand(char vendor[16], char brand[49]) { arch::cpu_brand(vendor, brand); }

int generate(Node n, int pid, Text** out) {
    Out o;
    switch (n) {
    case N_MEMINFO: {
        uint64_t total = mm::total_pages() * 4, free = mm::free_page_count() * 4;
        o.printf("MemTotal:     %10lu kB\n", total);
        o.printf("MemFree:      %10lu kB\n", free);
        uint64_t reserve = mm::user_reserve_pages() * 4;
        o.printf("MemAvailable: %10lu kB\n", free > reserve ? free - reserve : 0);
        o.printf("KernelHeap:   %10lu kB\n", mm::heap_stats().used_bytes / 1024);
        o.printf("UserReserve:  %10lu kB\n", reserve);
        pcache_stats pc;
        pcache_info(&pc);
        o.printf("FileShared:   %10lu kB\n", pc.pages * 4); // page cache of MAP_SHARED file mappings
        o.printf("FileCached:   %10lu kB\n", pc.unmapped * 4); // of it, pages kept after munmap
        uint64_t st, su;
        proc::swap_stats(&st, &su);
        o.printf("SwapTotal:    %10lu kB\n", st * 4);
        o.printf("SwapFree:     %10lu kB\n", (st - su) * 4);
        proc::BackgroundStats bs;
        proc::background_stats(&bs);
        o.printf("WrittenBack:  %10lu kB\n", bs.written * 4); // MAP_SHARED pages kpaged wrote
        o.printf("Dirty:        %10lu kB\n", bs.dirty * 4);
        o.printf("DirtyLimit:   %10lu kB\n", bs.dirty_limit * 4);
        o.printf("DirtyLimitHits: %8lu\n", bs.limit_passes); // passes that wrote everything at once
        o.printf("OomKills:     %10lu\n", proc::g_oom_kills);
        o.printf("SyscallRetries: %8lu\n", sys::g_enomem_retries); // ENOMEM calls run again after reclaim
        break;
    }
    case N_CPUINFO: {
        char vendor[16], brand[49];
        cpu_brand(vendor, brand);
        for (int i = 0; i < arch::g_cpu_count; i++)
            o.printf("processor\t: %d\nvendor_id\t: %s\nmodel name\t: %s\n\n", i, vendor, brand[0] ? brand : "unknown");
        break;
    }
    case N_UPTIME: {
        uint64_t ms = kern::uptime_ms();
        o.printf("%lu.%02lu\n", ms / 1000, ms % 1000 / 10);
        break;
    }
    case N_VERSION: o.printf("MOS version " MOS_VERSION " (x86_64, built " __DATE__ ")\n"); break;
    case N_MOUNTS:
        for (int i = 0; i < mount_count(); i++) {
            const Mount* m = mount_at(i);
            o.printf("%s %s %s %s 0 0\n", m->type, m->prefix, m->type, m->readonly ? "ro" : "rw");
        }
        break;
    case N_SWAPS: {
        o.printf("%-40s %-10s %10s %10s %8s\n", "Filename", "Type", "Size", "Used", "Priority");
        mos_swaparea a;
        for (int i = 0; proc::swap_area(i, &a); i++)
            o.printf("%-40s %-10s %10lu %10lu %8d\n", a.name, a.type == MOS_SWAP_FILE ? "file" : "partition",
                     a.total_pages * 4, a.used_pages * 4, a.prio);
        break;
    }
    case N_STAT: {
        o.printf("cpus %d\nprocesses %d\nuptime_ms %lu\n", arch::g_cpu_count, proc::count(), kern::uptime_ms());
        break;
    }
    case N_STATUS: {
        proc::Snapshot s;
        if (!proc::snapshot(pid, &s)) return -MOS_ENOENT;
        static const char* const states[] = {"R (running)", "Z (zombie)", "T (stopped)"};
        o.printf("Name:\t%s\nState:\t%s\nPid:\t%d\nPPid:\t%d\nPgid:\t%d\nSid:\t%d\n", s.info.name,
                 states[s.info.state < 3 ? s.info.state : 0], s.info.pid, s.info.ppid, s.pgid, s.sid);
        o.printf("Uid:\t%u\t%u\t%u\nGid:\t%u\t%u\t%u\n", s.cred.uid, s.cred.euid, s.cred.suid, s.cred.gid,
                 s.cred.egid, s.cred.sgid);
        o.printf("CapInh:\t%016lx\nCapPrm:\t%016lx\nCapEff:\t%016lx\nCapBnd:\t%016lx\n", s.cred.cap_inh,
                 s.cred.cap_perm, s.cred.cap_eff, s.cred.cap_bnd);
        o.printf("Groups:\t");
        for (uint32_t i = 0; i < s.cred.ngroups && i < MOS_NGROUPS; i++) o.printf("%u ", s.cred.groups[i]);
        o.printf("\nThreads:\t%u\nVmRSS:\t%lu kB\nCpuTicks:\t%lu\nFDs:\t%d\nCwd:\t%s\n", s.info.threads,
                 s.info.mem_pages * 4, s.info.cpu_ticks, s.fds, s.cwd);
        o.printf("SigPnd:\t%016lx\nSigBlk:\t%016lx\n", s.sig_pending, s.sig_blocked);
        break;
    }
    case N_MAPS: {
        char* buf = nullptr;
        int64_t len = proc::maps_text(pid, &buf);
        if (len < 0) return (int)len;
        o.grow((size_t)len + 1);
        if (!o.fail) {
            memcpy(o.t->data, buf, (size_t)len);
            o.t->len = (size_t)len;
        }
        mm::kfree(buf);
        break;
    }
    default: return -MOS_ENOENT;
    }
    if (!o.t && !o.fail) o.grow(16); // an empty file
    if (o.fail) {
        mm::kfree(o.t);
        return -MOS_ENOMEM;
    }
    *out = o.t;
    return 0;
}

int64_t text_read(File* f, void* buf, size_t n) {
    Text* t = (Text*)f->priv;
    if (f->offset >= t->len) return 0;
    size_t k = t->len - f->offset;
    if (k > n) k = n;
    memcpy(buf, t->data + f->offset, k);
    f->offset += k;
    return (int64_t)k;
}
int64_t text_seek(File* f, int64_t off, int whence) {
    Text* t = (Text*)f->priv;
    int64_t base = whence == 0 ? 0 : whence == 1 ? (int64_t)f->offset : whence == 2 ? (int64_t)t->len : -1;
    if (base < 0 || base + off < 0) return -MOS_EINVAL;
    f->offset = (uint64_t)(base + off);
    return (int64_t)f->offset;
}
int text_stat(File* f, mos_stat* st) {
    memset(st, 0, sizeof *st);
    st->type = MOS_FT_FILE;
    st->mode = 0444;
    st->size = f ? ((Text*)f->priv)->len : 0;
    return 0;
}
void text_close(File* f) { mm::kfree(f->priv); }
const FileOps g_text = {text_read, nullptr, text_seek, nullptr, text_stat, nullptr, text_close, nullptr};

// Directories: priv = pid (0 for the root). The root lists the fixed files, "self" and
// every process; f->offset counts entries handed out.
int dir_readdir(File* f, mos_dirent* out, int max) {
    int pid = (int)(intptr_t)f->priv;
    int n = 0;
    if (pid) {
        while (n < max && f->offset < (uint64_t)N_PIDFILES) {
            out[n].inode = (uint32_t)(pid * 16 + f->offset + 2);
            out[n].type = MOS_FT_FILE;
            strlcpy(out[n].name, k_pid[f->offset], sizeof out[n].name);
            f->offset++;
            n++;
        }
        return n;
    }
    while (n < max && f->offset < (uint64_t)N_TOP + 1) {
        bool self = f->offset == N_TOP;
        out[n].inode = (uint32_t)f->offset + 2;
        out[n].type = self ? MOS_FT_DIR : MOS_FT_FILE;
        strlcpy(out[n].name, self ? "self" : k_top[f->offset], sizeof out[n].name);
        f->offset++;
        n++;
    }
    if (n == max) return n;
    constexpr int MAXP = 256;
    mos_procinfo* list = (mos_procinfo*)mm::kmalloc(sizeof(mos_procinfo) * MAXP);
    if (!list) return n ? n : -MOS_ENOMEM;
    int count = proc::list(list, MAXP);
    // the processes are numbered by pid after the fixed entries: resume at the first pid
    // above the last one returned (stable while processes come and go)
    uint64_t last = f->offset > (uint64_t)N_TOP + 1 ? f->offset - (N_TOP + 1) : 0;
    while (n < max) {
        int best = -1;
        for (int i = 0; i < count; i++)
            if ((uint64_t)list[i].pid > last && (best < 0 || list[i].pid < list[best].pid)) best = i;
        if (best < 0) break;
        last = (uint64_t)list[best].pid;
        out[n].inode = (uint32_t)(last * 16 + 1);
        out[n].type = MOS_FT_DIR;
        kern::ksnprintf(out[n].name, sizeof out[n].name, "%lu", last);
        n++;
    }
    f->offset = N_TOP + 1 + last;
    mm::kfree(list);
    return n;
}
int dir_stat(File*, mos_stat* st) {
    memset(st, 0, sizeof *st);
    st->type = MOS_FT_DIR;
    st->mode = 0555;
    return 0;
}
int64_t dir_seek(File* f, int64_t off, int whence) {
    if (whence != 0 || off != 0) return -MOS_EINVAL;
    f->offset = 0;
    return 0;
}
const FileOps g_dir = {nullptr, nullptr, dir_seek, dir_readdir, dir_stat, nullptr, nullptr, nullptr};

int p_open(Mount*, const char* rel, uint32_t flags, uint32_t, File** out) {
    int pid;
    Node n = parse(rel, &pid);
    if (n == N_BAD) return -MOS_ENOENT;
    if ((flags & MOS_O_ACCMODE) != 0 || (flags & MOS_O_CREAT)) return n == N_ROOT || n == N_PIDDIR ? -MOS_EISDIR : -MOS_EACCES;
    if (n == N_ROOT || n == N_PIDDIR) {
        *out = file_new(&g_dir, (void*)(intptr_t)pid, flags, MOS_FT_DIR);
        return *out ? 0 : -MOS_ENOMEM;
    }
    if (flags & MOS_O_DIRECTORY) return -MOS_ENOTDIR;
    Text* t = nullptr;
    int r = generate(n, pid, &t);
    if (r < 0) return r;
    *out = file_new(&g_text, t, flags, MOS_FT_FILE);
    if (!*out) {
        mm::kfree(t);
        return -MOS_ENOMEM;
    }
    return 0;
}

int p_stat(Mount*, const char* rel, mos_stat* st) {
    int pid;
    Node n = parse(rel, &pid);
    if (n == N_BAD) return -MOS_ENOENT;
    if (n == N_ROOT || n == N_PIDDIR) {
        dir_stat(nullptr, st);
        if (pid) {
            proc::Snapshot s;
            if (proc::snapshot(pid, &s)) {
                st->uid = s.cred.uid;
                st->gid = s.cred.gid;
            }
        }
        return 0;
    }
    text_stat(nullptr, st); // the size is known only once generated (like Linux: 0)
    return 0;
}

int p_access(Mount*, const char* rel, int want, bool) {
    int pid;
    Node n = parse(rel, &pid);
    if (n == N_BAD) return -MOS_ENOENT;
    bool dir = n == N_ROOT || n == N_PIDDIR;
    return (want & MOS_W_OK) || (!dir && (want & MOS_X_OK)) ? -MOS_EACCES : 0;
}

const FsOps g_procfs = {p_open, p_stat, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, p_access};

} // namespace

void procfs_init() { mount("/proc", &g_procfs, nullptr, "proc", true); }

} // namespace fs
