// Swap space: anonymous user pages are written to a swap partition when memory runs out
// (oom_recover tries this before it kills a process) and read back on their next touch.
// kpaged, a kernel thread, also pages out ahead of need: while free memory is under a low
// watermark it frees pages until it reaches a high one, unmapped page-cache pages first and
// then by writing pages out. The same thread writes dirty MAP_SHARED file pages back: once a
// second it writes those changed at least DIRTY_EXPIRE_MS ago, and all of them when more
// than dirty_limit() pages are dirty.
//
// Up to MOS_SWAP_AREAS swap areas are on at once. An area is a raw block device (MBR type
// 0x82, or the GPT Linux swap type), or a file on a MOSFS volume whose pages swapon maps to
// runs of sectors of the volume's device (the file is then locked: nothing else may write
// it). Its first page holds MOS_SWAP_MAGIC; slot s (1 .. n) is its page s. Swapped-out pages
// are non-present page-table entries holding a global slot, (area << AREA_SHIFT) | s
// (mm::make_swap_entry); a slot has a reference count, as fork copies the entries. A new
// slot comes from the area of highest priority with room, round robin among equal ones.
//
// Locks, outermost first:
//   g_reclaim  reclaim and swapoff. Exit and exec pass through it (swap_barrier) after they
//              have unhooked an address space and before they free it, so an address space
//              (and its process) seen under the scheduler lock stays valid while it is held.
//   g_io       one page-out batch or one page-in at a time: a page-in of a slot waits until
//              its write has finished.
//   vma_lock, then the page-table lock, then g_slot_lock (a spinlock: swap_put runs under
//              page-table locks).
// Device I/O bypasses the file systems, whose locks a faulting thread may hold.
#include "proc/process.h"
#include "drivers/block.h"
#include "syscall/uaccess.h"
#include "sched/sched.h"
#include "sched/sync.h"
#include "core/spinlock.h"
#include "core/log.h"
#include "arch/arch.h"
#include "mm/mm.h"
#include "fs/pcache.h"
#include "fs/file.h"
#include "fs/vfs.h"
#include "core/time.h"
#include "mos_common.h"

namespace proc {

static sched::Mutex g_reclaim, g_io;
static kern::IrqSpinlock g_slot_lock;

// A swap area. Its fields other than the counts change only under g_reclaim and g_io with no
// slot in use (swapon, swapoff), so a slot holder may read them.
struct Area {
    dev::BlockDevice* dev;   // null: a free entry
    fs::File* file;          // a swap file (kept open), or null for a partition
    fs::SwapExtent* ext;     // the file's runs, by page
    int next;
    uint16_t* count;         // per slot; slot 0 is the header
    uint64_t nslots;         // including slot 0
    uint64_t used, hint, pageouts, pageins;
    int prio;
    bool draining;           // swapoff: no new slots here
    char name[64];
};

constexpr int MAX_AREAS = MOS_SWAP_AREAS;
constexpr int AREA_SHIFT = 20;            // slots per area: below 1 << AREA_SHIFT
constexpr uint64_t MAX_SLOTS = 1u << AREA_SHIFT; // 4 GiB
constexpr int MAX_EXTENTS = 4096;
static Area g_area[MAX_AREAS];
static uint64_t g_used;             // slots in use, all areas
static int g_active;                // areas that take new slots
static int g_next_prio = -1;        // default priorities, in swapon order
static int g_rr;                    // the area that gave the last slot
static int g_rr_pid;                // reclaim starts after this process
static bool g_bg_stop;              // shutdown (set under g_reclaim): no more reclaim
static uint64_t g_bg_pageouts;      // pages kpaged wrote out

constexpr uint64_t SECTORS = mm::PAGE_SIZE / 512;

// The area of a global slot and its slot there (g_slot_lock held, or the slot referenced).
static Area* area_of(uint64_t slot, uint64_t* s) {
    uint64_t a = slot >> AREA_SHIFT;
    *s = slot & (MAX_SLOTS - 1);
    if (a >= MAX_AREAS || !g_area[a].count || !*s || *s >= g_area[a].nslots) return nullptr;
    return &g_area[a];
}

static bool takes_slots(const Area& r) { return r.dev && !r.draining && r.used + 1 < r.nslots; }

static uint64_t slot_alloc() {
    kern::IrqLockGuard g(g_slot_lock);
    int best = 0;
    bool any = false;
    for (int a = 0; a < MAX_AREAS; a++)
        if (takes_slots(g_area[a]) && (!any || g_area[a].prio > best)) best = g_area[a].prio, any = true;
    if (!any) return 0;
    for (int i = 1; i <= MAX_AREAS; i++) { // round robin among the areas of that priority
        int a = (g_rr + i) % MAX_AREAS;
        Area& r = g_area[a];
        if (!takes_slots(r) || r.prio != best) continue;
        for (uint64_t j = 0; j + 1 < r.nslots; j++) {
            uint64_t s = 1 + (r.hint + j) % (r.nslots - 1);
            if (!r.count[s]) {
                r.count[s] = 1;
                r.used++;
                g_used++;
                r.hint = s;
                g_rr = a;
                return (uint64_t)a << AREA_SHIFT | s;
            }
        }
    }
    return 0;
}

// The device sector of page s of an area.
static uint64_t area_sector(const Area* r, uint64_t s) {
    if (!r->ext) return s * SECTORS;
    int lo = 0, hi = r->next - 1; // the last run starting at or before s
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (r->ext[mid].page <= s) lo = mid;
        else hi = mid - 1;
    }
    return r->ext[lo].sector + (s - r->ext[lo].page) * SECTORS;
}

