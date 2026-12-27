#!/usr/bin/env python3
"""Build a bootable MOS raw disk image.

Layout (docs/BOOT.md): LBA 0 stage1 + MBR, LBA 1..63 stage2, LBA 64.. kernel,
LBA 6144..16383 EFI system partition (FAT16, MBR entry 1, type 0xEF; with --esp),
LBA 16384.. MOSFS partition (MBR entry 0, type 0x4D), then with --swap-mb a swap partition
at the end (MBR entry 2, type 0x82, with the MOS swap header).
The same image boots with a BIOS (MBR -> stage 2) and with UEFI (ESP -> BOOTX64.EFI)."""
import argparse
import struct
import sys

SECTOR = 512
STAGE2_LBA = 1
STAGE2_MAX = 63
KERNEL_LBA = 64
MOSFS_LBA = 16384
MOSFS_TYPE = 0x4D
ESP_LBA = 6144                  # the BIOS kernel may fill LBA 64..6143 (about 3 MiB)
ESP_SECTORS = MOSFS_LBA - ESP_LBA
ESP_TYPE = 0xEF
SWAP_TYPE = 0x82
SWAP_MAGIC = b"MOSSWAP1"  # include/mos/syscall.h MOS_SWAP_MAGIC


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--stage1", required=True)
    ap.add_argument("--stage2", required=True)
    ap.add_argument("--kernel", required=True)
    ap.add_argument("--mosfs", help="MOSFS partition image to embed")
    ap.add_argument("--out", required=True)
    ap.add_argument("--size-mb", type=int, default=64)
    ap.add_argument("--vbe", default="1024x768", help="WxH or 'text'")
    ap.add_argument("--flags", type=int, default=0)
    ap.add_argument("--swap-mb", type=int, default=0, help="swap partition at the end of the disk")
    ap.add_argument("--esp", help="FAT image of the EFI system partition (LBA %d, %d sectors)" % (ESP_LBA, ESP_SECTORS))
    a = ap.parse_args()

    s1 = bytearray(open(a.stage1, "rb").read())
    s2 = bytearray(open(a.stage2, "rb").read())
    kern = open(a.kernel, "rb").read()
    if len(s1) != SECTOR or s1[510:512] != b"\x55\xaa":
        sys.exit("mkimage: stage1 must be a 512-byte boot sector")
    if len(s2) > STAGE2_MAX * SECTOR or s2[4:8] != b"MOS2":
        sys.exit("mkimage: bad stage2")
    if kern[8:12] != b"MOSK":
        sys.exit("mkimage: kernel header magic missing")
    ksectors = (len(kern) + SECTOR - 1) // SECTOR
    limit = ESP_LBA if a.esp else MOSFS_LBA
    if KERNEL_LBA + ksectors > limit:
        sys.exit("mkimage: kernel too large (%d sectors, limit %d)" % (ksectors, limit - KERNEL_LBA))

    if a.vbe == "text":
        w = h = 0
    else:
        w, h = (int(x) for x in a.vbe.lower().split("x"))
    struct.pack_into("<IIHHHH", s2, 8, KERNEL_LBA, ksectors, w, h, 32, a.flags)

    total = a.size_mb * 1024 * 1024 // SECTOR
    swap = a.swap_mb * 1024 * 1024 // SECTOR
    swap_lba = total - swap
    if swap_lba <= MOSFS_LBA:
        sys.exit("mkimage: image too small")
    # MBR partition entry 0: MOSFS
    part = struct.pack("<B3sB3sII", 0x00, b"\xfe\xff\xff", MOSFS_TYPE, b"\xfe\xff\xff",
                       MOSFS_LBA, swap_lba - MOSFS_LBA)
    s1[446:462] = part
    if swap:  # MBR partition entry 2: swap space
        s1[478:494] = struct.pack("<B3sB3sII", 0x00, b"\xfe\xff\xff", SWAP_TYPE, b"\xfe\xff\xff",
                                  swap_lba, swap)
    if a.esp:  # MBR partition entry 1: EFI system partition
        s1[462:478] = struct.pack("<B3sB3sII", 0x00, b"\xfe\xff\xff", ESP_TYPE, b"\xfe\xff\xff",
                                  ESP_LBA, ESP_SECTORS)
    s1[440:444] = b"MOS!"

    img = bytearray(total * SECTOR)
    img[0:SECTOR] = s1
    img[STAGE2_LBA * SECTOR:STAGE2_LBA * SECTOR + len(s2)] = s2
    img[KERNEL_LBA * SECTOR:KERNEL_LBA * SECTOR + len(kern)] = kern
    if a.esp:
        esp = open(a.esp, "rb").read()
        if len(esp) > ESP_SECTORS * SECTOR:
            sys.exit("mkimage: ESP image larger than its partition")
        img[ESP_LBA * SECTOR:ESP_LBA * SECTOR + len(esp)] = esp
    if a.mosfs:
        fs = open(a.mosfs, "rb").read()
        if len(fs) > (swap_lba - MOSFS_LBA) * SECTOR:
            sys.exit("mkimage: MOSFS image larger than partition")
        img[MOSFS_LBA * SECTOR:MOSFS_LBA * SECTOR + len(fs)] = fs
    if swap:
        img[swap_lba * SECTOR:swap_lba * SECTOR + len(SWAP_MAGIC)] = SWAP_MAGIC
    with open(a.out, "wb") as f:
        f.write(img)
    print("mkimage: %s (%d MiB, kernel %d sectors, vbe %s, flags %d%s%s)"
          % (a.out, a.size_mb, ksectors, a.vbe, a.flags, ", BIOS + UEFI" if a.esp else "",
             ", swap %d MiB" % a.swap_mb if swap else ""))


if __name__ == "__main__":
    main()
