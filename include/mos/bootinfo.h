/* MOS boot protocol v1 - shared between stage2 (asm) and the kernel.
 * Keep offsets in sync with boot/stage2.asm (BI_* constants). */
#ifndef MOS_BOOTINFO_H
#define MOS_BOOTINFO_H

#include <stdint.h>

#define MOS_BOOTINFO_MAGIC 0x42534F4Du /* "MOSB" */
#define MOS_BOOTINFO_VERSION 1
#define MOS_BOOTINFO_PHYS 0x5000

#define MOS_E820_USABLE 1
#define MOS_E820_RESERVED 2
#define MOS_E820_ACPI_RECLAIM 3
#define MOS_E820_ACPI_NVS 4
#define MOS_E820_BAD 5

typedef struct __attribute__((packed)) {
    uint64_t base;
    uint64_t length;
    uint32_t type;
    uint32_t acpi_ext;
} mos_e820_entry;

typedef struct __attribute__((packed)) {
    uint32_t magic;          /* 0  */
    uint32_t version;        /* 4  */
    uint64_t kernel_start;   /* 8  physical */
    uint64_t kernel_end;     /* 16 physical, end of loaded image */
    uint32_t mmap_count;     /* 24 */
    uint32_t mmap_entry_size;/* 28 */
    uint64_t mmap_addr;      /* 32 physical */
    uint64_t fb_addr;        /* 40 physical, 0 if text mode */
    uint32_t fb_width;       /* 48 */
    uint32_t fb_height;      /* 52 */
    uint32_t fb_pitch;       /* 56 bytes per line */
    uint32_t fb_bpp;         /* 60 */
    uint32_t boot_drive;     /* 64 BIOS drive number */
    uint32_t flags;          /* 68 bit0: test mode */
    uint64_t font_addr;      /* 72 physical, 256 glyphs x 16 bytes (8x16), 0 if none */
} mos_bootinfo;

#define MOS_BOOT_FLAG_TEST 1u

#endif
