#!/usr/bin/env python3
"""Build the MOS manual for the root file system, and check what it covers.

  mkman.py build SRC_DIR OUT_DIR
      SRC_DIR holds manN/NAME.N pages in plain text (section headings at
      column 0, text indented by 7 spaces, at most 79 columns). Writes
      OUT_DIR/manN/NAME.N with a header and footer line added, and
      OUT_DIR/whatis: one line per name a page documents,
      "name<TAB>section<TAB>manN/PAGE.N<TAB>description", taken from the
      page's NAME section ("a, b, c - description"). man(1) reads it.

  mkman.py check SRC_DIR [--libc LIBC_A]... [--bins NAME...] [--syscalls HEADER]
      Fails (exit 1) when a public function or object of a libc archive,
      a program in /bin or a SYS_ number of the system call header has no
      page that names it, or when a page breaks the layout rules.
"""
import os
import re
import struct
import sys

WIDTH = 79
SECTION_TITLES = {
    "1": "MOS Commands",
    "2": "MOS System Calls",
    "3": "MOS Library Functions",
    "7": "MOS Overviews",
    "8": "MOS System Programs",
}
# Public symbols that need no page of their own: libc internals that must
# be global, and names documented under another heading.
EXEMPT = {
    "getauxval", "secure_getenv", "mos_vformat", "mos_vsnprintf", "environ",
    "stdin", "stdout", "stderr", "main", "errno",
    "mgui_ttf_plain",                       # set only by tools/mkfont
}


def pages(src):
    for d in sorted(os.listdir(src)):
        m = re.fullmatch(r"man(\d)", d)
        if not m:
            continue
        for f in sorted(os.listdir(os.path.join(src, d))):
            if f.endswith("." + m.group(1)):
                yield m.group(1), f, os.path.join(src, d, f)


def parse_name(path):
    """Return (names, description) from the NAME section."""
    lines = open(path, encoding="utf-8").read().split("\n")
    if not lines or lines[0] != "NAME":
        raise ValueError(f"{path}: the first line must be NAME")
    body = []
    for line in lines[1:]:
        if not line.strip():
            break
        body.append(line.strip())
    text = " ".join(body)
    if " - " not in text:
        raise ValueError(f"{path}: NAME needs 'names - description'")
    names, desc = text.split(" - ", 1)
    names = [n.strip() for n in names.split(",") if n.strip()]
    return names, desc.strip()


def lint(path):
    errors = []
    for i, line in enumerate(open(path, encoding="utf-8").read().split("\n"), 1):
        if len(line) > WIDTH:
            errors.append(f"{path}:{i}: longer than {WIDTH} columns")
        if "\t" in line:
            errors.append(f"{path}:{i}: tab character")
        if any(ord(c) > 126 for c in line):
            errors.append(f"{path}:{i}: not ASCII")
    return errors


def build(src, out):
    whatis = []
    errors = []
    for sec, fname, path in pages(src):
        errors += lint(path)
        names, desc = parse_name(path)
        page = fname[: -len(sec) - 1]
        head = f"{page.upper()}({sec})"
        title = SECTION_TITLES.get(sec, "MOS")
        gap = WIDTH - 2 * len(head) - len(title)
        left = gap // 2
        header = head + " " * left + title + " " * (gap - left) + head
        footer = "MOS" + " " * (WIDTH - 3 - len(head)) + head
        text = open(path, encoding="utf-8").read().rstrip("\n")
        os.makedirs(os.path.join(out, "man" + sec), exist_ok=True)
        with open(os.path.join(out, "man" + sec, fname), "w", encoding="ascii", newline="\n") as f:
            f.write(header + "\n\n" + text + "\n\n" + footer + "\n")
        rel = f"man{sec}/{fname}"
        seen = set()
        for n in [page] + names:
            if n not in seen:
                seen.add(n)
                whatis.append(f"{n}\t{sec}\t{rel}\t{desc}")
    if errors:
        sys.exit("\n".join(errors))
    with open(os.path.join(out, "whatis"), "w", encoding="ascii", newline="\n") as f:
        f.write("\n".join(whatis) + "\n")


