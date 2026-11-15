// Shared memory objects: zeroed frames mapped (PTE_SHARED, so never copied by fork or freed
// with an address space) into the creator and processes it granted.
#include "ipc/ipc.h"
#include "proc/process.h"
#include "sched/sync.h"
#include "mm/mm.h"
#include "arch/x86_64/percpu.h"
#include "mos_common.h"

namespace ipc {

static constexpr int MAX_SHM = 256, MAX_MAPS = 1024, MAX_GRANTS = 8;
static constexpr uint64_t MAX_SIZE = 64ull << 20;

struct Shm {
    int id;
    int creator;             // pid; 0 once released
    uint64_t size;
    size_t npages;
    uint64_t* frames;
    int maps;
    int grants[MAX_GRANTS];
};

struct Mapping {
    Shm* shm;
    int pid;
    uint64_t va;
};

static sched::Mutex g_lock;
static Shm* g_shm[MAX_SHM];
static Mapping g_maps[MAX_MAPS];
static int g_next_id = 1;

static Shm* find(int id) {
    for (auto* s : g_shm)
        if (s && s->id == id) return s;
    return nullptr;
}

static void maybe_free(Shm* s) {
    if (s->creator || s->maps) return;
    for (auto*& slot : g_shm)
        if (slot == s) slot = nullptr;
    for (size_t i = 0; i < s->npages; i++) mm::free_page(s->frames[i]);
    mm::kfree(s->frames);
    mm::kfree(s);
}

int shm_create(proc::Process* p, uint64_t size) {
    if (!size || size > MAX_SIZE) return -MOS_EINVAL;
    size_t pages = mm::align_up(size, mm::PAGE_SIZE) / mm::PAGE_SIZE;
    Shm* s = (Shm*)mm::kcalloc(1, sizeof(Shm));
    uint64_t* frames = (uint64_t*)mm::kcalloc(pages, sizeof(uint64_t));
    if (!s || !frames) {
        mm::kfree(s);
        mm::kfree(frames);
        return -MOS_ENOMEM;
    }
    for (size_t i = 0; i < pages; i++) {
        frames[i] = mm::alloc_page();
        if (!frames[i]) {
            for (size_t k = 0; k < i; k++) mm::free_page(frames[k]);
            mm::kfree(frames);
            mm::kfree(s);
            return -MOS_ENOMEM;
        }
    }
    s->creator = p->pid;
    s->size = size;
    s->npages = pages;
    s->frames = frames;
    sched::MutexGuard g(g_lock);
    for (auto*& slot : g_shm) {
        if (!slot) {
            slot = s;
            s->id = g_next_id++;
            return s->id;
        }
    }
    for (size_t i = 0; i < pages; i++) mm::free_page(frames[i]);
    mm::kfree(frames);
    mm::kfree(s);
    return -MOS_ENFILE;
}

static bool may_map(const Shm* s, int pid) {
    if (s->creator == pid) return true;
    for (int g : s->grants)
        if (g == pid) return true;
    return false;
}

int shm_map(proc::Process* p, int id, mos_map_info* out) {
    sched::MutexGuard g(g_lock);
    Shm* s = find(id);
    if (!s) return -MOS_ENOENT;
    if (!may_map(s, p->pid)) return -MOS_EACCES;
    int slot = -1;
    for (int i = 0; i < MAX_MAPS && slot < 0; i++)
        if (!g_maps[i].shm) slot = i;
    if (slot < 0) return -MOS_ENFILE;
    uint64_t f = sched::lock();
    uint64_t va = p->mmap_next;
    p->mmap_next += (s->npages + 1) * mm::PAGE_SIZE; // guard page
    sched::unlock(f);
    for (size_t i = 0; i < s->npages; i++)
        mm::map_page(p->as, va + i * mm::PAGE_SIZE, s->frames[i],
                     mm::PTE_USER | mm::PTE_WRITE | mm::PTE_NX | mm::PTE_SHARED);
    g_maps[slot] = {s, p->pid, va};
    s->maps++;
    memset(out, 0, sizeof *out);
    out->addr = va;
    out->size = s->size;
    return 0;
}

static void unmap_slot(proc::Process* p, Mapping& m, bool touch_tables) {
    Shm* s = m.shm;
    if (touch_tables && p->as && p->as != mm::kernel_space())
        for (size_t i = 0; i < s->npages; i++) mm::unmap_page(p->as, m.va + i * mm::PAGE_SIZE);
    m = {nullptr, 0, 0};
    s->maps--;
    maybe_free(s);
}

int shm_unmap(proc::Process* p, uint64_t addr) {
    sched::MutexGuard g(g_lock);
    for (auto& m : g_maps) {
        if (m.shm && m.pid == p->pid && m.va == addr) {
            unmap_slot(p, m, true);
            if (p->live_threads > 1) arch::tlb_shootdown();
            return 0;
        }
    }
    return -MOS_EINVAL;
}

int shm_grant(proc::Process* p, int id, int pid) {
    sched::MutexGuard g(g_lock);
    Shm* s = find(id);
    if (!s) return -MOS_ENOENT;
    if (s->creator != p->pid) return -MOS_EPERM;
    for (int& slot : s->grants)
        if (slot == pid) return 0;
    for (int& slot : s->grants) {
        if (!slot) {
            slot = pid;
            return 0;
        }
    }
    return -MOS_ENFILE;
}

int shm_release(proc::Process* p, int id) {
    sched::MutexGuard g(g_lock);
    Shm* s = find(id);
    if (!s || s->creator != p->pid) return -MOS_EPERM;
    s->creator = 0;
    maybe_free(s);
    return 0;
}

void shm_on_exit(proc::Process* p, bool exiting) {
    sched::MutexGuard g(g_lock);
    for (auto& m : g_maps)
        if (m.shm && m.pid == p->pid) unmap_slot(p, m, true); // the old image's mappings
    if (!exiting) return;
    for (auto* s : g_shm) {
        if (!s) continue;
        for (int& gr : s->grants)
            if (gr == p->pid) gr = 0;
        if (s->creator == p->pid) {
            s->creator = 0;
            maybe_free(s); // may clear the slot we are iterating: fine, the loop reads the next one
        }
    }
}

} // namespace ipc
