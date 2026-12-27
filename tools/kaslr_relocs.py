#!/usr/bin/env python3
"""Build the KASLR relocation table of a MOS kernel.

The kernel is linked with --emit-relocs. This reads the relocations of its loaded
sections, keeps the absolute ones whose stored value is a kernel-image address
(those must move with the image), and writes the image offsets of those words into
the kernel's .kaslr section, in the flat image file:

    u32 magic 'KRLC', u32 count64, u32 count32, u32 reserved,
    u32 offsets of 64-bit words [count64], u32 offsets of 32-bit words [count32]

(offsets are from the image base; 32-bit words are sign-extended addresses,
x86_64 R_X86_64_32S.) The boot code adds the slide to each word before it runs at
the randomized address.

usage: kaslr_relocs.py kernel.elf image.bin
       kaslr_relocs.py --size kernel.elf

The .kaslr section is sized at link time (the linker script's __kaslr_size, from
--defsym): the kernel is linked once with a small table, --size prints the bytes the
table needs (rounded up to 4 KiB), and the final link uses that. The relocations are
the same in both links, so the count does not change.
"""
import struct
import sys

R_X86_64_64, R_X86_64_32, R_X86_64_32S = 1, 10, 11
R_AARCH64_ABS64, R_AARCH64_ABS32 = 257, 258
# relative or GOT-free types that move with the image: nothing to do
X86_PCREL = {2, 4, 24, 26, 41, 42}           # PC32, PLT32, PC64, GOTPC64?, GOTPCRELX, REX_GOTPCRELX
A64_PCREL = set(range(259, 262)) | set(range(273, 300)) | {311, 312}  # PREL*, ADR/LD/branch, TLS-free
A64_ABS_MOVW = set(range(263, 271))         # MOVW_UABS_*/SABS_*: not supported

MAGIC = 0x434C524B  # 'KRLC'


def fail(msg):
    sys.exit("kaslr_relocs: " + msg)


def main():
    size_only = len(sys.argv) == 3 and sys.argv[1] == "--size"
    if len(sys.argv) != 3:
        fail("usage: kaslr_relocs.py kernel.elf image.bin | --size kernel.elf")
    elf = open(sys.argv[2] if size_only else sys.argv[1], "rb").read()
    if elf[:4] != b"\x7fELF" or elf[4] != 2:
        fail("not an ELF64 file")
    machine = struct.unpack_from("<H", elf, 18)[0]
    shoff, = struct.unpack_from("<Q", elf, 0x28)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", elf, 0x3A)
    secs = []
    for i in range(shnum):
        name, typ, flags, addr, off, size, link, info, align, entsize = struct.unpack_from(
            "<IIQQQQIIQQ", elf, shoff + i * shentsize)
        secs.append(dict(name=name, type=typ, flags=flags, addr=addr, off=off, size=size,
                         link=link, info=info, entsize=entsize))
    strtab = secs[shstrndx]

    def secname(s):
        o = strtab["off"] + s["name"]
        return elf[o:elf.index(b"\0", o)].decode()

    for s in secs:
        s["n"] = secname(s)
    symtab = next((s for s in secs if s["type"] == 2), None)
    if not symtab:
        fail("no symbol table")
    syms = []
    for i in range(symtab["size"] // 24):
        name, info, other, shndx, value, size = struct.unpack_from("<IBBHQQ", elf, symtab["off"] + i * 24)
        syms.append((shndx, value))
    strs = secs[symtab["link"]]

    def symval(name):
        for i in range(symtab["size"] // 24):
            n, = struct.unpack_from("<I", elf, symtab["off"] + i * 24)
            o = strs["off"] + n
            if elf[o:elf.index(b"\0", o)].decode() == name:
                return syms[i][1]
        fail("symbol %s not found" % name)

    base = symval("_start")
    end = symval("__kernel_end")
    kstart, kend = symval("__kaslr_start"), symval("__kaslr_end")

    def in_image(v):
        return base <= v < end + 1

    alloc = [s for s in secs if s["flags"] & 2 and s["type"] in (1, 14, 15)]  # PROGBITS, INIT/FINI_ARRAY

    def read_at(addr, n):
        for s in alloc:
            if s["addr"] <= addr and addr + n <= s["addr"] + s["size"]:
                return elf[s["off"] + addr - s["addr"]:s["off"] + addr - s["addr"] + n]
        fail("relocation at %#x outside loaded sections" % addr)

    w64, w32 = set(), set()
    for rs in secs:
        if rs["type"] != 4:  # RELA
            continue
        target = secs[rs["info"]]
        if not target["flags"] & 2 or target["n"] == ".kaslr":
            continue
        for i in range(rs["size"] // 24):
            r_off, r_info, r_add = struct.unpack_from("<QQq", elf, rs["off"] + i * 24)
            typ, sym = r_info & 0xFFFFFFFF, r_info >> 32
            if machine == 62:
                if typ in X86_PCREL or typ == 0:
                    continue
                if typ == R_X86_64_64:
                    v, = struct.unpack("<Q", read_at(r_off, 8))
                    if in_image(v):
                        w64.add(r_off - base)
                elif typ == R_X86_64_32S:
                    v, = struct.unpack("<i", read_at(r_off, 4))
                    if in_image(v & 0xFFFFFFFFFFFFFFFF):
                        w32.add(r_off - base)
                elif typ == R_X86_64_32:
                    pass  # zero-extended: a physical address or constant, never an image address
                else:
                    fail("unsupported x86_64 relocation type %d at %#x" % (typ, r_off))
            elif machine == 183:
                if typ in A64_PCREL or typ == 0:
                    continue
                if typ == R_AARCH64_ABS64:
                    v, = struct.unpack("<Q", read_at(r_off, 8))
                    if in_image(v):
                        w64.add(r_off - base)
                elif typ == R_AARCH64_ABS32:
                    pass
                else:
                    fail("unsupported aarch64 relocation type %d at %#x" % (typ, r_off))
            else:
                fail("unsupported machine %d" % machine)

    if machine == 183:
        # aarch64 patches them with the MMU off, where every access must be aligned
        bad = [o for o in w64 if (base + o) % 8]
        if bad:
            fail("unaligned 64-bit address word at %#x" % (base + bad[0]))
    table = struct.pack("<IIII", MAGIC, len(w64), len(w32), 0)
    table += b"".join(struct.pack("<I", o) for o in sorted(w64))
    table += b"".join(struct.pack("<I", o) for o in sorted(w32))
    if size_only:
        print((len(table) + 4095) // 4096 * 4096)
        return
    room = kend - kstart
    if len(table) > room:
        fail(".kaslr section too small: need %d bytes, have %d" % (len(table), room))
    img = bytearray(open(sys.argv[2], "rb").read())
    off = kstart - base
    if off + room > len(img):
        fail("image file shorter than the .kaslr section")
    img[off:off + len(table)] = table
    open(sys.argv[2], "wb").write(img)
    print("kaslr: %d 64-bit and %d 32-bit relocations (%d of %d bytes)" % (len(w64), len(w32), len(table), room))


if __name__ == "__main__":
    main()
