// Block device abstraction (512-byte sectors) with MBR partition discovery.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace dev {

struct BlockDevice {
    char name[16];
    uint64_t sectors;
    uint8_t part_type;          // MBR type for partitions, 0 for whole disks
    BlockDevice* parent;        // whole disk for partitions
    uint64_t offset;            // first sector within parent
    // Whole-disk drivers implement these; partitions forward to the parent.
    int (*read)(BlockDevice* d, uint64_t lba, uint32_t count, void* buf);
    int (*write)(BlockDevice* d, uint64_t lba, uint32_t count, const void* buf);
    void* priv;
};

void block_register(BlockDevice* d);              // also scans the MBR of whole disks
BlockDevice* block_find(const char* name);
BlockDevice* block_find_partition(uint8_t type);  // first partition of that MBR type
int block_count();
BlockDevice* block_get(int i);
int block_read(BlockDevice* d, uint64_t lba, uint32_t count, void* buf);
int block_write(BlockDevice* d, uint64_t lba, uint32_t count, const void* buf);

// Zero-copy DMA: split a kernel virtual buffer (direct map, kernel image, heap or kernel
// stack) into physically contiguous segments. Returns the segment count, or -1 if part of the
// buffer is unmapped or it needs more than `max` segments (callers then use a bounce buffer).
struct DmaSeg {
    uint64_t phys;
    uint32_t len;
};
int dma_map(const void* buf, size_t len, DmaSeg* segs, int max);

void ata_init();   // probe the legacy IDE channels (bus-master DMA when available); needs PCI
void ahci_init();  // probe AHCI SATA controllers (sda, sdb, ...)
void nvme_init();  // probe NVMe controllers (nvme0n1, ...)
void nvme_shutdown(); // normal controller shutdown before power-off

} // namespace dev
