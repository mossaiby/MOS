// Transport-independent block-layer test helpers (used by the disk and virtio tests).
#include "core/ktest.h"
#include "drivers/block.h"
#include "mm/mm.h"
#include "sched/sched.h"
#include "sched/sync.h"
#include "mos_common.h"

struct ParReader {
    dev::BlockDevice* d;
    uint64_t lba;
    uint8_t* buf;
    int result;
};
static sched::Semaphore g_par_done{0};
static void par_reader(void* arg) {
    auto* r = (ParReader*)arg;
    r->result = dev::block_read(r->d, r->lba, 512, r->buf);
    g_par_done.up();
}

bool block_parallel_check(dev::BlockDevice* d) {
    constexpr int N = 4;
    constexpr size_t SZ = 256 * 1024;
    ParReader rd[N];
    auto* ref = (uint8_t*)mm::kmalloc(SZ + 1);
    bool ok = ref;
    for (int i = 0; i < N; i++) {
        rd[i] = {d, 16384 + (uint64_t)i * 512, (uint8_t*)mm::kmalloc(SZ), -1};
        ok = ok && rd[i].buf;
    }
    if (!ok) return false;
    for (int i = 0; i < N; i++) sched::start(sched::create_kernel_thread("ktest-blk", par_reader, &rd[i]));
    for (int i = 0; i < N; i++) ok = g_par_done.down_timeout(20000) && ok;
    for (int i = 0; i < N; i++) {
        ok = ok && rd[i].result == 0 && dev::block_read(d, rd[i].lba, 512, ref) == 0 && memcmp(ref, rd[i].buf, SZ) == 0;
        mm::kfree(rd[i].buf);
    }
    if (!ok) kern::kprintf("  %s: parallel reads differ\n", d->name);
    uint8_t stackbuf[1024 + 8];
    bool sok = dev::block_read(d, 0, 2, stackbuf + 6) == 0 && stackbuf[6 + 510] == 0x55 && stackbuf[6 + 511] == 0xAA;
    bool ook = dev::block_read(d, 0, 1, ref + 1) == 0 && ref[1 + 510] == 0x55 && ref[1 + 511] == 0xAA;
    if (!sok || !ook) kern::kprintf("  %s: stack %d odd %d\n", d->name, sok, ook);
    mm::kfree(ref);
    return ok && sok && ook;
}
