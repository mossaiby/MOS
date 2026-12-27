#!/usr/bin/env python3
"""Build a GPT test disk with a FAT32, an ext4 and an NTFS partition (host mkfs tools),
each holding /hello.txt, for the kernel's foreign file system test. Afterwards
`check` runs the host checkers on the partitions and prints what MOS wrote.

    mkfsxdisk.py make  DISK FSXTOOL
    mkfsxdisk.py check DISK FSXTOOL
"""
import os, struct, subprocess, sys, tempfile, uuid, zlib

MiB = 1 << 20
SECTOR = 512
# (name, GPT type, size in MiB)
PARTS = [
    ("fat", "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7", 40),
    ("ext", "0FC63DAF-8483-4772-8E79-3D69D8477DE4", 40),
    ("ntfs", "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7", 40),
]
FIRST = 1 * MiB // SECTOR          # first usable LBA used (1 MiB aligned)
ENTRIES = 128


def layout():
    lba = FIRST
    out = []
    for name, typ, mb in PARTS:
        n = mb * MiB // SECTOR
        out.append((name, typ, lba, n))
        lba += n
    total = lba + 2048                 # room for the backup table
    return out, total


def run(*cmd, **kw):
    r = subprocess.run(list(cmd), capture_output=True, text=True, **kw)
    if r.returncode != 0:
        sys.exit("%s failed: %s%s" % (cmd[0], r.stdout, r.stderr))
    return r.stdout


def gpt_tables(parts, total):
    disk_guid = uuid.uuid4()
    ents = b""
    for i, (name, typ, lba, n) in enumerate(parts):
        label = name.encode("utf-16-le")[:72].ljust(72, b"\0")
        ents += uuid.UUID(typ).bytes_le + uuid.uuid4().bytes_le + struct.pack("<QQQ", lba, lba + n - 1, 0) + label
    ents = ents.ljust(ENTRIES * 128, b"\0")
    ecrc = zlib.crc32(ents) & 0xFFFFFFFF
    last_usable = total - 34

    def header(my, alt, elba):
        h = struct.pack("<8sIIIIQQQQ16sQIII", b"EFI PART", 0x10000, 92, 0, 0, my, alt, 34, last_usable,
                        disk_guid.bytes_le, elba, ENTRIES, 128, ecrc)
        crc = zlib.crc32(h) & 0xFFFFFFFF
        h = h[:16] + struct.pack("<I", crc) + h[20:]
        return h.ljust(SECTOR, b"\0")

    mbr = bytearray(SECTOR)
    mbr[446:462] = struct.pack("<B3sB3sII", 0, b"\0\2\0", 0xEE, b"\xff\xff\xff", 1, min(total - 1, 0xFFFFFFFF))
    mbr[510:512] = b"\x55\xaa"
    return bytes(mbr), header(1, total - 1, 2), header(total - 1, 1, total - 33), ents


def make(disk, fsxtool):
    parts, total = layout()
    tmp = tempfile.mkdtemp(prefix="fsxdisk-")
    with open(disk, "wb") as f:
        f.truncate(total * SECTOR)
    for name, typ, lba, n in parts:
        img = os.path.join(tmp, name + ".img")
        with open(img, "wb") as f:
            f.truncate(n * SECTOR)
        hello = os.path.join(tmp, "hello.txt")
        with open(hello, "w") as f:
            f.write("hello from %s\n" % name)
        if name == "fat":
            run("mkfs.fat", "-F", "32", "-n", "MOSFAT", img)
            run(fsxtool, img, "put", hello, "/hello.txt")
        elif name == "ext":
            src = os.path.join(tmp, "extroot")
            os.makedirs(src, exist_ok=True)
            os.replace(hello, os.path.join(src, "hello.txt"))
            run("mke2fs", "-q", "-F", "-t", "ext4", "-L", "MOSEXT", "-d", src, img)
        else:
            run("mkntfs", "-F", "-f", "-q", "-L", "MOSNTFS", img)
            run("ntfscp", "-f", img, hello, "/hello.txt")
        with open(img, "rb") as s, open(disk, "r+b") as d:
            d.seek(lba * SECTOR)
            d.write(s.read())
        os.remove(img)
    mbr, primary, backup, ents = gpt_tables(parts, total)
    with open(disk, "r+b") as d:
        d.write(mbr)
        d.write(primary)
        d.write(ents)
        d.seek((total - 33) * SECTOR)
        d.write(ents)
        d.seek((total - 1) * SECTOR)
        d.write(backup)


def check(disk, fsxtool):
    """Run the host checkers on every partition; print what MOS left in /mos."""
    parts, _ = layout()
    tmp = tempfile.mkdtemp(prefix="fsxdisk-")
    ok = True
    with open(disk, "rb") as d:
        for name, typ, lba, n in parts:
            img = os.path.join(tmp, name + ".img")
            d.seek(lba * SECTOR)
            with open(img, "wb") as f:
                f.write(d.read(n * SECTOR))
            if name == "fat":
                r = subprocess.run(["fsck.fat", "-n", img], capture_output=True, text=True)
                clean = r.returncode == 0
                content = subprocess.run([fsxtool, img, "cat", "/mos/renamed.txt"], capture_output=True).stdout
            elif name == "ext":
                r = subprocess.run(["e2fsck", "-fn", img], capture_output=True, text=True)
                clean = r.returncode == 0
                content = subprocess.run(["debugfs", "-R", "cat /mos/renamed.txt", img], capture_output=True).stdout
                # the ACL the kernel test set, as Linux reads it (user format: version 2, 8-byte entries)
                acl = os.path.join(tmp, "acl")
                subprocess.run(["debugfs", "-R", "ea_get -f %s /mos/renamed.txt system.posix_acl_access" % acl, img],
                               capture_output=True)
                want = struct.pack("<I", 2) + b"".join(struct.pack("<HHI", t, p, i) for t, p, i in
                                                       ((1, 6, 0), (2, 4, 1234), (4, 4, 0), (0x10, 4, 0), (0x20, 4, 0)))
                got = open(acl, "rb").read() if os.path.exists(acl) else b""
                if got != want:
                    clean = False
                    r.stdout += "ACL on /mos/renamed.txt: %s, expected %s\n" % (got.hex(), want.hex())
            else:
                r = subprocess.run(["ntfsfix", "-n", img], capture_output=True, text=True)
                clean = r.returncode == 0 and "processed successfully" in r.stdout
                content = subprocess.run(["ntfscat", img, "/mos/renamed.txt"], capture_output=True).stdout
            expect = bytes((i * 31 + 7) & 0xFF for i in range(100000))
            good = clean and content == expect
            ok &= good
            print("FSXDISK %s %s%s" % (name, "PASS" if good else "FAIL",
                                       "" if good else " (clean=%s, %d bytes read back) %s" %
                                       (clean, len(content), (r.stdout + r.stderr)[-600:])))
            os.remove(img)
    return ok


if __name__ == "__main__":
    if len(sys.argv) != 4 or sys.argv[1] not in ("make", "check"):
        sys.exit(__doc__)
    if sys.argv[1] == "make":
        make(sys.argv[2], sys.argv[3])
    else:
        sys.exit(0 if check(sys.argv[2], sys.argv[3]) else 1)
