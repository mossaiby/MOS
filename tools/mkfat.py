#!/usr/bin/env python3
"""mkfat: build a FAT16 file system image (EFI system partition) from a list of files.

    mkfat.py OUT.img SIZE_SECTORS HIDDEN_SECTORS DEST=SOURCE ...

DEST is an absolute path with 8.3 names (e.g. /EFI/BOOT/BOOTX64.EFI); directories are
created as needed. Files are stored contiguously. 512-byte sectors, 1 KiB clusters,
two FATs, 512 root entries. HIDDEN_SECTORS is the partition's start LBA."""
import struct
import sys

SECTOR = 512
SPC = 2                     # sectors per cluster
CLUSTER = SECTOR * SPC
ROOT_ENTRIES = 512


def name83(name):
    base, _, ext = name.upper().partition(".")
    if not (1 <= len(base) <= 8 and len(ext) <= 3):
        raise SystemExit("mkfat: %s is not an 8.3 name" % name)
    return base.ljust(8).encode() + ext.ljust(3).encode()


def dirent(name, attr, cluster, size):
    return struct.pack("<11sBBBHHHHHHHI", name, attr, 0, 0, 0, 0x5A21, 0, 0, 0, 0x5A21, cluster, size)


def main():
    out, total, hidden = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
    files = [a.split("=", 1) for a in sys.argv[4:]]
    root_secs = ROOT_ENTRIES * 32 // SECTOR
    # sectors per FAT: iterate until the cluster count fits
    fat_secs = 1
    while True:
        data_secs = total - 1 - 2 * fat_secs - root_secs
        clusters = data_secs // SPC
        if (clusters + 2) * 2 <= fat_secs * SECTOR:
            break
        fat_secs += 1
    if not 4085 <= clusters < 65525:
        raise SystemExit("mkfat: %d clusters is not FAT16" % clusters)
    data_start = 1 + 2 * fat_secs + root_secs
    fat = [0xFFF8, 0xFFFF] + [0] * clusters
    data = {}                     # cluster -> bytes
    next_cluster = [2]

    def alloc(nbytes):
        n = max(1, (nbytes + CLUSTER - 1) // CLUSTER)
        first = next_cluster[0]
        if first + n > clusters + 2:
            raise SystemExit("mkfat: image full")
        for i in range(n):
            fat[first + i] = first + i + 1 if i + 1 < n else 0xFFFF
        next_cluster[0] += n
        return first, n

    # directory tree: path tuple -> list of (name, attr, cluster, size); root = ()
    dirs = {(): []}
    dir_cluster = {(): 0}

    def ensure_dir(parts):
        if parts in dirs:
            return
        ensure_dir(parts[:-1])
        dirs[parts] = []
        dir_cluster[parts] = alloc(CLUSTER)[0]   # one cluster: 32 entries is plenty here
        dirs[parts[:-1]].append((name83(parts[-1]), 0x10, dir_cluster[parts], 0))

    for dest, src in files:
        parts = tuple(p for p in dest.split("/") if p)
        ensure_dir(parts[:-1])
        blob = open(src, "rb").read()
        first, n = alloc(len(blob))
        for i in range(n):
            data[first + i] = blob[i * CLUSTER:(i + 1) * CLUSTER]
        dirs[parts[:-1]].append((name83(parts[-1]), 0x20, first, len(blob)))

    img = bytearray(total * SECTOR)
    bs = struct.pack("<3s8sHBHBHHBHHHII", b"\xEB\x3C\x90", b"MOS     ", SECTOR, SPC, 1, 2, ROOT_ENTRIES,
                     total if total < 65536 else 0, 0xF8, fat_secs, 63, 255, hidden,
                     total if total >= 65536 else 0)
    bs += struct.pack("<BBBI11s8s", 0x80, 0, 0x29, 0x4D4F5321, b"MOS ESP    ", b"FAT16   ")
    img[0:len(bs)] = bs
    img[510:512] = b"\x55\xAA"
    fat_bytes = struct.pack("<%dH" % len(fat), *fat)
    for k in range(2):
        off = (1 + k * fat_secs) * SECTOR
        img[off:off + len(fat_bytes)] = fat_bytes
    for parts, entries in dirs.items():
        blob = b""
        if parts:   # "." and ".."
            parent = dir_cluster[parts[:-1]]
            blob += dirent(b".          ", 0x10, dir_cluster[parts], 0)
            blob += dirent(b"..         ", 0x10, parent, 0)
        for name, attr, cl, size in entries:
            blob += dirent(name, attr, cl, size)
        if parts:
            data[dir_cluster[parts]] = blob
        else:
            off = (1 + 2 * fat_secs) * SECTOR
            img[off:off + len(blob)] = blob
    for cl, blob in data.items():
        off = (data_start + (cl - 2) * SPC) * SECTOR
        img[off:off + len(blob)] = blob
    open(out, "wb").write(img)
    print("mkfat: %s: FAT16, %d clusters, %d file(s)" % (out, clusters, len(files)))


if __name__ == "__main__":
    main()
