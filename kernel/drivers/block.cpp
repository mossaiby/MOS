#include "drivers/block.h"
#include "core/log.h"
#include "mm/mm.h"
#include "mos_common.h"
#include <mos/syscall.h>

namespace dev {

static BlockDevice* g_devs[32];
static int g_count;

int block_read(BlockDevice* d, uint64_t lba, uint32_t count, void* buf) {
    if (lba + count > d->sectors) return -MOS_EIO;
    if (d->parent) return block_read(d->parent, lba + d->offset, count, buf);
    return d->read(d, lba, count, buf);
}

int block_write(BlockDevice* d, uint64_t lba, uint32_t count, const void* buf) {
    if (lba + count > d->sectors) return -MOS_EIO;
    if (d->parent) return block_write(d->parent, lba + d->offset, count, buf);
    return d->write(d, lba, count, buf);
}

int dma_map(const void* buf, size_t len, DmaSeg* segs, int max) {
    uint64_t va = (uint64_t)buf;
    int n = 0;
    while (len) {
        uint64_t piece = mm::PAGE_SIZE - (va & (mm::PAGE_SIZE - 1));
        if (piece > len) piece = len;
        uint64_t pa;
        if (va >= mm::KERNEL_VMA) pa = mm::kernel_virt_to_phys((const void*)va);
        else if (va >= mm::DIRECT_MAP_BASE && va < mm::KERNEL_HEAP_BASE) pa = mm::virt_to_phys_direct((const void*)va);
        else if (va >= mm::KERNEL_HEAP_BASE) {
            pa = mm::translate(mm::kernel_space(), va);
            if (!pa) return -1;
        } else return -1; // user addresses: not pinned
        if (n && segs[n - 1].phys + segs[n - 1].len == pa && segs[n - 1].len + piece <= 0xFFFFFFFFu) {
            segs[n - 1].len += (uint32_t)piece;
        } else {
            if (n == max) return -1;
            segs[n++] = {pa, (uint32_t)piece};
        }
        va += piece;
        len -= piece;
    }
    return n;
}

struct __attribute__((packed)) MbrPart {
    uint8_t status;
    uint8_t chs1[3];
    uint8_t type;
    uint8_t chs2[3];
    uint32_t lba;
    uint32_t count;
};

static void scan_mbr(BlockDevice* d) {
    uint8_t* sec = (uint8_t*)mm::kmalloc(512);
    if (!sec) return;
    if (block_read(d, 0, 1, sec) == 0 && sec[510] == 0x55 && sec[511] == 0xAA) {
        auto* parts = (MbrPart*)(sec + 446);
        for (int i = 0; i < 4; i++) {
            if (!parts[i].type || !parts[i].count) continue;
            if ((uint64_t)parts[i].lba + parts[i].count > d->sectors) continue;
            auto* p = (BlockDevice*)mm::kcalloc(1, sizeof(BlockDevice));
            if (!p) break;
            kern::ksnprintf(p->name, sizeof p->name, "%sp%d", d->name, i + 1);
            p->sectors = parts[i].count;
            p->part_type = parts[i].type;
            p->parent = d;
            p->offset = parts[i].lba;
            block_register(p);
        }
    }
    mm::kfree(sec);
}

void block_register(BlockDevice* d) {
    if (g_count >= 32) return;
    g_devs[g_count++] = d;
    LOG("block", "%s: %lu sectors (%lu MiB)%s", d->name, d->sectors, d->sectors / 2048,
        d->part_type ? ", partition" : "");
    if (!d->parent && !d->part_type) scan_mbr(d); // whole disks (a RAM disk is a bare partition)
}

BlockDevice* block_find(const char* name) {
    for (int i = 0; i < g_count; i++)
        if (!strcmp(g_devs[i]->name, name)) return g_devs[i];
    return nullptr;
}

BlockDevice* block_find_partition(uint8_t type) {
    for (int i = 0; i < g_count; i++)
        if (g_devs[i]->part_type == type) return g_devs[i];
    return nullptr;
}

int block_count() { return g_count; }
BlockDevice* block_get(int i) { return i < g_count ? g_devs[i] : nullptr; }

} // namespace dev