// Read or write the page of a slot the caller holds.
static int slot_io(uint64_t slot, uint8_t* buf, bool write) {
    uint64_t s;
    Area* r;
    {
        kern::IrqLockGuard g(g_slot_lock);
        r = area_of(slot, &s);
    }
    if (!r) return -MOS_EIO;
    uint64_t sec = area_sector(r, s);
    int e = write ? dev::block_write(r->dev, sec, SECTORS, buf) : dev::block_read(r->dev, sec, SECTORS, buf);
    if (e >= 0) __atomic_fetch_add(write ? &r->pageouts : &r->pageins, 1, __ATOMIC_RELAXED);
    return e;
}

} // namespace proc

namespace mm {

bool swap_dup(uint64_t slot) {
    kern::IrqLockGuard g(proc::g_slot_lock);
    uint64_t s;
    proc::Area* r = proc::area_of(slot, &s);
    if (!r || r->count[s] == 0xFFFF) return false;
    r->count[s]++;
    return true;
}

void swap_put(uint64_t slot) {
    kern::IrqLockGuard g(proc::g_slot_lock);
    uint64_t s;
    proc::Area* r = proc::area_of(slot, &s);
    if (!r || !r->count[s]) {
        kern::kprintf("[swap] bad slot %lx released\n", slot);
        return;
    }
    if (--r->count[s] == 0) {
        r->used--;
        proc::g_used--;
    }
}

} // namespace mm

