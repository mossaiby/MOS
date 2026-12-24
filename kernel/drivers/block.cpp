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

static BlockDevice* add_partition(BlockDevice* d, int index, uint64_t lba, uint64_t count, uint8_t type) {
    if (!count || lba + count > d->sectors || lba == 0) return nullptr;
    auto* p = (BlockDevice*)mm::kcalloc(1, sizeof(BlockDevice));
    if (!p) return nullptr;
    kern::ksnprintf(p->name, sizeof p->name, "%sp%d", d->name, index);
    p->sectors = count;
    p->part_type = type;
    p->parent = d;
    p->offset = lba;
    block_register(p);
    return p;
}

// GPT partition types we know, mapped onto the MBR type byte the rest of the kernel uses.
struct GptType {
    uint32_t d1;
    uint16_t d2, d3;
    uint8_t d4[8];
    uint8_t mbr;
};
static const GptType g_gpt_types[] = {
    {0xC12A7328, 0xF81F, 0x11D2, {0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B}, 0xEF}, // EFI system
    {0xEBD0A0A2, 0xB9E5, 0x4433, {0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7}, 0x07}, // Microsoft basic data
    {0x0FC63DAF, 0x8483, 0x4772, {0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4}, 0x83}, // Linux file system
    {0x0657FD6D, 0xA4AB, 0x43C4, {0x84, 0xE5, 0x09, 0x33, 0xC8, 0x4B, 0x4F, 0x4F}, 0x82}, // Linux swap
    {0xE3C9E316, 0x0B5C, 0x4DB8, {0x81, 0x7D, 0xF9, 0x2D, 0xF0, 0x02, 0x15, 0xAE}, 0x00}, // Microsoft reserved
    {0xDE94BBA4, 0x06D1, 0x4D40, {0xA1, 0x6A, 0xBF, 0xD5, 0x01, 0x79, 0xD6, 0xAC}, 0x27}, // Windows recovery
    {0x4D4F5346, 0x524F, 0x4F54, {0x8D, 0x4F, 0x53, 0x4D, 0x4F, 0x53, 0x46, 0x53}, 0x4D}, // MOSFS (MOS's own)
};

static uint8_t gpt_type_byte(const uint8_t* g) {
    bool zero = true;
    for (int i = 0; i < 16; i++) zero &= g[i] == 0;
    if (zero) return 0;
    for (const GptType& t : g_gpt_types) {
        uint8_t b[16];
        memcpy(b, &t.d1, 4);
        memcpy(b + 4, &t.d2, 2);
        memcpy(b + 6, &t.d3, 2);
        memcpy(b + 8, t.d4, 8);
        if (!memcmp(b, g, 16)) return t.mbr;
    }
    return 0xDA; // some other data partition: still probed for a file system
}

// GPT (behind a protective MBR): header at LBA 1, entries where it says. Only the primary
// table is read; its CRCs are not checked (a damaged table shows up as unknown partitions).
static bool scan_gpt(BlockDevice* d) {
    uint8_t* hdr = (uint8_t*)mm::kmalloc(512);
    if (!hdr) return false;
    bool ok = false;
    if (block_read(d, 1, 1, hdr) == 0 && !memcmp(hdr, "EFI PART", 8)) {
        uint64_t elba, first, last;
        uint32_t n, esz;
        memcpy(&first, hdr + 40, 8);
        memcpy(&last, hdr + 48, 8);
        memcpy(&elba, hdr + 72, 8);
        memcpy(&n, hdr + 80, 4);
        memcpy(&esz, hdr + 84, 4);
        if (esz >= 128 && esz <= 4096 && n && n <= 1024 && elba >= 2 && elba < d->sectors) {
            ok = true;
            uint32_t bytes = n * esz;
            uint32_t secs = (bytes + 511) / 512;
            uint8_t* ents = (uint8_t*)mm::kmalloc((size_t)secs * 512);
            if (ents && block_read(d, elba, secs, ents) == 0) {
                for (uint32_t i = 0; i < n; i++) {
                    const uint8_t* e = ents + (size_t)i * esz;
                    uint8_t type = gpt_type_byte(e);
                    if (!type) continue;
                    uint64_t s, t;
                    memcpy(&s, e + 32, 8);
                    memcpy(&t, e + 40, 8);
                    if (s < first || t > last || t < s) continue;
                    add_partition(d, (int)i + 1, s, t - s + 1, type);
                }
            }
            mm::kfree(ents);
        }
    }
    mm::kfree(hdr);
    return ok;
}

static void scan_mbr(BlockDevice* d) {
    uint8_t* sec = (uint8_t*)mm::kmalloc(512);
    if (!sec) return;
    if (block_read(d, 0, 1, sec)) {
        mm::kfree(sec);
        return;
    }
    // a file system boot sector on the whole disk (a "superfloppy" stick) also ends in 55 AA
    bool fs_boot = (sec[0] == 0xEB || sec[0] == 0xE9) && sec[11] == 0 && (sec[12] & 0x0E) &&
                   (!memcmp(sec + 3, "NTFS    ", 8) || !memcmp(sec + 54, "FAT", 3) || !memcmp(sec + 82, "FAT32", 5) ||
                    !memcmp(sec + 3, "EXFAT   ", 8));
    if (sec[510] == 0x55 && sec[511] == 0xAA && !fs_boot) {
        auto* parts = (MbrPart*)(sec + 446);
        bool gpt = false;
        for (int i = 0; i < 4; i++)
            if (parts[i].type == 0xEE) gpt = true;
        if (!gpt || !scan_gpt(d)) {
            for (int i = 0; i < 4; i++) {
                if (!parts[i].type || parts[i].type == 0xEE) continue;
                add_partition(d, i + 1, parts[i].lba, parts[i].count, parts[i].type);
            }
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