def ar_members(path):
    data = open(path, "rb").read()
    if not data.startswith(b"!<arch>\n"):
        raise ValueError(f"{path}: not an ar archive")
    pos = 8
    while pos + 60 <= len(data):
        hdr = data[pos : pos + 60]
        name = hdr[:16].decode().strip()
        size = int(hdr[48:58].decode().strip())
        body = data[pos + 60 : pos + 60 + size]
        if name.startswith("#1/"):          # BSD long name
            n = int(name[3:])
            body = body[n:]
        if not name.startswith("/") or name.startswith("#1/"):
            yield body
        elif name not in ("/", "//", "/SYM64/") and body[:4] == b"\x7fELF":
            yield body
        pos += 60 + size + (size & 1)


def elf_globals(obj):
    """Defined global FUNC and OBJECT symbols of an ELF64 little-endian object."""
    if obj[:4] != b"\x7fELF" or obj[4] != 2 or obj[5] != 1:
        return []
    shoff, = struct.unpack_from("<Q", obj, 0x28)
    shentsize, shnum = struct.unpack_from("<HH", obj, 0x3A)
    secs = [struct.unpack_from("<IIQQQQIIQQ", obj, shoff + i * shentsize) for i in range(shnum)]
    out = []
    for s in secs:
        if s[1] != 2:                       # SHT_SYMTAB
            continue
        strtab = secs[s[6]]
        for off in range(s[4], s[4] + s[5], 24):
            st_name, st_info, _, st_shndx = struct.unpack_from("<IBBH", obj, off)
            bind, typ = st_info >> 4, st_info & 15
            if bind not in (1, 2) or typ not in (1, 2) or st_shndx == 0:
                continue
            start = strtab[4] + st_name
            end = obj.index(b"\0", start)
            out.append(obj[start:end].decode())
    return out


def check(src, libcs, bins, syscalls):
    documented = set()
    text = ""
    errors = []
    for sec, fname, path in pages(src):
        errors += lint(path)
        names, _ = parse_name(path)
        documented.add(fname[: -len(sec) - 1])
        documented.update(names)
        if sec == "2":
            text += open(path, encoding="utf-8").read()
    for lib in libcs:
        syms = set()
        for obj in ar_members(lib):
            syms.update(elf_globals(obj))
        missing = sorted(s for s in syms if not s.startswith("_") and s not in EXEMPT and s not in documented)
        if missing:
            errors.append(f"{os.path.basename(lib)}: no page names: " + " ".join(missing))
    missing = sorted(b for b in bins if b not in documented)
    if missing:
        errors.append("programs without a page: " + " ".join(missing))
    if syscalls:
        nums = re.findall(r"#define\s+SYS_(\w+)\s+\d+", open(syscalls, encoding="utf-8").read())
        missing = [n for n in nums if n != "COUNT" and not re.search(r"\b" + n + r"\b", text)]
        if missing:
            errors.append("system calls missing from section 2: " + " ".join(missing))
    if errors:
        print("\n".join(errors), file=sys.stderr)
        return 1
    print(f"man: {len(documented)} names documented, coverage complete")
    return 0


def main(argv):
    if len(argv) >= 3 and argv[0] == "build":
        build(argv[1], argv[2])
        return 0
    if len(argv) >= 2 and argv[0] == "check":
        libcs, bins, syscalls = [], [], None
        i = 2
        while i < len(argv):
            if argv[i] == "--libc":
                libcs.append(argv[i + 1])
                i += 2
            elif argv[i] == "--syscalls":
                syscalls = argv[i + 1]
                i += 2
            elif argv[i] == "--bins":
                i += 1
                while i < len(argv) and not argv[i].startswith("--"):
                    bins.append(argv[i])
                    i += 1
            else:
                sys.exit(f"mkman: unknown option {argv[i]}")
        return check(argv[1], libcs, bins, syscalls)
    sys.exit(__doc__)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
