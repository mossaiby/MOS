#!/usr/bin/env python3
"""Boot a MOS image headless, optionally drive it through the QEMU monitor, save PNG screenshots.

  scripts/screenshot.py IMAGE OUT.png [--wait SECONDS] [--cmd "monitor command"]... [--shot OUT2.png]...

Commands and shots are executed in the order given, e.g.
  --wait 8 --shot a.png --cmd "mouse_move 10 10" --cmd "sendkey ctrl-alt-t" --wait 2 --shot b.png
"""
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib


def ppm_to_png(ppm, png):
    data = open(ppm, "rb").read()
    parts = data.split(b"\n", 3)
    w, h = map(int, parts[1].split())
    pix = parts[3]
    raw = b"".join(b"\x00" + pix[y * w * 3:(y + 1) * w * 3] for y in range(h))

    def chunk(t, d):
        c = struct.pack(">I", len(d)) + t + d
        return c + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)

    out = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
    out += chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b"")
    open(png, "wb").write(out)


def main():
    img, out = sys.argv[1], sys.argv[2]
    steps = []
    a = sys.argv[3:]
    i = 0
    while i < len(a):
        steps.append((a[i], a[i + 1]))
        i += 2
    extra = [v for k, v in steps if k == "--qemu"]
    steps = [st for st in steps if st[0] != "--qemu"]
    if not any(s[0] == "--shot" for s in steps):
        steps.append(("--wait", "8"))
        steps.append(("--shot", out))
    tmp = tempfile.mkdtemp()
    disk = os.path.join(tmp, "disk.img")
    shutil.copyfile(img, disk)
    sock = os.path.join(tmp, "mon.sock")
    qemu = subprocess.Popen(["qemu-system-x86_64", "-machine", "pc", "-smp", "2", "-m", "512M",
                             "-drive", "file=%s,format=raw,if=ide" % disk, "-display", "none",
                             "-serial", "file:" + os.path.join(tmp, "serial.log"),
                             "-monitor", "unix:%s,server,nowait" % sock, "-no-reboot"] + " ".join(extra).split())
    for _ in range(50):
        if os.path.exists(sock):
            break
        time.sleep(0.1)
    s = socket.socket(socket.AF_UNIX)
    s.connect(sock)
    s.settimeout(0.5)

    def mon(cmd):
        s.sendall((cmd + "\n").encode())
        time.sleep(0.3)
        try:
            s.recv(65536)
        except socket.timeout:
            pass

    for kind, val in steps:
        if kind == "--wait":
            time.sleep(float(val))
        elif kind == "--cmd":
            mon(val)
        elif kind == "--shot":
            ppm = os.path.join(tmp, "s.ppm")
            mon("screendump " + ppm)
            time.sleep(0.5)
            ppm_to_png(ppm, val)
            print("saved", val)
    mon("quit")
    qemu.wait(timeout=10)
    print(open(os.path.join(tmp, "serial.log"), errors="replace").read()[-600:])


if __name__ == "__main__":
    main()
