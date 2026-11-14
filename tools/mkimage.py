#!/usr/bin/env python3
"""Build a bootable MOS raw disk image.

Layout (docs/BOOT.md): LBA 0 stage1 + MBR, LBA 1..63 stage2, LBA 64.. kernel,
LBA 16384.. MOSFS partition (MBR entry 0, type 0x4D)."""
import argparse
import struct
import sys

SECTOR = 512
STAGE2_LBA = 1
STAGE2_MAX = 63
KERNEL_LBA = 64
MOSFS_LBA = 16384
MOSFS_TYPE = 0x4D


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
    if KERNEL_LBA + ksectors > MOSFS_LBA:
        sys.exit("mkimage: kernel too large (%d sectors)" % ksectors)

    if a.vbe == "text":
        w = h = 0
    else:
        w, h = (int(x) for x in a.vbe.lower().split("x"))
    struct.pack_into("<IIHHHH", s2, 8, KERNEL_LBA, ksectors, w, h, 32, a.flags)

    total = a.size_mb * 1024 * 1024 // SECTOR
    if total <= MOSFS_LBA:
        sys.exit("mkimage: image too small")
    # MBR partition entry 0: MOSFS
    part = struct.pack("<B3sB3sII", 0x00, b"\xfe\xff\xff", MOSFS_TYPE, b"\xfe\xff\xff",
                       MOSFS_LBA, total - MOSFS_LBA)
    s1[446:462] = part
    s1[440:444] = b"MOS!"

    img = bytearray(total * SECTOR)
    img[0:SECTOR] = s1
    img[STAGE2_LBA * SECTOR:STAGE2_LBA * SECTOR + len(s2)] = s2
    img[KERNEL_LBA * SECTOR:KERNEL_LBA * SECTOR + len(kern)] = kern
    if a.mosfs:
        fs = open(a.mosfs, "rb").read()
        if len(fs) > (total - MOSFS_LBA) * SECTOR:
            sys.exit("mkimage: MOSFS image larger than partition")
        img[MOSFS_LBA * SECTOR:MOSFS_LBA * SECTOR + len(fs)] = fs
    with open(a.out, "wb") as f:
        f.write(img)
    print("mkimage: %s (%d MiB, kernel %d sectors, vbe %s, flags %d)"
          % (a.out, a.size_mb, ksectors, a.vbe, a.flags))


if __name__ == "__main__":
    main()
