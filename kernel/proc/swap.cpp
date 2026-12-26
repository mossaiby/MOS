// Swap space: anonymous user pages are written to a swap partition when memory runs out
// (oom_recover tries this before it kills a process) and read back on their next touch.
// kpaged, a kernel thread, also pages out ahead of need: while free memory is under a low
// watermark it frees pages until it reaches a high one, unmapped page-cache pages first and
// then by writing pages out. The same thread writes dirty MAP_SHARED file pages back: once a
// second it writes those changed at least DIRTY_EXPIRE_MS ago, and all of them when more
// than dirty_limit() pages are dirty.
//
// The device is a raw block device (MBR type 0x82, or the GPT Linux swap type) whose first
// page holds MOS_SWAP_MAGIC; slot s (1 .. n) is the page at byte offset s * 4096. Swapped-out
// pages are non-present page-table entries holding the slot (mm::make_swap_entry); a slot
// has a reference count, as fork copies the entries.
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
#include "core/time.h"
#include "mos_common.h"

namespace proc {

static sched::Mutex g_reclaim, g_io;
static kern::IrqSpinlock g_slot_lock;
static dev::BlockDevice* g_dev;     // null without swap
static uint16_t* g_count;           // per slot; slot 0 is the header
static uint64_t g_nslots;           // including slot 0
static uint64_t g_used, g_hint;
static uint64_t g_pageouts, g_pageins;
static volatile bool g_draining;    // swapoff: reclaim stops
static int g_rr_pid;                // reclaim starts after this process
static bool g_bg_stop;              // shutdown (set under g_reclaim): no more reclaim
static uint64_t g_bg_pageouts;      // pages kpaged wrote out

constexpr uint64_t SECTORS = mm::PAGE_SIZE / 512;
constexpr uint64_t MAX_SLOTS = 1u << 20; // 4 GiB

static uint64_t slot_alloc() {
    kern::IrqLockGuard g(g_slot_lock);
    if (!g_count) return 0;
    for (uint64_t i = 0; i + 1 < g_nslots; i++) {
        uint64_t s = 1 + (g_hint + i) % (g_nslots - 1);
        if (!g_count[s]) {
            g_count[s] = 1;
            g_used++;
            g_hint = s;
            return s;
        }
    }
    return 0;
}

} // namespace proc

