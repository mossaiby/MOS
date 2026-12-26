#!/usr/bin/env python3
"""Build an MBR-partitioned disk image from partition images (no boot code).

usage: mkdisk.py --out disk.img [--size-mb N] --part TYPE:IMAGE[:SECTORS] [--part ...]

Partitions are placed in order from LBA 2048, each aligned to 1 MiB; SECTORS (optional)
reserves more room than the image needs. TYPE is the MBR type byte (hex), e.g. 0c for a
FAT32 boot partition (Raspberry Pi firmware), 4d for MOSFS. IMAGE "swap" (with SECTORS)
makes an empty swap partition with the MOS swap header (type 82). The first partition is
marked active. Used for the AArch64 images (QEMU virt disk, Raspberry Pi SD card).
"""
import argparse, os, struct, sys

ALIGN = 2048

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    ap.add_argument("--size-mb", type=int, default=0, help="total size (default: just large enough)")
    ap.add_argument("--part", action="append", default=[], help="TYPE:IMAGE[:SECTORS]")
    a = ap.parse_args()
    if not 1 <= len(a.part) <= 4:
        sys.exit("mkdisk: 1 to 4 partitions")
    parts, lba = [], ALIGN
    for spec in a.part:
        f = spec.split(":")
        ptype, img = int(f[0], 16), f[1]
        if img == "swap" and len(f) < 3:
            sys.exit("mkdisk: a swap partition needs SECTORS")
        size = 0 if img == "swap" else os.path.getsize(img)
        sectors = (size + 511) // 512
        if len(f) > 2:
            if int(f[2]) < sectors:
                sys.exit("mkdisk: %s is larger than %s sectors" % (img, f[2]))
            sectors = int(f[2])
        parts.append((ptype, img, lba, sectors))
        lba = (lba + sectors + ALIGN - 1) // ALIGN * ALIGN
    total = max(lba, a.size_mb * 2048)
    if total > 0xFFFFFFFF:
        sys.exit("mkdisk: too large for MBR")
    mbr = bytearray(512)
    struct.pack_into("<I", mbr, 440, 0x534F4D21)  # disk signature
    for i, (ptype, img, start, sectors) in enumerate(parts):
        # CHS fields set to the "beyond 1024 cylinders" marker; LBA fields are what counts
        e = struct.pack("<B3sB3sII", 0x80 if i == 0 else 0, b"\xfe\xff\xff", ptype, b"\xfe\xff\xff", start, sectors)
        mbr[446 + 16 * i:446 + 16 * (i + 1)] = e
    mbr[510:512] = b"\x55\xaa"
    with open(a.out, "wb") as out:
        out.truncate(total * 512)
        out.write(mbr)
        for ptype, img, start, sectors in parts:
            out.seek(start * 512)
            if img == "swap":
                out.write(b"MOSSWAP1")  # include/mos/syscall.h MOS_SWAP_MAGIC
                continue
            with open(img, "rb") as src:
                while True:
                    b = src.read(1 << 20)
                    if not b:
                        break
                    out.write(b)
    print("mkdisk: %s, %d MiB, %s" % (a.out, total // 2048,
          ", ".join("type %02x at %d (%d MiB)" % (p[0], p[2], p[3] // 2048) for p in parts)))

if __name__ == "__main__":
    main()
