#!/usr/bin/env python3
"""Pack a kernel into the ELF format Sony's 2012 bootloader (s1boot) loads from the Kernel
partition and, it is hoped, from `fastboot boot`: an ELF32 header with OS ABI 0x61 and one
program header per part, the parts packed back to back from offset 0x1000.

  kernel     PT_LOAD at its load address (also the entry), flags 0
  ramdisk    PT_LOAD, flags 0x80000000 (gzip cpio; an empty one if none is given)
  RPM        PT_LOAD, flags 0x01000000: the RPM processor's firmware, copied from an
             existing Sony ELF (--rpm-from, the phone's own Kernel partition). It is
             Qualcomm's and stays out of the repository.
  cmdline    PT_NOTE, flags 0x20000000

mksonyelf.py -o OUT --kernel FILE [--addr 0x80208000] [--ramdisk FILE] [--ramdisk-addr
             0x81900000] [--rpm-from SONY_ELF] [--cmdline TEXT] [--format sony|android]

--format android writes a classic Android boot image (version 0, 2 KiB pages) with the same
kernel, ramdisk and command line instead, for bootloaders that take only that format.
"""
import argparse, gzip, io, struct, sys

ELF_HDR, PHDR = 0x34, 0x20
DATA_OFF = 0x1000


def empty_initramfs():
    # a newc cpio archive holding only the trailer, gzipped
    name = b"TRAILER!!!\0"
    hdr = b"070701" + b"".join(b"%08X" % v for v in
                               (0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, len(name), 0)) + name
    hdr += b"\0" * (-len(hdr) % 4)
    hdr += b"\0" * (-len(hdr) % 512)
    out = io.BytesIO()
    with gzip.GzipFile(fileobj=out, mode="wb", mtime=0) as g:
        g.write(hdr)
    return out.getvalue()


def rpm_segment(path):
    d = open(path, "rb").read()
    if d[:4] != b"\x7fELF" or d[4] != 1:
        sys.exit("mksonyelf: %s is not an ELF32 file" % path)
    phoff, = struct.unpack_from("<I", d, 0x1c)
    phnum, = struct.unpack_from("<H", d, 0x2c)
    for i in range(phnum):
        t, off, va, pa, fsz, msz, flags, al = struct.unpack_from("<8I", d, phoff + i * PHDR)
        if t == 1 and flags == 0x01000000:
            return pa, d[off:off + fsz]
    sys.exit("mksonyelf: no RPM segment (flags 0x01000000) in %s" % path)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-o", required=True)
    ap.add_argument("--kernel", required=True)
    ap.add_argument("--addr", type=lambda s: int(s, 0), default=0x80208000)
    ap.add_argument("--ramdisk")
    ap.add_argument("--ramdisk-addr", type=lambda s: int(s, 0), default=0x81900000)
    ap.add_argument("--rpm-from")
    ap.add_argument("--cmdline", default="")
    ap.add_argument("--format", choices=("sony", "android"), default="sony")
    a = ap.parse_args()
    if a.format == "android":
        return android(a)

    parts = [(1, a.addr, 0, open(a.kernel, "rb").read())]
    rd = open(a.ramdisk, "rb").read() if a.ramdisk else empty_initramfs()
    parts.append((1, a.ramdisk_addr, 0x80000000, rd))
    if a.rpm_from:
        addr, blob = rpm_segment(a.rpm_from)
        parts.append((1, addr, 0x01000000, blob))
    parts.append((4, 0, 0x20000000, a.cmdline.encode() + b"\n"))

    ident = b"\x7fELF\x01\x01\x01\x61" + b"\0" * 8
    hdr = ident + struct.pack("<HHIIIIIHHHHHH", 2, 40, 1, a.addr, ELF_HDR, 0, 0,
                              ELF_HDR, PHDR, len(parts), 0, 0, 0)
    off, phdrs, body = DATA_OFF, b"", b""
    for t, addr, flags, blob in parts:
        phdrs += struct.pack("<8I", t, off, addr, addr, len(blob), len(blob), flags, 0)
        off += len(blob)
        body += blob
    head = hdr + phdrs
    with open(a.o, "wb") as f:
        f.write(head + b"\0" * (DATA_OFF - len(head)) + body)


def android(a):
    page = 2048
    kernel = open(a.kernel, "rb").read()
    rd = open(a.ramdisk, "rb").read() if a.ramdisk else empty_initramfs()
    cmd = a.cmdline.encode()
    if len(cmd) > 511:
        sys.exit("mksonyelf: command line too long for an Android boot image")
    base = a.addr & ~0xfffff
    hdr = b"ANDROID!" + struct.pack("<10I", len(kernel), a.addr, len(rd), a.ramdisk_addr,
                                    0, base + 0xf00000, base + 0x100, page, 0, 0)
    hdr += b"\0" * 16 + cmd + b"\0" * (512 - len(cmd)) + b"\0" * 32
    pad = lambda b: b + b"\0" * (-len(b) % page)
    with open(a.o, "wb") as f:
        f.write(pad(hdr) + pad(kernel) + pad(rd))


if __name__ == "__main__":
    main()