namespace mm {

bool swap_dup(uint64_t slot) {
    kern::IrqLockGuard g(proc::g_slot_lock);
    if (!proc::g_count || slot >= proc::g_nslots || proc::g_count[slot] == 0xFFFF) return false;
    proc::g_count[slot]++;
    return true;
}

void swap_put(uint64_t slot) {
    kern::IrqLockGuard g(proc::g_slot_lock);
    if (!proc::g_count || slot >= proc::g_nslots || !proc::g_count[slot]) {
        kern::kprintf("[swap] bad slot %lu released\n", slot);
        return;
    }
    if (--proc::g_count[slot] == 0) proc::g_used--;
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
    *total = g_count ? g_nslots - 1 : 0;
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
        int r = dev::block_read(g_dev, slot * SECTORS, SECTORS, k); // the entry keeps g_dev
        bool ok = false;
        if (r >= 0) {
            if (!(e & mm::PTE_NX)) arch::sync_icache((uint64_t)k, mm::PAGE_SIZE);
            ok = mm::swap_in_page(as, va, e, pa);
            if (ok) g_pageins++;
        }
        g_io.unlock();
        if (r < 0) {
            kern::kprintf("[swap] read error %d at slot %lu (pid %d)\n", r, slot, p->pid);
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
    if (!g_dev && !g_used) return 0;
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
        int r = dev::block_write(g_dev, out[i].slot * SECTORS, SECTORS, mm::phys_to_virt<uint8_t>(out[i].pa));
        if (r >= 0) {
            mm::free_page(out[i].pa);
            g_pageouts++;
            freed++;
            continue;
        }
        kern::kprintf("[swap] write error %d at slot %lu\n", r, out[i].slot);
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
        if (!g_dev || g_draining) break;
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
    if (!g_dev || g_draining || !arch::irqs_enabled()) return 0;
    sched::MutexGuard gm(g_reclaim);
    if (!g_dev || g_draining || g_bg_stop) return 0;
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
    if (!g_dev) return -MOS_ENODEV;
    sched::MutexGuard gm(g_reclaim);
    uint64_t f = sched::lock();
    Process* p = find_locked(pid);
    mm::AddressSpace* as = p ? pageable_locked(p) : nullptr;
    sched::unlock(f);
    if (!p) return -MOS_ESRCH;
    if (!as) return -MOS_EINVAL;
    return (int64_t)page_out_process(p, as, max, false);
}

static dev::BlockDevice* find_device(const char* name) {
    if (!name[0]) {
        for (int i = 0; i < dev::block_count(); i++) {
            dev::BlockDevice* d = dev::block_get(i);
            if (d->part_type == 0x82) return d;
        }
        return nullptr;
    }
    if (!strncmp(name, "/dev/", 5)) name += 5;
    return dev::block_find(name);
}

static int64_t swap_on(const char* name) {
    dev::BlockDevice* d = find_device(name);
    if (!d) return -MOS_ENODEV;
    uint64_t nslots = d->sectors / SECTORS;
    if (nslots < 2) return -MOS_EINVAL;
    if (nslots > MAX_SLOTS) nslots = MAX_SLOTS;
    uint8_t* hdr = (uint8_t*)mm::kmalloc(mm::PAGE_SIZE);
    if (!hdr) return -MOS_ENOMEM;
    int r = dev::block_read(d, 0, SECTORS, hdr);
    bool ok = r >= 0 && !memcmp(hdr, MOS_SWAP_MAGIC, 8);
    mm::kfree(hdr);
    if (r < 0) return r;
    if (!ok) return -MOS_EINVAL; // no swap header (mkswap)
    uint16_t* count = (uint16_t*)mm::kcalloc(nslots, sizeof(uint16_t));
    if (!count) return -MOS_ENOMEM;
    sched::MutexGuard gm(g_reclaim);
    sched::MutexGuard io(g_io);
    {
        kern::IrqLockGuard g(g_slot_lock);
        if (!g_dev && !g_count) {
            g_count = count;
            g_nslots = nslots;
            g_used = g_hint = 0;
            g_pageouts = g_pageins = 0;
            g_dev = d;
            count = nullptr;
        }
    }
    if (count) {
        mm::kfree(count);
        return -MOS_EBUSY;
    }
    kern::kprintf("[swap] %s: %lu KiB\n", d->name, (nslots - 1) * 4);
    return 0;
}

static int64_t swap_off(const char* name) {
    if (!g_dev) return -MOS_EINVAL;
    if (name[0] && find_device(name) != g_dev) return -MOS_EINVAL;
    g_draining = true;
    sched::MutexGuard gm(g_reclaim);
    static int pids[MAX_PIDS];
    int64_t err = 0;
    for (int tries = 0; tries < 20 && !err; tries++) {
        {
            sched::MutexGuard io(g_io);
            kern::IrqLockGuard g(g_slot_lock);
            if (!g_used) {
                mm::kfree(g_count);
                g_count = nullptr;
                g_dev = nullptr;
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
            uint64_t vas[32];
            for (;;) {
                int m = mm::scan_user_entries(as, 0, true, vas, 32);
                if (m <= 0) break;
                for (int j = 0; j < m && !err; j++)
                    if (swap_in_as(p, as, vas[j], false) < 0) err = -MOS_ENOMEM;
                if (err) break;
            }
        }
    }
    if (!err && g_dev) err = -MOS_EBUSY;
    g_draining = false;
    if (!err) kern::kprintf("[swap] off\n");
    return err;
}

static int64_t mkswap(const char* name) {
    dev::BlockDevice* d = find_device(name);
    if (!d || !name[0]) return -MOS_ENODEV;
    if (d->part_type != 0x82) return -MOS_EINVAL; // only partitions of the swap type
    if (d == g_dev) return -MOS_EBUSY;
    uint8_t* hdr = (uint8_t*)mm::kcalloc(1, mm::PAGE_SIZE);
    if (!hdr) return -MOS_ENOMEM;
    memcpy(hdr, MOS_SWAP_MAGIC, 8);
    int r = dev::block_write(d, 0, SECTORS, hdr);
    mm::kfree(hdr);
    return r < 0 ? r : 0;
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
        else if (g_dev && !g_draining && fr < lo) {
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
            if (!g_dev) return -MOS_ENODEV;
            strlcpy(info.device, g_dev->name, sizeof info.device);
            info.total_pages = g_nslots - 1;
            info.used_pages = g_used;
            info.pageouts = g_pageouts;
            info.pageins = g_pageins;
        }
        BackgroundStats bs;
        background_stats(&bs);
        info.bg_pageouts = bs.pageouts;
        info.low_pages = bs.low;
        info.high_pages = bs.high;
        return sys::copy_to_user((void*)out, &info, sizeof info);
    }
    if (!is_root(current_cred())) return -MOS_EPERM;
    if (op == MOS_SWAP_PAGEOUT) return page_out_pid(arg ? (int)arg : current()->pid, out);
    char name[32] = "";
    if (arg) {
        int64_t r = sys::strncpy_from_user(name, (const char*)arg, sizeof name);
        if (r < 0) return r;
    }
    switch (op) {
    case MOS_SWAP_ON: return swap_on(name);
    case MOS_SWAP_OFF: return swap_off(name);
    case MOS_SWAP_MKSWAP: return mkswap(name);
    }
    return -MOS_EINVAL;
}

} // namespace proc