namespace proc {

void swap_barrier() {
    g_reclaim.lock();
    g_reclaim.unlock();
}

uint64_t swapped_pages(mm::AddressSpace* as) {
    if (!g_used || as == mm::kernel_space()) return 0;
    uint64_t n = 0, from = 0, vas[64];
    for (;;) {
        int m = mm::scan_user_entries(as, from, true, vas, 64);
        n += m > 0 ? m : 0;
        if (m < 64) return n;
        from = vas[63] + mm::PAGE_SIZE;
    }
}

void swap_stats(uint64_t* total, uint64_t* used) {
    kern::IrqLockGuard g(g_slot_lock);
    *total = 0;
    for (auto& r : g_area)
        if (r.dev) *total += r.nslots - 1;
    *used = g_used;
}

// Read the page at va back. 1: done (or it is no longer swapped out), 0: not a swap entry,
// -1: no memory or a read error. may_oom: the out-of-memory path may run (not under g_reclaim).
static int swap_in_as(Process* p, mm::AddressSpace* as, uint64_t va, bool may_oom) {
    va = mm::align_down(va, mm::PAGE_SIZE);
    for (bool first = true;; first = false) {
        uint64_t e = mm::user_entry(as, va);
        if (!mm::is_swap_entry(e)) return first ? 0 : 1;
        uint64_t pa = mm::alloc_user_page();
        if (!pa) {
            if (!may_oom || !arch::irqs_enabled() || !oom_recover(p)) return -1;
            continue;
        }
        g_io.lock();
        if (mm::user_entry(as, va) != e) { // changed meanwhile: look again
            g_io.unlock();
            mm::free_page(pa);
            continue;
        }
        uint64_t slot = mm::swap_slot(e);
        uint8_t* k = mm::phys_to_virt<uint8_t>(pa);
        int r = slot_io(slot, k, false); // the entry keeps its area
        bool ok = false;
        if (r >= 0) {
            if (!(e & mm::PTE_NX)) arch::sync_icache((uint64_t)k, mm::PAGE_SIZE);
            ok = mm::swap_in_page(as, va, e, pa);
        }
        g_io.unlock();
        if (r < 0) {
            kern::kprintf("[swap] read error %d at slot %lx (pid %d)\n", r, slot, p->pid);
            mm::free_page(pa);
            return -1;
        }
        if (ok) {
            mm::swap_put(slot);
            return 1;
        }
        mm::free_page(pa);
    }
}

int swap_in(Process* p, uint64_t va) {
    if (!g_active && !g_used) return 0;
    if (!arch::irqs_enabled()) return mm::is_swap_entry(mm::user_entry(p->as, va)) ? -1 : 0; // may not sleep
    return swap_in_as(p, p->as, va, true);
}

// Write out up to n of the pages at vas (all of as, which belongs to p). Returns the frames freed.
static uint64_t page_out_batch(Process* p, mm::AddressSpace* as, const uint64_t* vas, int n, bool age) {
    struct Out {
        uint64_t va, slot, pa, entry;
    } out[32];
    int k = 0;
    uint64_t freed = 0;
    sched::MutexGuard io(g_io);
    for (int i = 0; i < n && k < 32; i++) {
        if (p->tracer) break; // a tracer may read the frames directly
        uint64_t slot = slot_alloc();
        if (!slot) break;
        uint64_t pa = 0, entry = 0;
        int r = 0;
        {
            // under vma_lock: a shared file mapping (written back from its frames) cannot
            // appear at va meanwhile
            kern::IrqLockGuard g(p->vma_lock);
            if (vma_swappable_locked(p, vas[i])) r = mm::swap_out_page(as, vas[i], slot, age, &pa, &entry);
        }
        if (r != 1) {
            mm::swap_put(slot);
            continue;
        }
        out[k++] = {vas[i], slot, pa, entry};
    }
    if (!k) return 0;
    arch::tlb_shootdown(); // other CPUs stop writing to the frames before they are copied
    for (int i = 0; i < k; i++) {
        int r = slot_io(out[i].slot, mm::phys_to_virt<uint8_t>(out[i].pa), true);
        if (r >= 0) {
            mm::free_page(out[i].pa);
            freed++;
            continue;
        }
        kern::kprintf("[swap] write error %d at slot %lx\n", r, out[i].slot);
        if (mm::swap_in_page(as, out[i].va, out[i].entry, out[i].pa)) mm::swap_put(out[i].slot);
        else mm::free_page(out[i].pa); // unmapped meanwhile (which released the slot)
    }
    return freed;
}

static uint64_t page_out_process(Process* p, mm::AddressSpace* as, uint64_t want, bool age) {
    uint64_t from = 0, freed = 0, vas[32];
    while (freed < want) {
        int n = mm::scan_user_entries(as, from, false, vas, 32);
        if (n <= 0) break;
        from = vas[n - 1] + mm::PAGE_SIZE;
        freed += page_out_batch(p, as, vas, n, age);
        if (!g_active) break;
    }
    return freed;
}

// The address space of a process that may be paged (scheduler lock held), or null.
static mm::AddressSpace* pageable_locked(Process* p) {
    if (p->zombie || p->tracer || p->as == mm::kernel_space()) return nullptr;
    return p->as;
}

constexpr int MAX_PIDS = 256;

static int snapshot_pids(int* pids) {
    uint64_t f = sched::lock();
    int n = list_pids_locked(pids, MAX_PIDS);
    sched::unlock(f);
    return n;
}

uint64_t swap_reclaim(uint64_t want) {
    if (!g_active || !arch::irqs_enabled()) return 0;
    sched::MutexGuard gm(g_reclaim);
    if (!g_active || g_bg_stop) return 0;
    static int pids[MAX_PIDS]; // under g_reclaim
    int n = snapshot_pids(pids);
    uint64_t freed = 0;
    for (int pass = 0; pass < 2 && freed < want; pass++) {
        int start = 0;
        while (start < n && pids[start] <= g_rr_pid) start++;
        for (int i = 0; i < n && freed < want; i++) {
            int pid = pids[(start + i) % n];
            uint64_t f = sched::lock();
            Process* p = find_locked(pid);
            mm::AddressSpace* as = p ? pageable_locked(p) : nullptr;
            sched::unlock(f);
            if (!as) continue;
            freed += page_out_process(p, as, want - freed, pass == 0);
            g_rr_pid = pid;
        }
    }
    return freed;
}

// MOS_SWAP_PAGEOUT: write pages of one process out now.
static int64_t page_out_pid(int pid, uint64_t max) {
    if (!g_active) return -MOS_ENODEV;
    sched::MutexGuard gm(g_reclaim);
    uint64_t f = sched::lock();
    Process* p = find_locked(pid);
    mm::AddressSpace* as = p ? pageable_locked(p) : nullptr;
    sched::unlock(f);
    if (!p) return -MOS_ESRCH;
    if (!as) return -MOS_EINVAL;
    return (int64_t)page_out_process(p, as, max, false);
}

static bool device_on(dev::BlockDevice* d) {
    for (auto& r : g_area)
        if (r.dev == d && !r.file) return true;
    return false;
}

// A device by name; "" is the first partition of swap type not yet on.
static dev::BlockDevice* find_device(const char* name) {
    if (!name[0]) {
        for (int i = 0; i < dev::block_count(); i++) {
            dev::BlockDevice* d = dev::block_get(i);
            if (d->part_type == 0x82 && !device_on(d)) return d;
        }
        return nullptr;
    }
    if (!strncmp(name, "/dev/", 5)) name += 5;
    return dev::block_find(name);
}

static bool is_file_name(const char* name) { return name[0] == '/' && strncmp(name, "/dev/", 5); }

// Open a swap file and map its pages (*f, *ext, *next, *d, *nslots).
static int64_t open_swap_file(const char* path, fs::File** f, fs::SwapExtent** ext, int* next,
                              dev::BlockDevice** d, uint64_t* nslots) {
    int64_t r = fs::open(path, MOS_O_RDONLY, 0, f);
    if (r) return r;
    mos_stat st;
    if ((*f)->type != MOS_FT_FILE || !(*f)->ops->swap_file || !(*f)->ops->stat) r = -MOS_EINVAL;
    else r = (*f)->ops->stat(*f, &st);
    if (!r) {
        *nslots = st.size / mm::PAGE_SIZE;
        if (*nslots > MAX_SLOTS) *nslots = MAX_SLOTS;
        if (*nslots < 2) r = -MOS_EINVAL;
    }
    if (!r && !(*ext = (fs::SwapExtent*)mm::kmalloc(MAX_EXTENTS * sizeof(fs::SwapExtent)))) r = -MOS_ENOMEM;
    if (!r) {
        void* bd = nullptr;
        int n = (*f)->ops->swap_file(*f, true, *nslots, &bd, *ext, MAX_EXTENTS);
        if (n > 0) {
            *next = n;
            *d = (dev::BlockDevice*)bd;
            return 0;
        }
        r = n ? n : -MOS_EINVAL;
    }
    if (*ext) mm::kfree(*ext);
    *ext = nullptr;
    fs::file_unref(*f);
    *f = nullptr;
    return r;
}

static void close_swap_file(fs::File* f, fs::SwapExtent* ext) {
    if (!f) return;
    f->ops->swap_file(f, false, 0, nullptr, nullptr, 0);
    fs::file_unref(f);
    mm::kfree(ext);
}

static int64_t swap_on(const char* name, uint64_t flags) {
    if (flags & ~(uint64_t)(MOS_SWAP_PREFER | 0x7FFF)) return -MOS_EINVAL;
    dev::BlockDevice* d = nullptr;
    fs::File* file = nullptr;
    fs::SwapExtent* ext = nullptr;
    int next = 0;
    uint64_t nslots;
    if (is_file_name(name)) {
        if (strlen(name) >= sizeof(Area::name)) return -MOS_ENAMETOOLONG;
        {
            kern::IrqLockGuard g(g_slot_lock);
            for (auto& r : g_area)
                if (r.file && !strcmp(r.name, name)) return -MOS_EBUSY; // on already (and locked)
        }
        int64_t r = open_swap_file(name, &file, &ext, &next, &d, &nslots);
        if (r) return r;
    } else {
        d = find_device(name);
        if (!d) return -MOS_ENODEV;
        nslots = d->sectors / SECTORS;
        if (nslots < 2) return -MOS_EINVAL;
        if (nslots > MAX_SLOTS) nslots = MAX_SLOTS;
    }
    Area tmp = {};
    tmp.ext = ext;
    tmp.next = next;
    int64_t err = 0;
    uint8_t* hdr = (uint8_t*)mm::kmalloc(mm::PAGE_SIZE);
    uint16_t* count = hdr ? (uint16_t*)mm::kcalloc(nslots, sizeof(uint16_t)) : nullptr;
    if (!count) err = -MOS_ENOMEM;
    else if ((err = dev::block_read(d, area_sector(&tmp, 0), SECTORS, hdr)) >= 0)
        err = memcmp(hdr, MOS_SWAP_MAGIC, 8) ? -MOS_EINVAL : 0; // no swap header (mkswap)
    if (hdr) mm::kfree(hdr);
    int slot = -1;
    if (!err) {
        sched::MutexGuard gm(g_reclaim);
        sched::MutexGuard io(g_io);
        kern::IrqLockGuard g(g_slot_lock);
        if (!file && device_on(d)) err = -MOS_EBUSY;
        for (int a = 0; a < MAX_AREAS && !err && slot < 0; a++)
            if (!g_area[a].dev) slot = a;
        if (!err && slot < 0) err = -MOS_ENOSPC; // MOS_SWAP_AREAS already on
        if (!err) {
            Area& r = g_area[slot];
            r = {};
            r.dev = d;
            r.file = file;
            r.ext = ext;
            r.next = next ? next : 1;
            r.count = count;
            r.nslots = nslots;
            r.prio = flags & MOS_SWAP_PREFER ? (int)(flags & 0x7FFF) : g_next_prio--;
            strlcpy(r.name, file ? name : d->name, sizeof r.name);
            g_active++;
        }
    }
    if (err) {
        if (count) mm::kfree(count);
        close_swap_file(file, ext);
        return err;
    }
    kern::kprintf("[swap] %s: %lu KiB, priority %d%s\n", g_area[slot].name, (nslots - 1) * 4, g_area[slot].prio,
                  file ? ", a file" : "");
    return 0;
}

// Read every page of area a back and free it.
static int64_t swap_off_area(int a) {
    Area& r = g_area[a];
    {
        kern::IrqLockGuard g(g_slot_lock);
        if (!r.dev || r.draining) return -MOS_EINVAL;
        r.draining = true;
        g_active--;
    }
    sched::MutexGuard gm(g_reclaim);
    static int pids[MAX_PIDS];
    int64_t err = 0;
    bool done = false;
    fs::File* file = nullptr;
    fs::SwapExtent* ext = nullptr;
    for (int tries = 0; tries < 20 && !err && !done; tries++) {
        {
            sched::MutexGuard io(g_io);
            kern::IrqLockGuard g(g_slot_lock);
            if (!r.used) {
                mm::kfree(r.count);
                file = r.file;
                ext = r.ext;
                r = {};
                done = true;
                break;
            }
        }
        if (tries) sched::sleep_ms(20); // a fork copying entries into a child not yet listed
        int n = snapshot_pids(pids);
        for (int i = 0; i < n && !err; i++) {
            uint64_t f = sched::lock();
            Process* p = find_locked(pids[i]);
            mm::AddressSpace* as = p && !p->zombie && p->as != mm::kernel_space() ? p->as : nullptr;
            sched::unlock(f);
            if (!as) continue;
            uint64_t vas[32], from = 0;
            for (;;) {
                int m = mm::scan_user_entries(as, from, true, vas, 32);
                if (m <= 0) break;
                for (int j = 0; j < m && !err; j++) {
                    uint64_t e = mm::user_entry(as, vas[j]);
                    if (mm::is_swap_entry(e) && mm::swap_slot(e) >> AREA_SHIFT == (uint64_t)a &&
                        swap_in_as(p, as, vas[j], false) < 0)
                        err = -MOS_ENOMEM;
                }
                if (err || m < 32) break;
                from = vas[m - 1] + mm::PAGE_SIZE;
            }
        }
    }
    if (done) {
        close_swap_file(file, ext);
        return 0;
    }
    if (!err) err = -MOS_EBUSY;
    kern::IrqLockGuard g(g_slot_lock);
    r.draining = false;
    g_active++;
    return err;
}

static int64_t swap_off(const char* name) {
    int64_t err = -MOS_EINVAL;
    bool all = !name[0], file = is_file_name(name);
    dev::BlockDevice* d = all || file ? nullptr : find_device(name);
    for (int a = 0; a < MAX_AREAS; a++) {
        Area& r = g_area[a];
        if (!r.dev) continue;
        if (!all && (file ? !r.file || strcmp(r.name, name) : r.file || r.dev != d)) continue;
        char shown[64];
        strlcpy(shown, r.name, sizeof shown);
        int64_t e = swap_off_area(a);
        if (!e) kern::kprintf("[swap] %s off\n", shown);
        if (err == -MOS_EINVAL || (err == 0 && e)) err = e;
        if (!all) break;
    }
    return err;
}

static int64_t mkswap(const char* name) {
    dev::BlockDevice* d = find_device(name);
    if (!d || !name[0]) return -MOS_ENODEV;
    if (d->part_type != 0x82) return -MOS_EINVAL; // only partitions of the swap type
    if (device_on(d)) return -MOS_EBUSY;
    uint8_t* hdr = (uint8_t*)mm::kcalloc(1, mm::PAGE_SIZE);
    if (!hdr) return -MOS_ENOMEM;
    memcpy(hdr, MOS_SWAP_MAGIC, 8);
    int r = dev::block_write(d, 0, SECTORS, hdr);
    mm::kfree(hdr);
    return r < 0 ? r : 0;
}

bool swap_area(int i, mos_swaparea* out) {
    kern::IrqLockGuard g(g_slot_lock);
    for (auto& r : g_area) {
        if (!r.dev || i--) continue;
        *out = {};
        strlcpy(out->name, r.name, sizeof out->name);
        out->type = r.file ? MOS_SWAP_FILE : MOS_SWAP_PARTITION;
        out->prio = r.prio;
        out->total_pages = r.nslots - 1;
        out->used_pages = r.used;
        out->pageouts = r.pageouts;
        out->pageins = r.pageins;
        out->extents = r.next;
        out->draining = r.draining;
        return true;
    }
    return false;
}

// ---- kpaged

// Watermarks above the user reserve: about 1/128 of memory each (at least 1 MiB).
static uint64_t low_mark() {
    uint64_t step = mm::total_pages() / 128;
    return mm::user_reserve_pages() + (step < 256 ? 256 : step);
}
static uint64_t high_mark() {
    uint64_t step = mm::total_pages() / 128;
    return low_mark() + (step < 256 ? 256 : step);
}

// Dirty shared file pages beyond this are written back at once: 1/64 of memory, at least 4 MiB.
static uint64_t dirty_limit() {
    uint64_t l = mm::total_pages() / 64;
    return l < 1024 ? 1024 : l;
}
static uint64_t g_dirty;        // dirty shared pages left by the last write-back pass
static uint64_t g_limit_passes; // passes that wrote everything because of dirty_limit

// Write every process's dirty shared file pages back, those changed at least expire_ms ago
// (0: all); *young counts the others. A process seen here cannot finish exiting while
// g_reclaim is held (swap_barrier).
static void writeback_all(uint64_t expire_ms, uint64_t* young) {
    sched::MutexGuard gm(g_reclaim);
    if (g_bg_stop) return;
    static int pids[MAX_PIDS]; // under g_reclaim
    int n = snapshot_pids(pids);
    for (int i = 0; i < n; i++) {
        uint64_t f = sched::lock();
        Process* p = find_locked(pids[i]);
        bool any = p && !p->zombie && p->as != mm::kernel_space() && p->filemaps;
        sched::unlock(f);
        if (any) filemap_writeback(p, kern::uptime_ms(), expire_ms, young);
    }
}

constexpr uint64_t TICK_MS = 100, WRITEBACK_TICKS = 10; // a write-back pass every second
constexpr uint64_t DIRTY_EXPIRE_MS = 5000;

static void kpaged(void*) {
    uint64_t ticks = 0;
    int backoff = 0;
    while (!g_bg_stop) {
        sched::sleep_ms(TICK_MS);
        ticks++;
        uint64_t fr = mm::free_page_count(), lo = low_mark();
        if (fr < lo) { // clean cached pages cost nothing to drop: before any page-out
            fs::pcache_shrink(high_mark() - fr);
            fr = mm::free_page_count();
        }
        if (backoff) backoff--;
        else if (g_active && fr < lo) {
            uint64_t got = swap_reclaim(high_mark() - fr);
            g_bg_pageouts += got;
            if (!got) backoff = 10; // nothing pageable now: look again in a second
        }
        if (ticks % WRITEBACK_TICKS == 0) {
            uint64_t young = 0;
            writeback_all(DIRTY_EXPIRE_MS, &young);
            if (young > dirty_limit()) { // too much unwritten: do not wait for it to age
                g_limit_passes++;
                young = 0;
                writeback_all(0, &young);
            }
            g_dirty = young;
        }
    }
}

void background_start() { sched::start(sched::create_kernel_thread("kpaged", kpaged, nullptr)); }

void background_stop() {
    sched::MutexGuard gm(g_reclaim); // a page-out or write-back in progress finishes first
    g_bg_stop = true;
}

void background_stats(BackgroundStats* out) {
    out->low = low_mark();
    out->high = high_mark();
    out->pageouts = g_bg_pageouts;
    out->written = g_bg_written;
    out->dirty = g_dirty;
    out->dirty_limit = dirty_limit();
    out->limit_passes = g_limit_passes;
}

int64_t swapctl(uint64_t op, uint64_t arg, uint64_t out) {
    if (op == MOS_SWAP_INFO) {
        mos_swapinfo info = {};
        {
            kern::IrqLockGuard g(g_slot_lock);
            const Area* top = nullptr;
            for (auto& r : g_area) {
                if (!r.dev) continue;
                if (!top || r.prio > top->prio) top = &r;
                info.total_pages += r.nslots - 1;
                info.pageouts += r.pageouts;
                info.pageins += r.pageins;
            }
            if (!top) return -MOS_ENODEV;
            strlcpy(info.device, top->name, sizeof info.device);
            info.used_pages = g_used;
        }
        BackgroundStats bs;
        background_stats(&bs);
        info.bg_pageouts = bs.pageouts;
        info.low_pages = bs.low;
        info.high_pages = bs.high;
        return sys::copy_to_user((void*)out, &info, sizeof info);
    }
    if (op == MOS_SWAP_LIST) {
        mos_swaparea a;
        if (!swap_area((int)arg, &a)) return -MOS_ENOENT;
        return sys::copy_to_user((void*)out, &a, sizeof a);
    }
    if (!capable(MOS_CAP_SYS_ADMIN)) return -MOS_EPERM;
    if (op == MOS_SWAP_PAGEOUT) return page_out_pid(arg ? (int)arg : current()->pid, out);
    char name[256] = "";
    if (arg) {
        char tmp[256];
        int64_t r = sys::strncpy_from_user(tmp, (const char*)arg, sizeof tmp);
        if (r < 0) return r;
        if (r >= (int64_t)sizeof tmp - 1) return -MOS_ENAMETOOLONG;
        if (tmp[0] == '/' && (r = fs::path_resolve("/", tmp, name, sizeof name)) < 0) return r;
        if (tmp[0] != '/') strlcpy(name, tmp, sizeof name);
    }
    switch (op) {
    case MOS_SWAP_ON: return swap_on(name, out);
    case MOS_SWAP_OFF: return swap_off(name);
    case MOS_SWAP_MKSWAP: return mkswap(name);
    }
    return -MOS_EINVAL;
}

} // namespace proc
