/* MOS boot protocol - shared between the loaders (BIOS stage2 in asm, UEFI loader in C)
 * and the kernel. Keep offsets in sync with boot/x86_64/bios/stage2.asm (BI_* constants).
 * Version 1: BIOS stage 2. Version 2 adds rsdp (UEFI loader). Version 3 (UEFI loader) adds the
 * AP start-up page and the RAM disk; the kernel accepts all three. */
#ifndef MOS_BOOTINFO_H
#define MOS_BOOTINFO_H

#include <stdint.h>

#define MOS_BOOTINFO_MAGIC 0x42534F4Du /* "MOSB" */
#define MOS_BOOTINFO_VERSION 3      /* highest version the kernel understands */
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
    uint64_t rsdp;           /* 80 physical ACPI RSDP (v2; 0 = scan the BIOS areas) */
    uint32_t firmware;       /* 88 MOS_FIRMWARE_* (v2) */
    uint32_t ap_trampoline;  /* 92 physical page below 1 MiB for the AP start-up code (v3; 0 = 0x8000) */
    uint64_t ramdisk_addr;   /* 96 physical copy of the MOSFS partition (v3; 0 = none) */
    uint64_t ramdisk_size;   /* 104 bytes */
} mos_bootinfo;

#define MOS_FIRMWARE_BIOS 0
#define MOS_FIRMWARE_UEFI 1
#define MOS_FIRMWARE_DT   2  /* device tree (ARM: QEMU virt, Raspberry Pi firmware) */

#define MOS_BOOT_FLAG_TEST     1u
#define MOS_BOOT_FLAG_NOSPLASH 2u  /* show the kernel log at boot, not the splash screen */

#endif
