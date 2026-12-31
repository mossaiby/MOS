#!/usr/bin/env python3
"""MOS automated test runner.

  tests/run_tests.py [--platform x86_64-pc|aarch64-virt|aarch64-rpi3|armv7-virt|all] [--build-type debug]

1. Host unit tests (tests/host/*, built with the host compiler) and the foreign file system tests.
2. On every platform: a boot of the test image (the kernel runs its KTEST suites and the
   user-space ones, then exits QEMU through the test-harness exit), a shell session over the
   serial console, reboot and power button, and power cuts with journal recovery. The PC
   also boots its test image on many machine configurations (chipsets, disks, UEFI, NVMe).

Results are named <test>@<platform>. Writes build/test-report.md and exits non-zero on any
failure."""
import argparse
import atexit
import contextlib
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time

class CpuBudget:
    """Limits the virtual CPUs running at once: on an overloaded host the machines run slowly
    enough to hit their timeouts. It also keeps the two 8-CPU, 3 GiB machines apart."""
    def __init__(self, total):
        self.free = self.total = total
        self.cond = threading.Condition()

    @contextlib.contextmanager
    def take(self, n):
        n = min(n, self.total)
        with self.cond:
            self.cond.wait_for(lambda: self.free >= n)
            self.free -= n
        try:
            yield
        finally:
            with self.cond:
                self.free += n
                self.cond.notify_all()


ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


class Result:
    def __init__(self, name, subsystem, ok, details=""):
        self.name, self.subsystem, self.ok, self.details = name, subsystem, ok, details


def run_host_tests(build, results):
    exe = os.path.join(build, "host-tests")
    r = subprocess.run(["make", "-s", exe], cwd=ROOT, capture_output=True, text=True)
    if r.returncode != 0:
        results.append(Result("host-tests-build", "host", False, r.stderr[-2000:]))
        return
    r = subprocess.run([exe], cwd=ROOT, capture_output=True, text=True, timeout=120)
    for line in r.stdout.splitlines():
        m = re.match(r"HTEST (\S+) (\S+) (PASS|FAIL)(.*)", line)
        if m:
            results.append(Result(m.group(2), m.group(1), m.group(3) == "PASS", m.group(4).strip()))
    if r.returncode != 0 and not any(not x.ok for x in results):
        results.append(Result("host-tests", "host", False, "exit %d" % r.returncode))
    # the ACPI AML interpreter (kernel/acpi/aml.cpp) on hand-assembled AML
    exe = os.path.join(build, "aml-test")
    r = subprocess.run(["make", "-s", exe], cwd=ROOT, capture_output=True, text=True)
    if r.returncode != 0:
        results.append(Result("aml-test-build", "aml", False, r.stderr[-2000:]))
    else:
        r = subprocess.run([exe], cwd=ROOT, capture_output=True, text=True, timeout=120)
        if not any(re.match(r"HTEST aml \S+ PASS", l) for l in r.stdout.splitlines()):
            results.append(Result("interpreter", "aml", False, (r.stdout + r.stderr)[-2000:]))
        else:
            results.append(Result("interpreter", "aml", True, r.stdout.strip().splitlines()[-1][len("HTEST aml interpreter PASS "):]))
    # image decoders (libgui/image.c) against references Pillow made (tests/mkimages.py)
    exe = os.path.join(build, "image-test")
    r = subprocess.run(["make", "-s", exe], cwd=ROOT, capture_output=True, text=True)
    if r.returncode != 0:
        results.append(Result("image-test-build", "image", False, r.stderr[-2000:]))
        return
    r = subprocess.run([exe, os.path.join(ROOT, "tests", "images")], cwd=ROOT, capture_output=True, text=True, timeout=120)
    n = 0
    for line in r.stdout.splitlines():
        m = re.match(r"HTEST (\S+) (\S+) (PASS|FAIL)(.*)", line)
        if m:
            n += 1
            results.append(Result(m.group(2), m.group(1), m.group(3) == "PASS", m.group(4).strip()))
    if not n:
        results.append(Result("image-test", "image", False, "exit %d" % r.returncode))


FSXTOOL = None   # host build of the foreign file system drivers (set by main)


def run_fsx_tests(results):
    if not FSXTOOL:
        results.append(Result("fsx-build", "fsx", False, "fsxtool did not build"))
        return
    r = subprocess.run(["bash", os.path.join(ROOT, "tests", "fsx_test.sh"), FSXTOOL, "all"], cwd=ROOT,
                       capture_output=True, text=True, timeout=1200)
    n = 0
    for m in re.finditer(r"^FSX (\S+) (PASS|FAIL)(.*)", r.stdout, re.M):
        results.append(Result(m.group(1), "fsx", m.group(2) == "PASS", m.group(3).strip(": ")))
        n += 1
    if not n or r.returncode:
        results.append(Result("fsx-tests", "fsx", False, "exit %d %s" % (r.returncode, (r.stdout + r.stderr)[-400:])))


SECURE_CPU = "qemu64,+apic,+smep,+smap,+rdrand"
LAPTOP_CPU = "EPYC-Milan,+x2apic"   # AMD Zen 3, like the Ryzen 7 5800U (x2APIC, SMEP/SMAP, RDRAND, PAT)
OVMF_CODE = "/usr/share/OVMF/OVMF_CODE_4M.fd"   # UEFI firmware (Debian/Ubuntu package ovmf)
OVMF_VARS = "/usr/share/OVMF/OVMF_VARS_4M.fd"   # SMEP/SMAP/RDRAND enabled (TCG supports them)
# AArch64 UEFI firmware (Debian/Ubuntu package qemu-efi-aarch64, or scripts/toolchain.sh)
AAVMF_DIR = next((d for d in (os.path.expanduser("~/mos-tools/root/usr/share/AAVMF"), "/usr/share/AAVMF")
                  if os.path.exists(os.path.join(d, "AAVMF_VARS.fd"))), None)
AAVMF_CODE = AAVMF_DIR and next((os.path.join(AAVMF_DIR, n) for n in ("AAVMF_CODE.no-secboot.fd", "AAVMF_CODE.fd")
                                 if os.path.exists(os.path.join(AAVMF_DIR, n))), None)
AAVMF_VARS = AAVMF_DIR and os.path.join(AAVMF_DIR, "AAVMF_VARS.fd")


BIG_CPUS = 40
# Disk images and serial logs of running machines. The build tree may be on /mnt/<drive>, where
# every guest disk write and log character is a round trip to Windows: boots took minutes.
# MOS_TEST_KEEP=1 keeps them (the runner prints where).
WORK = tempfile.mkdtemp(prefix="mos-test-")
if os.environ.get("MOS_TEST_KEEP"):
    print("test work directory kept: " + WORK, flush=True)
else:
    atexit.register(shutil.rmtree, WORK, ignore_errors=True)
HARD_LIMIT = 600   # seconds for one test boot


def usb_input_injector(log_path, qmp_path, deadline, hotplug=None):
    """Drive the kernel's USB tests through QMP, each when the serial log asks for it:
    on USB-INPUT-READY (usb_hid_reports) inject a key press into the USB keyboard and an
    absolute move into the USB tablet; with `hotplug` (device_add arguments for a usb-storage
    stick whose drive is already defined), plug it in on USB-HOTPLUG-ADD and unplug it on
    USB-HOTPLUG-REMOVE (usb_hotplug). (No "device" argument on input-send-event: with
    -display none QEMU 10 aborts on it; QEMU routes the events to the USB keyboard and tablet,
    its most recently activated keyboard/absolute handlers.)"""
    import json
    import socket
    f = None

    def cmd(obj):
        f.write(json.dumps(obj) + "\n")
        f.flush()
        while True:                                    # skip asynchronous events
            reply = json.loads(f.readline())
            if "return" in reply or "error" in reply:
                return reply

    def inject():
        for down in (True, False):
            cmd({"execute": "input-send-event", "arguments": {"events": [
                {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": "x"}}}]}})
            time.sleep(0.1)
        cmd({"execute": "input-send-event", "arguments": {"events": [
            {"type": "abs", "data": {"axis": "x", "value": 20000}},
            {"type": "abs", "data": {"axis": "y", "value": 10000}}]}})

    steps = [("USB-INPUT-READY", inject)]
    if hotplug:
        steps += [("USB-HOTPLUG-ADD", lambda: cmd({"execute": "device_add", "arguments": hotplug})),
                  ("USB-HOTPLUG-REMOVE", lambda: cmd({"execute": "device_del", "arguments": {"id": hotplug["id"]}}))]
    done = set()
    try:
        while time.time() < deadline and len(done) < len(steps):
            try:
                log = open(log_path, errors="replace").read()
            except OSError:
                log = ""
            for marker, action in steps:
                if marker in done or marker not in log:
                    continue
                if f is None:
                    s = socket.socket(socket.AF_UNIX)
                    s.connect(qmp_path)
                    f = s.makefile("rw")
                    f.readline()                       # greeting
                    cmd({"execute": "qmp_capabilities"})
                action()
                done.add(marker)
            time.sleep(0.2)
    except (OSError, ValueError):
        pass


def hotplug_stick(path, bus, port):
    """QEMU arguments defining a USB stick's drive (no device yet), and the device_add
    arguments that plug it in on `bus` at `port`."""
    usb_stick(path)
    return (["-drive", "if=none,id=hpdrive,format=raw,file=%s" % path],
            {"driver": "usb-storage", "id": "hpstick", "drive": "hpdrive", "bus": bus, "port": port})


def kaslr_ok(log, arch):
    """The boot log's kernel address is a randomized one (and so are the kernel's heap, MMIO
    and stack areas, kaslr_regions_ok): x86_64 links the kernel at
    0xffffffff80100000 and moves it into the top GiB, aarch64 links it at 0xffffffff80000000
    and moves it 2 MiB or more within that GiB (2 MiB-aligned either way)."""
    m = re.search(r"^\[kaslr\] kernel at ([0-9a-f]+) \(slide ([0-9a-f]+)\)", log, re.M)
    if not m:
        return False
    addr, slide = int(m.group(1), 16), int(m.group(2), 16)
    if slide == 0 or slide % 0x200000:
        return False
    if arch == "x86_64":
        image_ok = addr == 0xffffffff80100000 + slide and addr >= 0xffffffffc0100000
    else:
        image_ok = addr == 0xffffffff80000000 + slide and addr < 0xffffffffc0000000
    return image_ok and kaslr_regions_ok(log)


def kaslr_regions_ok(log):
    """The heap, MMIO and stack areas start at 2 MiB-aligned offsets inside their windows
    (kernel/mm/mm.h), and not all three at the window bases."""
    m = re.search(r"^\[kaslr\] heap at ([0-9a-f]+), mmio at ([0-9a-f]+), stacks at ([0-9a-f]+)", log, re.M)
    if not m:
        return False
    windows = [(0xffffc00000000000, 8 << 40), (0xffffd00000000000, 4 << 40), (0xffffe00000000000, 16 << 40)]
    offsets = [int(v, 16) - base for v, (base, _) in zip(m.groups(), windows)]
    if any(o < 0 or o >= size or o % 0x200000 for o, (_, size) in zip(offsets, windows)):
        return False
    return any(offsets)


def wav_tone(path):
    """The usb_audio_output test's tone in QEMU's WAV recording: (ok, detail). Expects about a
    second of 1 kHz on the left channel with the right one at half its amplitude."""
    try:
        data = open(path, "rb").read()
    except OSError:
        return False, "no WAV file"
    if data[:4] != b"RIFF" or data[8:12] != b"WAVE":
        return False, "not a WAV file"
    pos, fmt, pcm = 12, None, None
    while pos + 8 <= len(data):
        cid, size = data[pos:pos + 4], struct.unpack_from("<I", data, pos + 4)[0]
        if cid == b"fmt ":
            fmt = struct.unpack_from("<HHIIHH", data, pos + 8)
        elif cid == b"data":
            pcm = data[pos + 8:pos + 8 + size] if size else data[pos + 8:]   # 0: header not finalised
            break
        pos += 8 + size + (size & 1)
    if not fmt or pcm is None or fmt[0] != 1 or fmt[1] != 2 or fmt[2] != 48000 or fmt[5] != 16:
        return False, "unexpected WAV format %s" % (fmt,)
    n = len(pcm) // 4
    frames = struct.unpack_from("<%dh" % (2 * n), pcm)
    left, right = frames[0::2], frames[1::2]
    peak = max((abs(v) for v in left), default=0)
    if peak < 1000:
        return False, "silent (peak %d)" % peak
    loud = [i for i in range(n) if abs(left[i]) > peak // 2]
    first, last = loud[0], loud[-1]
    span = (last - first + 1) / 48000.0
    rises = sum(1 for i in range(first + 1, last + 1) if left[i - 1] < 0 <= left[i])
    freq = rises / span if span else 0
    ratio = sum(abs(right[i]) for i in range(first, last + 1)) / max(1, sum(abs(left[i]) for i in range(first, last + 1)))
    ok = 0.9 <= span <= 1.2 and 970 <= freq <= 1030 and 0.45 <= ratio <= 0.55
    return ok, "%.2f s of %.0f Hz, peak %d, right/left %.2f" % (span, freq, peak, ratio)


def run_qemu(image, smp, mem, timeout, log_path, extra, results, label, variant=None, cpu="qemu64,+apic"):
    virtio = variant is not None
    if variant == "virtio":   # VirtIO disk, NIC and GPU instead of IDE, e1000 and std VGA (no USB controller)
        devices = ["-drive", "file=%s,format=raw,if=virtio" % image, "-vga", "none",
                   "-device", "virtio-vga,max_outputs=2",   # two monitors
                   "-netdev", "user,id=n0", "-device", "virtio-net-pci,netdev=n0"]
    elif variant == "ahci":   # SATA disk on an ICH9 AHCI controller, no IDE disk
        devices = ["-device", "ahci,id=ahci", "-drive", "id=d0,file=%s,if=none,format=raw" % image,
                   "-device", "ide-hd,drive=d0,bus=ahci.0",
                   "-netdev", "user,id=n0", "-device", "e1000,netdev=n0"]
    elif variant == "uefi":   # OVMF firmware: the image's ESP (BOOTX64.EFI) instead of the MBR
        vars_copy = log_path + ".vars.fd"
        shutil.copyfile(OVMF_VARS, vars_copy)
        devices = ["-drive", "if=pflash,format=raw,readonly=on,file=%s" % OVMF_CODE,
                   "-drive", "if=pflash,format=raw,file=%s" % vars_copy,
                   "-drive", "file=%s,format=raw,if=ide" % image,
                   "-netdev", "user,id=n0", "-device", "e1000,netdev=n0"]
    elif variant in ("laptop", "ramdisk", "nvme"):
        # Modelled on the development laptop (Acer Swift X: Ryzen 7 5800U, UEFI, NVMe disks, two
        # AMD xHCI controllers, PS/2-emulated keyboard, no supported NIC): OVMF on q35 with an
        # AMD Zen 3 CPU model, 8 CPUs, memory above 4 GiB, an NVMe disk, and USB devices split
        # over two xHCI controllers.
        #   laptop:  MOS boots from a USB stick (usb-storage) and mounts its root fs through it;
        #            the NVMe disk is blank
        #   nvme:    MOS boots from the NVMe disk and mounts its root fs through it
        #   ramdisk: MOS boots from a virtio-scsi disk, which the firmware can read but MOS cannot
        #            drive: the root fs is the loader's RAM copy (BOOT.CFG ramdisk=1)
        vars_copy = log_path + ".vars.fd"
        shutil.copyfile(OVMF_VARS, vars_copy)
        blank = log_path + ".nvme.img"
        with open(blank, "wb") as f:
            f.truncate(16 << 20)
        disk = image if variant == "nvme" else blank
        devices = ["-drive", "if=pflash,format=raw,readonly=on,file=%s" % OVMF_CODE,
                   "-drive", "if=pflash,format=raw,file=%s" % vars_copy,
                   "-drive", "file=%s,format=raw,if=none,id=nv0" % disk, "-device", "nvme,drive=nv0,serial=MOSNVME0",
                   "-nic", "none",
                   "-device", "qemu-xhci,id=xhci0", "-device", "usb-hub,bus=xhci0.0,port=1",
                   "-device", "usb-kbd,bus=xhci0.0,port=1.1,id=ukbd", "-device", "usb-tablet,bus=xhci0.0,port=2,id=utab",
                   "-device", "qemu-xhci,id=xhci1"]
        if variant == "ramdisk":
            devices += ["-device", "virtio-scsi-pci,id=scsi0", "-drive", "file=%s,format=raw,if=none,id=sd0" % image,
                        "-device", "scsi-hd,bus=scsi0.0,drive=sd0,bootindex=0"]
        if variant == "laptop":
            devices += ["-drive", "file=%s,format=raw,if=none,id=stick" % image,
                        "-device", "usb-storage,bus=xhci1.0,port=1,drive=stick,bootindex=0"]
    elif variant == "e1000e":  # Intel 82574L, driven by the adapted Linux e1000e driver
        devices = ["-drive", "file=%s,format=raw,if=ide" % image,
                   "-netdev", "user,id=n0", "-device", "e1000e,netdev=n0"]
    elif variant == "q35":    # ICH9 chipset: built-in AHCI (disk on its first port), e1000, xHCI + hub
        devices = ["-drive", "file=%s,format=raw,if=none,id=d0" % image, "-device", "ide-hd,drive=d0,bus=ide.0",
                   "-netdev", "user,id=n0", "-device", "e1000,netdev=n0",
                   "-device", "qemu-xhci,id=xhci", "-device", "usb-hub,bus=xhci.0,port=1",
                   "-device", "usb-kbd,bus=xhci.0,port=1.1,id=ukbd", "-device", "usb-tablet,bus=xhci.0,port=2,id=utab",
                   # a USB network adapter (CDC Ethernet) on a user network of its own: eth1
                   "-netdev", "user,id=n1", "-device", "usb-net,bus=xhci.0,port=3,netdev=n1",
                   # a USB audio output (isochronous OUT) recorded to a WAV file: usb_audio_output
                   "-audiodev", "wav,id=snd0,path=%s.audio.wav,out.frequency=48000,out.channels=2,out.format=s16"
                   % log_path, "-device", "usb-audio,bus=xhci.0,port=4,audiodev=snd0"]
        if os.path.exists(log_path + ".audio.wav"):
            os.remove(log_path + ".audio.wav")
        # and an EHCI controller with a USB stick (high speed: bulk transfers through qTD chains)
        estick = log_path + ".ehci-stick.img"
        usb_stick(estick)
        devices += ["-device", "usb-ehci,id=ehci", "-drive", "if=none,id=estick,format=raw,file=%s" % estick,
                    "-device", "usb-storage,bus=ehci.0,port=1,drive=estick"]
    else:
        devices = ["-drive", "file=%s,format=raw,if=ide" % image,
                   "-netdev", "user,id=n0", "-device", "e1000,netdev=n0",
                   "-device", "piix3-usb-uhci,id=uhci", "-device", "usb-hub,bus=uhci.0,port=1",
                   "-device", "usb-kbd,bus=uhci.0,port=1.1,id=ukbd", "-device", "usb-tablet,bus=uhci.0,port=2,id=utab"]
    # the usb_hotplug test's stick: behind the hub on UHCI, on a free root port on EHCI (q35) or xHCI
    hotplug = None
    if "id=ukbd" in " ".join(devices):
        bus, port = ("uhci.0", "1.2") if "uhci.0" in " ".join(devices) else ("ehci.0", "2") if variant == "q35" \
            else ("xhci0.0", "3")
        hp_args, hotplug = hotplug_stick(log_path + ".hotplug.img", bus, port)
        devices += hp_args
    fsx_disk = None
    if variant == "q35" and FSXTOOL:   # a second disk with FAT32, ext4 and NTFS partitions (GPT)
        fsx_disk = log_path + ".fsx.img"
        r = subprocess.run([sys.executable, os.path.join(ROOT, "tests", "mkfsxdisk.py"), "make", fsx_disk, FSXTOOL],
                           capture_output=True, text=True)
        if r.returncode:
            results.append(Result("fsx-disk", "fsx", False, (r.stdout + r.stderr)[-400:]))
            fsx_disk = None
        else:
            devices += ["-drive", "file=%s,format=raw,if=none,id=d1" % fsx_disk, "-device", "ide-hd,drive=d1,bus=ide.1"]
    q35 = variant in ("q35", "laptop", "ramdisk", "nvme")
    cmd = ["qemu-system-x86_64", "-machine", "q35" if q35 else "pc,max-ram-below-4g=3584M" if variant == "big" else "pc", "-cpu", cpu, "-smp", str(smp), "-m", mem,
           "-serial", "file:" + log_path, "-display", "none", "-no-reboot",
           "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04"] + devices + extra
    t0 = time.time()
    if os.path.exists(log_path):
        os.remove(log_path)
    injector = None
    if "id=ukbd" in " ".join(devices):   # USB keyboard/tablet present: drive them through QMP
        # Unix sockets need a native Linux file system (the build tree may be on /mnt/<drive>)
        qmp_path = "/tmp/mos-qmp-%d-%s.sock" % (os.getpid(), label)
        if os.path.exists(qmp_path):
            os.remove(qmp_path)
        cmd += ["-qmp", "unix:%s,server,nowait" % qmp_path]
        injector = threading.Thread(target=usb_input_injector, args=(log_path, qmp_path, t0 + HARD_LIMIT, hotplug),
                                    daemon=True)
        injector.start()
    # A boot fails when its log stops growing for `timeout` seconds (a hang), not when a busy
    # host makes it slow; HARD_LIMIT stops one that logs forever.
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    size, moved, timed_out, errors = 0, t0, False, ""
    while True:
        try:
            errors = p.communicate(timeout=1)[1]
            break
        except subprocess.TimeoutExpired:
            now = time.time()
            n = os.path.getsize(log_path) if os.path.exists(log_path) else 0
            if n != size:
                size, moved = n, now
            if now - moved > timeout or now - t0 > HARD_LIMIT:
                timed_out = True
                p.kill()
                p.communicate()
                break
    code = None if timed_out else p.returncode
    dt = time.time() - t0
    log = open(log_path, errors="replace").read() if os.path.exists(log_path) else ""
    if not virtio:   # user-mode process-model tests (fork/exec/signals) print PTEST lines
        for m in re.finditer(r"^PTEST (\S+) (PASS|FAIL)", log, re.M):
            results.append(Result(m.group(1) + "@" + label, "process", m.group(2) == "PASS",
                                  "" if m.group(2) == "PASS" else "see build log %s" % os.path.basename(log_path)))
    for m in re.finditer(r"^KTEST (\S+) (PASS|FAIL)", log, re.M):
        if virtio and m.group(2) == "PASS" and not m.group(1).startswith(variant):
            continue   # variant boots rerun every test; report only failures and their own tests
        results.append(Result(m.group(1) + ("@" + variant if virtio else ""), "kernel", m.group(2) == "PASS",
                              "" if m.group(2) == "PASS" else "see build log %s" % os.path.basename(log_path)))
    panic = re.search(r"KERNEL PANIC: (.*)", log)
    ok = (code == 1) and "KTEST-DONE" in log and not panic
    randomized = kaslr_ok(log, "x86_64")
    ok = ok and randomized
    if variant in ("uefi", "laptop", "ramdisk", "nvme"):   # really started by the UEFI loader, not by the BIOS path
        ok = ok and "MOS uefi: loader started" in log and "] UEFI boot" in log
    if variant == "laptop":
        ok = ok and "root file system on usb0p1" in log and "nvme0n1: 16 MiB" in log
    if variant == "nvme":
        ok = ok and "root file system on nvme0n1p1" in log and "nvme0: shut down" in log
    if variant == "big":
        ok = ok and "[smp] %d CPU(s) online" % BIG_CPUS in log
    if hotplug:
        ok = ok and "USB-HOTPLUG-OK" in log
    audio = None
    if variant == "q35":
        audio = wav_tone(log_path + ".audio.wav")
        ok = ok and "ehci0: EHCI" in log and "USB-ECM-OK eth1" in log and "USB-AUDIO-OK" in log and audio[0]
    if variant == "ramdisk":
        ok = ok and "root file system on rd0" in log
    if variant == "virtio":   # virtio-blk and virtio-net on MSI-X
        ok = ok and "[display] virtio-gpu, 2560x800, 2 screens, flushed, hardware cursor" in log
        ok = ok and "two screens: 2560x800 as 2 x 1280x800" in log
        ok = ok and re.search(r"MSI-X functions [2-9]", log) is not None
    if variant is None:
        ok = ok and "[display] bochs, 1024x768" in log
    detail = "%.1fs" % dt
    if timed_out:
        detail += ", timeout"
    if panic:
        detail += ", panic: " + panic.group(1).strip()
    if not randomized:
        detail += ", kernel not randomized (no kaslr line)"
    if hotplug and "USB-HOTPLUG-OK" not in log:
        detail += ", USB hot-plug did not complete"
    if audio:
        detail += ", audio: " + audio[1]
    if code not in (1, None):
        detail += ", qemu exit %s" % code
        err = (errors or "").strip().splitlines()
        if err:
            detail += " (" + err[-1][:160] + ")"
    results.append(Result("boot-" + label, "boot", ok, detail))
    if fsx_disk:   # what MOS wrote must pass the host's checkers and read back there
        mounted = len(re.findall(r"^FSX-KTEST \S+ \S+ ok", log, re.M))
        results.append(Result("fsx_kernel_volumes", "fsx", mounted == 3, "%d of 3 volumes tested in MOS" % mounted))
        r = subprocess.run([sys.executable, os.path.join(ROOT, "tests", "mkfsxdisk.py"), "check", fsx_disk, FSXTOOL],
                           capture_output=True, text=True)
        for m in re.finditer(r"^FSXDISK (\S+) (PASS|FAIL)(.*)", r.stdout, re.M):
            results.append(Result("fsx_written_by_mos_" + m.group(1), "fsx", m.group(2) == "PASS", m.group(3).strip()))
        if r.returncode == 0 and mounted == 3:
            os.remove(fsx_disk)
        else:   # keep it for a look
            shutil.move(fsx_disk, os.path.join(ROOT, "build", "fsx-disk-failed.img"))


ANSI = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")

# Host-side network peers for the guest (reachable from MOS as 10.0.2.2:<port>)
TCP_ECHO_PORT = 17777
UDP_ECHO_PORT = 17778
DNS_PORT = 15353
HOSTFWD_PORT = 15555   # host 127.0.0.1:15555 -> guest port 7


_servers_lock = threading.Lock()
_servers_up = False


def start_host_servers():
    """Echo and DNS peers for the guests' network tests (once; every platform shares them)."""
    global _servers_up
    import socket
    with _servers_lock:
        if _servers_up:
            return
        _servers_up = True

    def tcp_echo():
        ls = socket.socket()
        ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        ls.bind(("127.0.0.1", TCP_ECHO_PORT))
        ls.listen(8)
        while True:
            c, _ = ls.accept()

            def serve(c=c):
                with c:
                    while True:
                        d = c.recv(65536)
                        if not d:
                            break
                        c.sendall(d)
            threading.Thread(target=serve, daemon=True).start()

    def udp_echo():
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.bind(("127.0.0.1", UDP_ECHO_PORT))
        while True:
            d, a = s.recvfrom(2048)
            s.sendto(d, a)

    def dns():
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.bind(("127.0.0.1", DNS_PORT))
        while True:
            q, a = s.recvfrom(512)
            # parse the question name
            i, labels = 12, []
            while q[i]:
                labels.append(q[i + 1:i + 1 + q[i]].decode())
                i += q[i] + 1
            qend = i + 5
            name = ".".join(labels)
            hdr = q[:2] + b"\x81\x80" + q[4:6]
            qtype = q[i + 1] << 8 | q[i + 2]
            if name == "mos.test" and qtype in (1, 28):   # A 10.1.2.3, AAAA fd00::1:2:3
                rdata = bytes([10, 1, 2, 3]) if qtype == 1 else socket.inet_pton(socket.AF_INET6, "fd00::1:2:3")
                ans = b"\xc0\x0c" + bytes([0, qtype]) + b"\x00\x01\x00\x00\x00\x3c" + bytes([0, len(rdata)]) + rdata
                r = hdr + b"\x00\x01\x00\x00\x00\x00" + q[12:qend] + ans
            elif name == "mos.test":   # the name exists, without records of that type
                r = hdr + b"\x00\x00\x00\x00\x00\x00" + q[12:qend]
            else:
                r = q[:2] + b"\x81\x83" + q[4:6] + b"\x00\x00\x00\x00\x00\x00" + q[12:qend]
            s.sendto(r, a)

    for fn in (tcp_echo, udp_echo, dns):
        threading.Thread(target=fn, daemon=True).start()
    time.sleep(0.2)


def check_inbound_tcp(results, port):
    """Host connects through the QEMU port forward to 'nc -l 7 -e' running on MOS."""
    import socket
    ok, detail = False, ""
    for _ in range(20):
        try:
            c = socket.create_connection(("127.0.0.1", port), timeout=5)
            c.sendall(b"inbound-test")
            data = c.recv(100)
            c.close()
            ok = data == b"inbound-test"
            detail = repr(data)
            if ok:
                break
        except OSError as e:
            detail = str(e)
        time.sleep(0.5)
    results.append(Result("tcp_inbound_hostfwd", "net", ok, detail))


ROOT_PASSWORD = os.environ.get("ROOT_PASSWORD", "root")   # build defaults (Makefile)
USER_PASSWORD = os.environ.get("USER_PASSWORD", "user")


def mosfs_offset(image):
    """Byte offset of the MOSFS root partition (MBR type 0x4D) in a disk image, on every platform."""
    with open(image, "rb") as f:
        mbr = f.read(512)
    for i in range(4):
        e = mbr[446 + 16 * i:446 + 16 * (i + 1)]
        if e[4] == 0x4D:
            return int.from_bytes(e[8:12], "little") * 512
    raise ValueError("%s: no MOSFS partition" % image)


def console_login(send, wait_for, user="root", password=None, slow=1):
    """Log in at the serial console (MOS login: / Password:). Returns True at the shell prompt."""
    if password is None:
        password = ROOT_PASSWORD if user == "root" else USER_PASSWORD
    if not wait_for("MOS login:", 60 * slow):
        return False
    send(user)
    if not wait_for("Password:", 15 * slow):
        return False
    send(password)
    return wait_for("# " if user == "root" else "$ ", 20 * slow)


class Console:
    """A QEMU machine whose serial console is this process's pipe."""
    def __init__(self, cmd):
        self.p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.buf = bytearray()
        self.lock = threading.Lock()
        threading.Thread(target=self._reader, daemon=True).start()

    def _reader(self):
        while True:
            b = self.p.stdout.read1(4096)
            if not b:
                break
            with self.lock:
                self.buf.extend(b)

    def text(self):
        with self.lock:
            return ANSI.sub("", self.buf.decode("utf-8", "replace")).replace("\r", "")

    def wait_for(self, s, timeout=30, start=0):
        t0 = time.time()
        while time.time() - t0 < timeout:
            if s in self.text()[start:]:
                return True
            time.sleep(0.1)
        return False

    def send(self, data):
        self.p.stdin.write(data)
        self.p.stdin.flush()

    def send_line(self, s):
        self.send((s + "\r").encode())

    def wait(self, timeout):
        try:
            return self.p.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.kill()
            return None

    def kill(self):
        self.p.kill()
        self.p.wait()


def tool_qemu(name):
    """QEMU from ~/mos-tools (scripts/toolchain.sh) when present, else from PATH."""
    p = os.path.expanduser("~/mos-tools/root/usr/bin/" + name)
    return p if os.path.exists(p) else shutil.which(name)


class Platform:
    """One MOS platform, <arch>-<machine>: its build output and how QEMU runs it."""
    ALL = ("x86_64-pc", "aarch64-virt", "aarch64-rpi3", "armv7-virt")

    def __init__(self, name, build_type, index):
        self.name = name
        self.arch, self.machine = name.split("-", 1)
        self.out = os.path.join(ROOT, "build", "%s-%s" % (self.arch, build_type))
        self.pout = os.path.join(self.out, self.machine)
        self.image = os.path.join(self.pout, "mos.img")
        self.test_image = os.path.join(self.pout, "mos-test.img")
        self.build_type = build_type
        self.qemu = tool_qemu("qemu-system-" + ("arm" if self.arch == "armv7" else self.arch))
        # QEMU from ~/mos-tools loads its display modules (GTK, virtio-gpu) from there
        moddir = os.path.expanduser("~/mos-tools/root/usr/lib/x86_64-linux-gnu/qemu")
        tools = bool(self.qemu) and self.qemu.startswith(os.path.expanduser("~/mos-tools/"))
        self.qemu_env = ["env", "QEMU_MODULE_DIR=" + moddir] if tools and os.path.isdir(moddir) else []
        # virtio-gpu is a module: scripts/toolchain.sh fetches it (qemu-system-common)
        self.virtio_gpu = not tools or os.path.exists(os.path.join(moddir, "hw-display-virtio-gpu.so"))
        self.hostfwd = HOSTFWD_PORT + index          # each platform's own host port
        self.slow = {"x86_64-pc": 1, "aarch64-virt": 2, "aarch64-rpi3": 3, "armv7-virt": 2}.get(name, 2)   # TCG speed
        self.smp = 4 if self.machine == "rpi3" else 2   # the Pi always has 4 cores
        self.net = True   # QEMU's raspi3b has no NIC of its own: the Pi gets a USB one (usb-net)
        self.power_button = self.machine in ("pc", "virt")
        self.kernel = os.path.join(self.out, {"x86_64": "kernel.bin", "armv7": "zImage"}.get(self.arch, "Image"))

    def exit_status(self, code):
        """QEMU's exit status after MOS's test-harness exit with `code`."""
        return code * 2 + 1 if self.arch == "x86_64" else code   # isa-debug-exit / semihosting

    def make(self):
        extra = ["pad-image"] if self.machine == "pc" else []   # the large-kernel image (run_large_kernel)
        return subprocess.run(["make", "-s", "-j8", "ARCH=" + self.arch, "MACHINE=" + self.machine,
                               "BUILD=" + self.build_type] + self.gcc_make() + ["image", "test-image"] + extra,
                              cwd=ROOT, capture_output=True, text=True)

    def gcc_make(self):
        """GCC_MAKE where GCC is ported (not ARMv7)."""
        return GCC_MAKE if self.arch != "armv7" else []

    def variant(self, name):
        """VIRT_VARIANTS[name], without the virtio-gpu device when this QEMU lacks it."""
        devices, nic, expect = self.VIRT_VARIANTS[name]
        gpu = [d for d in devices if d.startswith("virtio-gpu-device")]
        if not self.virtio_gpu and gpu:
            i = devices.index(gpu[0])
            devices = devices[:i - 1] + devices[i + 1:]
            expect = [w for w in expect if "virtio-gpu" not in w and "screens" not in w]
        return devices, nic, expect

    # aarch64-virt variant boots: the disk, NIC and USB controller on PCIe instead of virtio-mmio
    VIRT_VARIANTS = {
        # AHCI disk (the root), ICH9 AHCI + Intel e1000 + xHCI with a hub, keyboard and tablet,
        # and a blank NVMe disk next to it
        "pcie-ahci": (["-device", "ahci,id=ahci", "-device", "ide-hd,drive=d0,bus=ahci.0",
                       "-device", "qemu-xhci,id=xhci", "-device", "usb-hub,bus=xhci.0,port=1",
                       "-device", "usb-kbd,bus=xhci.0,port=1.1,id=ukbd", "-device", "usb-tablet,bus=xhci.0,port=2,id=utab",
                       "-device", "virtio-gpu-device,max_outputs=2"],
                      "e1000", ["root file system on sda", "USB-INPUT-READY", "nvme0n1: 16 MiB",
                                "[display] virtio-gpu, 2560x800, 2 screens, flushed, hardware cursor",
                                "KTEST virtio_gpu_two_screens PASS", "two screens: 2560x800 as 2 x 1280x800"]),
        # NVMe disk (the root), the Linux-derived e1000e driver, and UHCI (port I/O through the
        # PCIe I/O window) with a hub, keyboard and tablet
        "pcie-nvme": (["-device", "nvme,drive=d0,serial=MOSNVME0",
                       "-device", "piix3-usb-uhci,id=uhci", "-device", "usb-hub,bus=uhci.0,port=1",
                       "-device", "usb-kbd,bus=uhci.0,port=1.1,id=ukbd", "-device", "usb-tablet,bus=uhci.0,port=2,id=utab",
                       "-device", "bochs-display"],
                      "e1000e", ["root file system on nvme0n1", "USB-INPUT-READY", "nvme0: shut down",
                                 "[display] bochs, 1024x768"]),
        # UEFI firmware (AAVMF) runs BOOTAA64.EFI from the image's ESP instead of QEMU loading
        # the kernel; the default virtio-mmio devices
        "uefi": (["-device", "virtio-blk-device,drive=d0",
                  "-device", "virtio-keyboard-device", "-device", "virtio-tablet-device"],
                 "virtio-net-device", ["MOS uefi: loader started (aarch64)", "] UEFI boot", "root file system on vda"]),
    }

    def qemu_cmd(self, img, serial="stdio", smp=None, mem=None, net=True, fwd=False, qmp=None, test=False, extra=(),
                 variant=None):
        """Headless QEMU running `img`, console on `serial`; `test` asks the kernel for its self-tests
        where the image cannot (QEMU loading the kernel directly); `variant` picks one of the
        platform's alternative device sets (VIRT_VARIANTS)."""
        smp = smp or self.smp
        if self.machine == "pc":
            cmd = [self.qemu, "-machine", "pc", "-cpu", SECURE_CPU, "-smp", str(smp), "-m", mem or "512M",
                   "-drive", "file=%s,format=raw,if=ide" % img, "-serial", serial,
                   "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04"]
            nic = "e1000"
        elif self.machine == "virt":
            # the test boot runs on an ARMv8.2 core (PAN, like SECURE_CPU's SMAP on x86), the rest
            # on the Cortex-A53 that the Raspberry Pi 3 has (ARMv8.0, no PAN: the fallback path)
            cpu = "cortex-a76" if test else "cortex-a53"
            uefi = variant == "uefi"
            board = "virt,acpi=off" if uefi else "virt"
            if self.arch == "armv7":   # LPAE Cortex-A15; highmem=off keeps every device below 4 GiB
                cpu, board = "cortex-a15", "virt,highmem=off"
            cmd = [self.qemu, "-M", board, "-cpu", cpu, "-smp", str(smp),
                   "-m", mem or "512M", "-nodefaults", "-semihosting", "-serial", serial,
                   "-global", "virtio-mmio.force-legacy=false",
                   "-drive", "file=%s,format=raw,if=none,id=d0" % img, "-device", "ramfb"]
            if uefi:   # the firmware and a private copy of its variable store
                shutil.copyfile(AAVMF_VARS, img + ".vars.fd")
                cmd += ["-drive", "if=pflash,format=raw,readonly=on,file=%s" % AAVMF_CODE,
                        "-drive", "if=pflash,format=raw,file=%s" % (img + ".vars.fd")]
            else:
                cmd += ["-kernel", self.kernel]
            if variant:
                devices, nic, _ = self.variant(variant)
                cmd += devices
            else:
                cmd += ["-device", "virtio-blk-device,drive=d0",
                        "-device", "virtio-keyboard-device", "-device", "virtio-tablet-device"]
                nic = "virtio-net-device"
        elif self.machine == "rpi3":
            cmd = [self.qemu, "-M", "raspi3b", "-nodefaults", "-semihosting", "-kernel", self.kernel,
                   "-dtb", os.path.join(self.out, "rpi3.dtb"), "-serial", "null", "-serial", serial,
                   "-drive", "file=%s,if=sd,format=raw" % img,
                   "-device", "usb-hub,bus=usb-bus.0,port=1", "-device", "usb-kbd,port=1.1", "-device", "usb-tablet,port=1.2"]
            nic = "usb-net,port=1.5"   # a USB network adapter (CDC Ethernet) behind the hub
        else:
            raise ValueError(self.name)
        cmd += ["-display", "none", "-monitor", "none", "-no-reboot"]
        if test and self.arch != "x86_64" and variant != "uefi":   # UEFI: BOOT.CFG on the ESP says it
            cmd += ["-append", "test"]
        if nic and net:
            user = "user,id=n0" + (",hostfwd=tcp:127.0.0.1:%d-:7" % self.hostfwd if fwd else "")   # host port -> guest 7
            cmd += ["-netdev", user, "-device", nic + ",netdev=n0"]
        elif self.machine == "pc":
            cmd += ["-nic", "none"]
        if qmp:
            cmd += ["-qmp", "unix:%s,server,nowait" % qmp]
        return self.qemu_env + cmd + list(extra)


def qmp_command(path, command):
    import json
    import socket
    q = socket.socket(socket.AF_UNIX)
    q.connect(path)
    f = q.makefile("rw")
    f.readline()
    for c in ({"execute": "qmp_capabilities"}, {"execute": command}):
        f.write(json.dumps(c) + "\n")
        f.flush()
        f.readline()
    q.close()


def run_test_boot(plat, results, smp=4, mem="1024M", variant=None, img=None):
    """The test image's boot on platforms without x86 variant boots: the kernel runs its
    self-test suites, then the user-space ones, and ends QEMU through the test-harness exit.
    A `variant` boot (VIRT_VARIANTS) reruns every test with other devices on `img` (shared with
    the other boots of its chain) and reports its failures and its own boot checks."""
    if img is None:
        img = os.path.join(WORK, "%s-test.img" % plat.name)
        shutil.copyfile(plat.test_image, img)
    name = "serial-%s.log" % (variant or "test")
    log_path = os.path.join(WORK, "%s-%s" % (plat.name, name))
    if os.path.exists(log_path):
        os.remove(log_path)
    extra, injector = [], None
    if variant:
        blank = log_path + ".blank.img"   # a second, empty NVMe disk (the AHCI variant)
        with open(blank, "wb") as f:
            f.truncate(16 << 20)
        if variant == "pcie-ahci":
            extra += ["-drive", "file=%s,format=raw,if=none,id=d1" % blank, "-device", "nvme,drive=d1,serial=MOSNVME1"]
            estick = log_path + ".ehci-stick.img"   # an EHCI controller with a USB stick
            usb_stick(estick)
            extra += ["-device", "usb-ehci,id=ehci", "-drive", "if=none,id=estick,format=raw,file=%s" % estick,
                      "-device", "usb-storage,bus=ehci.0,port=1,drive=estick"]
            # a USB audio output on xHCI, recorded to a WAV file (usb_audio_output)
            wav = log_path + ".audio.wav"
            if os.path.exists(wav):
                os.remove(wav)
            extra += ["-audiodev", "wav,id=snd0,path=%s,out.frequency=48000,out.channels=2,out.format=s16" % wav,
                      "-device", "usb-audio,bus=xhci.0,port=4,audiodev=snd0"]
    # the usb_hotplug test's stick: behind the hub on UHCI and DWC2, on a free xHCI root port
    hp_bus = {"pcie-ahci": ("xhci.0", "3"), "pcie-nvme": ("uhci.0", "1.2")}.get(variant)
    if plat.machine == "rpi3":
        hp_bus = ("usb-bus.0", "1.4")
    hotplug = None
    if hp_bus:
        hp_args, hotplug = hotplug_stick(log_path + ".hotplug.img", *hp_bus)
        extra += hp_args
    # every boot with a USB keyboard and tablet gets its usb_hid_reports input through QMP
    qmp_path = "/tmp/mos-qmp-%d-%s-%s.sock" % (os.getpid(), plat.name, variant or "test")
    if os.path.exists(qmp_path):
        os.remove(qmp_path)
    extra += ["-qmp", "unix:%s,server,nowait" % qmp_path]
    injector = threading.Thread(target=usb_input_injector, args=(log_path, qmp_path, time.time() + HARD_LIMIT, hotplug),
                                daemon=True)
    injector.start()
    t0 = time.time()
    with open(log_path, "wb") as log:
        try:
            p = subprocess.run(plat.qemu_cmd(img, serial="stdio", smp=smp, mem=mem, test=True, extra=extra, variant=variant),
                               stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT, timeout=HARD_LIMIT)
            code = p.returncode
        except subprocess.TimeoutExpired:
            code = "timeout"
    text = open(log_path, errors="replace").read()
    if os.path.exists(qmp_path):
        os.remove(qmp_path)
    shutil.copyfile(log_path, os.path.join(plat.pout, name))
    where = "see %s/%s" % (os.path.relpath(plat.pout, ROOT), name)
    for m in re.finditer(r"^(KTEST|UTEST|PTEST|GTEST) (\S+) (PASS|FAIL)", text, re.M):
        sub = {"KTEST": "kernel", "PTEST": "process"}.get(m.group(1), "user")
        if variant and m.group(3) == "PASS":
            continue
        results.append(Result(m.group(2) + ("@" + variant if variant else ""), sub, m.group(3) == "PASS",
                              "" if m.group(3) == "PASS" else where))
    panic = re.search(r"KERNEL PANIC: (.*)", text)
    ok = code == plat.exit_status(0) and "KTEST-DONE" in text and not panic
    randomized = plat.arch == "armv7" or kaslr_ok(text, "aarch64")   # armv7: no KASLR yet
    ok = ok and randomized
    missing = []
    if variant:
        missing = [w for w in plat.variant(variant)[2] if w not in text]
    if hotplug and "USB-HOTPLUG-OK" not in text:
        missing.append("USB-HOTPLUG-OK")
    if variant == "pcie-ahci" and "ehci0: EHCI" not in text:
        missing.append("ehci0: EHCI")
    audio = None
    if variant == "pcie-ahci":
        if "USB-AUDIO-OK" not in text:
            missing.append("USB-AUDIO-OK")
        audio = wav_tone(log_path + ".audio.wav")
        if not audio[0]:
            missing.append("the test tone (%s)" % audio[1])
    ok = ok and not missing
    stages = ", ".join(re.findall(r"KTEST-STAGE (\S+ pass=\d+ fail=\d+)", text))
    detail = "%.1fs, exit %s; %s" % (time.time() - t0, code, stages)
    if missing:
        detail += "; missing: " + ", ".join(missing)
    if not randomized:
        detail += "; kernel not randomized (no kaslr line)"
    if audio and audio[0]:
        detail += "; audio: " + audio[1]
    if panic:
        detail += ", panic: " + panic.group(1).strip()
    results.append(Result("boot-" + (variant or "test"), "boot", ok, detail))
    return text


def run_virt_chain(plat, results):
    """virt: the test image on virtio-mmio, on PCIe (AHCI, then NVMe), then (aarch64) through
    UEFI firmware (when AAVMF is installed). The boots share the image: the boot counter must
    advance through all of them."""
    img = os.path.join(WORK, "%s-test.img" % plat.name)
    shutil.copyfile(plat.test_image, img)
    labels = [None] + [v for v in plat.VIRT_VARIANTS if v != "uefi" or (AAVMF_CODE and plat.arch == "aarch64")]
    counts = []
    for v in labels:
        m = re.search(r"PERSIST-COUNT (\d+)", run_test_boot(plat, results, variant=v, img=img))
        counts.append(int(m.group(1)) if m else None)
    ok = None not in counts and all(counts[i + 1] == counts[i] + 1 for i in range(len(counts) - 1))
    results.append(Result("disk_persistence_reboot_chain", "fs", ok,
                          "virtio-mmio, %s: boot counts %s" % (", ".join(labels[1:]), counts)))


def run_power_sessions(plat, results):
    """`reboot` must reset the machine (with -no-reboot QEMU then exits with status 0), and the
    power button (QMP system_powerdown: ACPI on a PC, the GPIO key on virt) must shut MOS down
    in an orderly way (sync, then the test-harness exit)."""
    if not os.path.exists(plat.image):
        return
    cases = ("reboot", "button") if plat.power_button else ("reboot",)
    for case in cases:
        img = os.path.join(WORK, "%s-power.img" % plat.name)
        shutil.copyfile(plat.image, img)
        qmp_path = "/tmp/mos-qmp-%d-%s-power.sock" % (os.getpid(), plat.name)
        if os.path.exists(qmp_path):
            os.remove(qmp_path)
        con = Console(plat.qemu_cmd(img, net=False, qmp=qmp_path))
        booted = console_login(con.send_line, con.wait_for, slow=plat.slow)
        detail = ""
        if case == "reboot":
            if booted:
                con.send_line("reboot")
            want, name = 0, "reboot"
        else:
            want, name = plat.exit_status(0), "power_button"
            if booted:
                try:
                    qmp_command(qmp_path, "system_powerdown")
                except (OSError, ValueError) as e:
                    detail = "QMP: %s" % e
        code = con.wait(30 * plat.slow)
        out = con.text()
        ok = booted and code == want
        if case == "reboot":
            ok = ok and "reboot requested" in out
        else:
            ok = ok and "power button enabled" in out and "power button: shutting down" in out
        if not ok:
            detail = (detail + " qemu exit %s; " % code + repr(out[-300:])).strip()
        results.append(Result(name, "power", ok, detail))
        if os.path.exists(qmp_path):
            os.remove(qmp_path)


def run_large_kernel(plat, results, uefi):
    """mos-pad.img (x86_64-pc `make pad-image`) has a kernel of about 2 MiB: the normal objects
    plus tests/kernel_pad.asm, filler and 16384 relocated words. Stage 2 (BIOS) and BOOTX64.EFI
    (UEFI) must load all of it, KASLR must relocate all of it (the kernel checks every word and
    filler byte: "[kpad] ... OK"), and MOS must come up to its login prompt."""
    pad = os.path.join(plat.pout, "mos-pad.img")
    for fw in ("bios", "uefi") if uefi else ("bios",):
        name = "large_kernel_%s" % fw
        if not os.path.exists(pad):
            results.append(Result(name, "boot", False, "mos-pad.img missing (make pad-image)"))
            continue
        img = os.path.join(WORK, "mos-pad-%s.img" % fw)
        shutil.copyfile(pad, img)
        extra = []
        if fw == "uefi":
            shutil.copyfile(OVMF_VARS, img + ".vars.fd")
            extra = ["-drive", "if=pflash,format=raw,readonly=on,file=%s" % OVMF_CODE,
                     "-drive", "if=pflash,format=raw,file=%s" % (img + ".vars.fd")]
        con = Console(plat.qemu_cmd(img, net=False, extra=extra))
        booted = con.wait_for("MOS login:", 90 * plat.slow)
        con.kill()
        out = con.text()
        m = re.search(r"^\[kpad\] (.*)$", out, re.M)
        ok = booted and bool(m) and m.group(1).endswith(" KiB") and "FAILED" not in m.group(1) and kaslr_ok(out, plat.arch)
        if fw == "uefi":
            ok = ok and "MOS uefi: loader started" in out and "] UEFI boot" in out
        detail = m.group(1) if m else "no [kpad] line"
        if not ok:
            detail += "; " + repr(out[-300:])
        results.append(Result(name, "boot", ok, detail))


def run_crash_recovery(plat, results):
    """Power-cut test: QEMU is killed while the shell copies, renames and deletes files.
    After every cut, (1) the host tool recovers a copy of the disk (journal replay with the
    same core code) and checks it, (2) MOS boots the crashed disk itself: it must replay,
    find no inconsistency and reach the shell prompt."""
    img = os.path.join(WORK, "%s-crash.img" % plat.name)
    snap = os.path.join(WORK, "%s-crash-snapshot.img" % plat.name)
    tool = os.path.join(ROOT, "build", "host", "mosfs")
    if not os.path.exists(plat.image) or not os.path.exists(tool):
        results.append(Result("crash-setup", "fs", False, "image or build/host/mosfs missing"))
        return
    shutil.copyfile(plat.image, img)
    offset = mosfs_offset(img)
    full_log = []

    def work(i):
        bins = ("sh", "ls", "ptest", "utest", "cxxtest", "editor", "files")
        steps = ["mkdir /tmp/c%d" % i] + ["cp /bin/%s /tmp/c%d/%s" % (b, i, b) for b in bins]
        steps += ["rm /tmp/c%d/ls" % i, "mv /tmp/c%d/sh /tmp/c%d/sh2" % (i, i), "rm /tmp/c%d/utest" % i]
        return "; ".join(steps)

    delays = (0.5, 1.5, 3.0, 6.5, None)   # None: final verification boot only
    for rnd, delay in enumerate(delays):
        con = Console(plat.qemu_cmd(img))
        logged_in = console_login(con.send_line, con.wait_for, slow=plat.slow)
        log = con.text()
        if rnd > 0:   # this boot recovers from the previous power cut
            m = re.search(r"check after unclean shutdown: (\d+) problem", log)
            replay = re.search(r"journal replayed (\d+)", log)
            ok = logged_in and (m is None or m.group(1) == "0")
            results.append(Result("crash_boot_after_cut_%d" % rnd, "fs", ok,
                                  "MOS: replayed %s transaction(s), check %s" %
                                  (replay.group(1) if replay else "0", m.group(1) + " problem(s)" if m else "skipped (clean)")))
        if delay is not None and logged_in:
            con.send_line(work(rnd))
            time.sleep(delay * plat.slow)
        con.kill()   # power cut
        full_log.append(con.text())
        if delay is None:
            break
        shutil.copyfile(img, snap)
        r = subprocess.run([tool, "--offset", str(offset), "check", snap], capture_output=True, text=True)
        results.append(Result("crash_host_recovery_%d" % (rnd + 1), "fs", r.returncode == 0,
                              "cut after %.1fs: %s" % (delay, (r.stdout + r.stderr).strip().replace("\n", "; ")[-160:])))
    open(os.path.join(plat.pout, "crash-recovery.log"), "w").write("\n----\n".join(full_log))


def usb_stick(path):
    """A 16 MiB FAT16 USB stick with /NOTE.TXT."""
    note = path + ".txt"
    open(note, "w").write("hello-from-usb-stick\n")
    subprocess.run([sys.executable, "tools/mkfat.py", path + ".fat", "16384", "2048", "/NOTE.TXT=" + note],
                   cwd=ROOT, check=True, capture_output=True)
    subprocess.run([sys.executable, "tools/mkdisk.py", "--out", path, "--size-mb", "16", "--part", "06:%s.fat:16384" % path],
                   cwd=ROOT, check=True, capture_output=True)


# --gcc: the image carries the GNU toolchain for MOS (make GCC=1, more room for it)
GCC_MAKE = []


def gcc_steps(plat):
    """Shell steps for GNU binutils and GCC on MOS (they use the tcc test programs in $T)."""
    ld = "ld -static -pie --no-dynamic-linker -z text -T /usr/lib/mos.ld /usr/lib/crt0.o"
    return [
        ("as --version | head -n 1", "GNU assembler (GNU Binutils) 2.44"),
        ("ld --version | head -n 1", "GNU ld (GNU Binutils) 2.44"),
        # as and ld: an assembly program that calls libc's puts
        ("echo '.globl main' > m.s; echo 'main: lea msg(%rip), %rdi' >> m.s; echo 'call puts' >> m.s; "
         "echo 'xor %eax, %eax' >> m.s; echo ret >> m.s; echo '.data' >> m.s; echo 'msg: .asciz \"gas on MOS\"' >> m.s; "
         "as m.s -o m.o && " + ld + " m.o -L/usr/lib -lc -o m && ./m", "\ngas on MOS")
        if plat.arch == "x86_64" else
        ("echo '.globl main' > m.s; echo 'main: stp x29, x30, [sp, #-16]!' >> m.s; echo 'adr x0, msg' >> m.s; "
         "echo 'bl puts' >> m.s; echo 'mov w0, #0' >> m.s; echo 'ldp x29, x30, [sp], #16' >> m.s; echo ret >> m.s; "
         "echo '.data' >> m.s; echo 'msg: .asciz \"gas on MOS\"' >> m.s; "
         "as m.s -o m.o && " + ld + " m.o -L/usr/lib -lc /usr/lib/gcc/aarch64-unknown-mos/15.2.0/libgcc.a -o m && ./m",
         "\ngas on MOS"),   # libc's long double code needs libgcc's soft-float helpers on AArch64
        # ld links tcc's objects, and GNU ar and nm read the archive
        ("export T=/usr/share/tcc/tests; tcc -c $T/calc.c $T/calc_main.c; /usr/bin/ar rcs libcalc.a calc.o; "
         + ld + " calc_main.o libcalc.a -L/usr/lib -lc -lm /usr/lib/tcc/libtcc1.a -o calcg; ./calcg '2 3 *'",
         "calc: 2 3 * = 6.00"),
        ("nm libcalc.a | grep -q ' T ' && echo nm-ok; objdump -dr m.o | grep puts | grep -c R_", "\nnm-ok\n1\n"),
        # GCC: the C compiler on tcc's test programs, then g++ with libstdc++
        ("gcc --version | head -n 1", "gcc (GCC) 15.2.0"),
        ("echo '#include <stdio.h>' > hello.c; echo 'int main(void) { return puts(\"gcc on MOS\") < 0; }' >> hello.c; "
         "gcc -O2 hello.c && ./a.out", "\ngcc on MOS", 240),
        ("gcc -O2 -Wall $T/calc.c $T/calc_main.c -lm -o calcgcc && ./calcgcc '2 3 + 4 *'", "calc: 2 3 + 4 * = 20.00", 240),
        ("g++ -O2 $T/cxx.cc -o cxx && ./cxx",
         "hello g++ map=2 sum=12 list=3\ncaught boom\narea 9 rtti 11", 600),
    ]


def run_shell_session(plat, results):
    """Boot the normal image, drive /bin/sh over the serial console, check outputs."""
    img = os.path.join(WORK, "%s-shell.img" % plat.name)
    if not os.path.exists(plat.image):
        results.append(Result("shell-image", "shell", False, "mos.img missing"))
        return
    shutil.copyfile(plat.image, img)
    extra = []
    if plat.machine == "rpi3":   # a USB stick behind the hub (DWC2 bulk transfers)
        stick = os.path.join(WORK, "%s-stick.img" % plat.name)
        usb_stick(stick)
        extra = ["-drive", "if=none,id=stick,format=raw,file=%s" % stick, "-device", "usb-storage,drive=stick,port=1.3"]
    if plat.net:
        start_host_servers()
    con = Console(plat.qemu_cmd(img, fwd=True, extra=extra))
    text, wait_for, send_line = con.text, con.wait_for, con.send_line
    slow = plat.slow

    booted = console_login(send_line, wait_for, slow=slow)
    results.append(Result("console_login_root", "accounts", booted, "" if booted else text()[-300:]))
    # Kernel log lines share the serial console; let DHCP finish so its message cannot land
    # inside a command's output (the network commands need the address anyway).
    if plat.net:
        wait_for("[dhcp]", 15 * slow)
        wait_for("[ipv6] global address", 10 * slow)
    # The desktop's compositor also logs one line when it starts (late on the slow Pi).
    wait_for("compositor: ", 15 * slow)
    results.append(Result("shell_prompt", "shell", booted, "" if booted else text()[-300:]))
    boot_log = text()
    if plat.machine == "rpi3":   # Pi hardware as QEMU models it
        for name, ok, detail in [
            ("rpi3_irq_bcm2836", "BCM2836 local controller" in boot_log, "BCM2836/2835 interrupt controllers"),
            ("rpi3_smp", "[smp] 4 CPU(s) online" in boot_log, "4 cores via the spin table"),
            ("rpi3_framebuffer", "[boot] framebuffer" in boot_log, "mailbox framebuffer"),
            ("rpi3_sdhci_root", "root file system on mmcblk0p2" in boot_log, "SD card root (SDHCI)"),
            ("rpi3_usb_hub", "hub with 8 port(s)" in boot_log, "DWC2 root port, hub"),
            ("rpi3_usb_hid", "HID keyboard" in boot_log and "HID tablet" in boot_log, "keyboard and tablet behind the hub"),
            ("rpi3_usb_storage", "[block] usb0p1" in boot_log, "USB stick partitions read through DWC2 bulk transfers"),
        ]:
            results.append(Result(name, "hardware", booted and ok, detail))
    # (command, expected substring in the output that follows[, extra]); extra is a list of
    # (prompt, answer) pairs, a float (seconds before ^C), a (key, seconds) pair or an int
    # (seconds to wait instead of 30)
    script = [
        ("echo hello-from-mos", "hello-from-mos"),
        ("cd /tmp; pwd", "/tmp"),
        ("echo 'line one' > a.txt; echo two >> a.txt; cat a.txt", "line one\ntwo"),
        ("cat a.txt | grep two | wc", "1 1 4"),
        ("mkdir -p d1/d2; cp a.txt d1/d2/b.txt; ls d1/d2", "b.txt"),
        ("mv d1/d2/b.txt c.txt; cat c.txt | head -n 1", "line one"),
        ("rm -r d1; ls", "c.txt"),
        ("export GREETING=hi; echo \"$GREETING there\" $?", "hi there 0"),
        ("nosuchcmd", "command not found"),
        ("uname -a", "MOS"),
        ("uname -m", plat.arch),
        ("cpuinfo", "CPUs:    %d" % plat.smp),
        ("free", "Mem:"),
        ("dmesg | head -n 2", "kernel starting"),
        ("ps", "sh"),
        # /proc
        ("cat /proc/version", "MOS version"),
        ("grep MemTotal /proc/meminfo", "MemTotal:"),
        ("grep proc /proc/mounts", "proc /proc proc ro"),
        ("grep -c processor /proc/cpuinfo", "\n%d\n" % plat.smp),
        ("head -n 1 /proc/self/status", "Name:\thead"),
        ("grep stack /proc/self/maps", "[stack]"),
        # programs are static PIEs: each run of grep finds its own image somewhere else
        ("grep image /proc/self/maps > /tmp/i1; grep image /proc/self/maps > /tmp/i2; cmp /tmp/i1 /tmp/i2 || echo moved",
         "\nmoved"),
        ("ls /proc", "self"),
        ("head -n 1 /proc/swaps", "Filename"),
        ("grep PPid /proc/1/status", "PPid:\t0"),
        ("export MOS_TEST=1; utest hello > /tmp/u.log; grep -c FAIL /tmp/u.log", "\n0\n"),
        # process model: fork/exec/signals run as a child of the shell; ^C sends SIGINT
        ("ptest > /tmp/p.log; grep FAIL /tmp/p.log; grep swap_pressure: /tmp/p.log; grep -c FAIL /tmp/p.log", "\n0\n", 180),  # ~2 min on the emulated Pi (OOM, write-back tests)
        ("cxxtest > /tmp/x.log; grep -c FAIL /tmp/x.log", "\n0\n"),
        # shared objects loaded at run time (dlopen) from /lib
        ("dltest", "dltest: ok"),
        ("gtest fonts", "fonts: kerning and hinting ok"),
        ("kill -l", "15 SIGTERM"),
        # users and permissions (root shell; passwords typed at the prompts, not echoed)
        ("id", "uid=0(root) gid=0(root)"),
        ("ls -l /etc/shadow", "-rw------- root   root"),
        ("su user -c id", "uid=1000(user) gid=100(users) groups=100(users),10(wheel)"),
        ("su user -c 'cat /etc/shadow'", "Permission denied"),
        ("passwd user", "password updated", [("New password:", "mos-pw-2"), ("Retype new password:", "mos-pw-2")]),
        # lock-out after failed passwords (deny 2, unlock after 4 s for the test)
        ("echo 'deny = 2' > /etc/faillock.conf; echo 'unlock_time = 4' >> /etc/faillock.conf; cat /etc/faillock.conf",
         "unlock_time = 4"),
        ("login", "user@mos:/home/user", [("MOS login:", "user"), ("Password:", "mos-pw-2")]),
        ("whoami; cat /etc/shadow", "Permission denied"),
        ("su user -c id", "authentication failure", [("Password:", "wrong-1")]),
        ("su user -c id", "authentication failure", [("Password:", "wrong-2")]),
        ("su user -c id", "account user is locked: too many failed logins; try again in", [("Password:", "mos-pw-2")]),
        ("faillock", "Permission denied"),
        ("sleep 4; echo slept", "\nslept\n"),
        ("su user -c id", "uid=1000(user)", [("Password:", "mos-pw-2")]),
        ("su -c id", "authentication failure", [("Password:", "wrong-password")]),
        ("su -c id", "uid=0(root)", [("Password:", ROOT_PASSWORD)]),
        ("exit", "root@mos"),
        ("su user -c 'su user -c id'", "authentication failure", [("Password:", "wrong-3")]),
        ("faillock", "user         1 failure\n"),
        ("faillock --user user --reset; faillock --user user; rm /etc/faillock.conf", "user         0 failures\n"),
        # access control lists (MOSFS): named users and groups beyond the mode bits
        ("echo secret > /tmp/acl; chmod 600 /tmp/acl; su user -c 'cat /tmp/acl'", "Permission denied"),
        ("setfacl -m u:user:r /tmp/acl; getfacl /tmp/acl", "user::rw-\nuser:user:r--\ngroup::---\nmask::r--\nother::---"),
        ("ls -l /tmp/acl", "-rw-r-----+ root"),
        ("su user -c 'cat /tmp/acl'", "\nsecret\n"),
        ("su user -c 'echo x >> /tmp/acl'", "Permission denied"),
        ("setfacl -x u:user /tmp/acl; su user -c 'cat /tmp/acl'", "Permission denied"),
        ("setfacl -m g:wheel:rw /tmp/acl; su user -c 'echo more >> /tmp/acl'; cat /tmp/acl", "secret\nmore\n"),
        ("su user -c 'setfacl -b /tmp/acl'", "Operation not permitted"),
        ("setfacl -b /tmp/acl; ls -l /tmp/acl; getfacl /tmp/acl | grep -c :", "-rw------- root"),
        ("setfacl -m u:user:r /proc/version", "Operation not supported"),
        # cp -p keeps the mode, the owner and the ACL; a plain cp keeps neither the ACL nor the owner
        ("setfacl -m u:user:r /tmp/acl; chown user /tmp/acl; cp -p /tmp/acl /tmp/acl2; getfacl /tmp/acl2; "
         "ls -l /tmp/acl2", "user::rw-\nuser:user:r--\ngroup::---\nmask::r--\nother::---\n\n-rw-r-----+ user   root"),
        ("cp /tmp/acl /tmp/acl3; getfacl /tmp/acl3 | grep -c user:user; ls -l /tmp/acl3", "0\n-rw-r----- root"),
        ("rm /tmp/acl /tmp/acl2 /tmp/acl3", "root@mos"),
        # account management: useradd/userdel/groupadd/groupdel rewrite passwd, group and shadow
        ("groupadd devs; useradd -m -G devs,wheel -c Tester alice; grep alice /etc/passwd",
         "alice:x:1001:100:Tester:/home/alice:/bin/sh"),
        ("id alice", "uid=1001(alice) gid=100(users) groups=100(users),10(wheel),1000(devs)"),
        ("ls -l /home | grep alice", "drwxr-x--- alice"),
        ("su alice -c whoami", "\nalice\n"),
        ("useradd alice", "user alice already exists"),
        ("useradd 'Bad Name'", "invalid user name"),
        ("su user -c 'useradd bob'", "only root may change accounts"),
        ("groupdel users", "primary group of"),
        ("userdel -r alice; grep -c alice /etc/passwd; ls /home", "\n0\nuser"),
        ("grep wheel /etc/group; grep devs /etc/group; groupdel devs; grep -c devs /etc/group",
         "wheel:x:10:user\ndevs:x:1000:\n0\n"),
        ("ls -l /etc/shadow", "-rw------- root"),
        ("sleep 25", "^C", 1.0),
        ("echo status=$?", "status=130"),
        # and-or lists: && runs on success, || on failure; a skipped command keeps $?
        ("true && echo and-$? || echo bad-$?", "$?\nand-0\n"),
        ("false && echo bad-$? || echo or-$?", "$?\nor-1\n"),
        ("unset S; true || export S=a; false && export S=b; echo S=${S}.", "S=."),
        ("grep zz /proc/version | grep -c zz > /dev/null || grep zz /proc/version || echo grep-$?", "grep-1"),
        ("cd /nonexistent && echo bad || cd /tmp && pwd; cd", "directory\n/tmp\n"),
        ("sh -c 'echo x &&'", "syntax error: unexpected end of input"),   # typed, it continues on a "> " line
        ("|| echo x; echo st=$?", "syntax error"),
        # wildcards: sorted matches, quoted or escaped ones literal, no match keeps the word
        ("mkdir /tmp/gs; cd /tmp/gs; touch b.txt a.txt c.log .h.txt; echo g: *.txt; cd", "g: a.txt b.txt\n"),
        ("echo r: /tmp/gs/[ab]* /tmp/gs/?.log", "r: /tmp/gs/a.txt /tmp/gs/b.txt /tmp/gs/c.log\n"),
        ("echo q: '/tmp/gs/*.txt' \"/tmp/gs/*\" /tmp/gs/\\*", "q: /tmp/gs/*.txt /tmp/gs/* /tmp/gs/*\n"),
        ("echo n: /tmp/gs/*.zz", "zz\nn: /tmp/gs/*.zz\n"),
        # command substitution: split into words unless quoted; nests; sets $?
        ("echo s: $(echo 'one   two') \"$(echo 'three   four')\" x$(echo)y", "s: one two three   four xy\n"),
        ("echo n=$(echo $(echo deep)) $(false) st=$?", "n=deep st=1\n"),
        ("cat $(echo /proc/version /proc/version) | grep -c MOS", "\n2\n"),
        ("false && echo $(echo X > /tmp/gs/sk); cat /tmp/gs/sk", "No such file"),
        ("sh -c 'echo $(echo'", "syntax error: unexpected end of input"),
        # the desktop clipboard, held by the compositor (clip uses libmosgui like the GUI apps)
        ("echo one > /tmp/c1; echo two three >> /tmp/c1; clip < /tmp/c1; echo \"[$(clip -o)]\"", "[one\ntwo three]\n"),
        ("echo piped | clip; clip -o | grep -c piped", "\n1\n"),
        ("clip -c; echo \"<$(clip -o)>\"", "\n<>\n"),
        # job control: ^Z stops the foreground job; jobs, bg, fg, kill %N, wait
        ("sleep 300", "Stopped", (b"\x1a", 1.0)),
        ("echo status=$?; ps | grep sleep", "stopped"),
        ("bg", "[1] sleep 300 &"),
        ("jobs", "Running    sleep 300"),
        ("fg %1", "^C", 1.0),
        ("echo status=$?", "status=130"),
        ("sleep 300 | cat &", "[1] "),
        ("kill %1; wait; echo waited=$?", "waited=0"),
        ("jobs; echo none=$?", "$?\nnone=0"),
        ("cat &", "[1] "),
        ("sleep 1; jobs", "Stopped    cat"),              # background read: SIGTTIN
        ("kill -KILL %1; sleep 1; echo gone=$?", "SIGKILL    cat"),
        ("sleep 1 & echo first; wait; echo second=$?", "first\nsecond=0"),
        # without job control (sh -c, scripts): wait waits, wait PID gives its status, no zombies
        ("sh -c '(sleep 1; echo late) & wait; echo after'", "late\nafter"),
        ("sh -c '(exit 3) & wait $!; echo st=$?'", "st=3"),
        ("sh -c 'for i in 1 2 3; do true & done; sleep 1; true; ps | grep -c zombie'", "\n0\n"),
        # grep's regular expressions, head and tail counts, find
        ("echo one > /tmp/g; echo two >> /tmp/g; echo three >> /tmp/g; grep -E 'one|three' /tmp/g | wc", "2 2 10"),
        ("grep -c '^t' /tmp/g; grep -n -i TWO /tmp/g; grep -v -e o /tmp/g; grep -w -F tw /tmp/g; echo w=$?",
         "\n2\n2:two\nthree\nw=1"),
        ("head -2 /tmp/g; head -c 3 /tmp/g; echo; tail -1 /tmp/g; tail -n +2 /tmp/g | head -n 1; tail -c 4 /tmp/g",
         "one\ntwo\none\nthree\ntwo\nree"),
        ("dmesg | grep -q 'kernel starting' && echo found", "\nfound\n"),
        ("mkdir -p /tmp/f/a; touch /tmp/f/a/x.c /tmp/f/y.C; find /tmp/f -name '*.c'; find /tmp/f -type d -maxdepth 1;"
         " find /tmp/f -iname '*.c' | wc", "/tmp/f/a/x.c\n/tmp/f\n/tmp/f/a\n2 2 24"),
        # SDK examples, compiled on the host with moscc / mosc++
        ("hello a b", "Hello from C on MOS"),
        ("hellocpp", "caught: exceptions work"),
        ("threads", "(correct)"),
        ("process", "said: message from child"),
        ("fileio", "fileio demo done"),
        ("memory", "mapped 8 MiB"),
        # TinyCC on MOS (ports/tcc): compile and run C programs (tests/tcc), and tcc itself
        ("tcc -v", "tcc version 0.9.28rc (%s MOS)" % {"aarch64": "AArch64", "armv7": "ARM eabihf"}.get(plat.arch, "x86_64")),
        ("export T=/usr/share/tcc/tests; tcc $T/hello.c -o hello; ./hello a b",
         "hello from tcc on MOS, argc=3"),
        ("tcc -c $T/calc.c; tcc -c $T/calc_main.c; tcc calc_main.o calc.o -o calc; ./calc '1 2 + 4 *'",
         "calc: 1 2 + 4 * = 12.00 (2 ops)"),
        ("tcc $T/sys.c -o sys -lm -lpthread; ./sys", "sys: 0 failed"),
        # tcc -run (a temporary executable) and #! scripts, in C and for the shell
        ("tcc -run $T/hello.c a b", "hello from tcc on MOS, argc=3"),
        ("cp $T/script.c s.c; chmod 755 s.c; ./s.c one two; echo rc=$?", "s.c one two\nrc=7"),
        ("echo '#!/bin/sh' > s.sh; echo 'echo n=$# 1=$1 all=\"$*\"; shift; echo after=$@' >> s.sh; chmod 755 s.sh; "
         "./s.sh a 'b c'", "n=2 1=a all=a b c\nafter=b c"),
        ("sh -c 'echo $0 $2' x y z", "\nx z"),
        ("sh -c 'ls \"$@\"' n 'no such'", "no such:"),
        ("ls /tmp | grep -c tcc-run", "\n0\n"),
        ("tcc $T/wide.c -o wide; ./wide", "[GR\u00dc\u00df \u0391\u0392 \u4e2d] 9 chars 10 columns utf-8"),
        # db (user/bin/db.c, ptrace): breakpoints, stepping and variables in a tcc -g program
        ("tcc -g $T/dbt.c -o dbt; db -q -batch -ex 'break square' -ex run -ex bt -ex 'p x' -ex c -ex 'p x' dbt",
         "Breakpoint 1, square () at dbt.c:7\n7\t    int r = x * x;"),
        ("db -q -batch -ex 'b square' -ex r -ex bt dbt", "in main () at dbt.c:15"),
        # a static PIE built by gcc: db moves its symbols to where the image was loaded
        # the system's programs are built by the host gcc: their lines come from DWARF
        ("db -q -batch -ex 'b main' -ex r -ex c /bin/echo hi", "\nBreakpoint 1, main () at fileutils.c:7"),
        ("db -q -batch -ex 'b main' -ex r -ex bt -ex c /bin/echo hi", "#0  main () at fileutils.c:7"),
        ("db -q -batch -ex 'b square' -ex r -ex c -ex 'p x' dbt", "(db) p x\n$ = 2"),
        ("db -q -batch -ex 'b square' -ex r -ex finish dbt", "Value returned: 1"),
        ("db -q -batch -ex 'b square' -ex r -ex delete -ex c dbt", "total=14 counter=21 debug me\n[process"),
        ("db -q -batch -ex 'b main' -ex r -ex n -ex n -ex n -ex s dbt", "square () at dbt.c:7"),
        ("db -q -batch -ex 'b dbt.c:16' -ex r -ex 'info locals' dbt", "total = 14"),
        ("db -q -batch -ex 'b 16' -ex r -ex 'p counter' -ex 'p/x total' -ex 'x/s name' dbt",
         "$ = 7\n(db) p/x total\n$ = 0xe\n(db) x/s name\n0x"),
        ("db -q -batch -ex 'b 16' -ex r -ex 'set $%s = 0' -ex kill dbt" % {"x86_64": "rax", "armv7": "r0"}.get(plat.arch, "x0"),
         "[process killed]"),
        ("echo 'list square' | db -q dbt", "6\tint square(int x) {"),
        # conditional breakpoints and hardware watchpoints (ptrace PTRACE_SETWATCH)
        ("db -q -batch -ex 'b square if x == 3' -ex r -ex 'p x' -ex 'info break' dbt",
         "(db) p x\n$ = 3\n(db) info break\nNum  Address             What\n1    0x"),
        ("db -q -batch -ex 'b square if x == 3' -ex 'info break' dbt", "\tstop only if x == 3"),
        ("db -q -batch -ex 'b square' -ex 'condition 1 x >= 2' -ex r -ex 'p x' dbt", "(db) p x\n$ = 2"),
        ("db -q -batch -ex 'b 14' -ex r -ex 'watch total' -ex c -ex c dbt",
         "Hardware watchpoint 2: total\n(db) c\n\nHardware watchpoint 2: total\n\nOld value = 0\nNew value = 1\n"),
        ("db -q -batch -ex 'b 14' -ex r -ex 'watch total' -ex c -ex c dbt", "Old value = 1\nNew value = 5\n"),
        ("db -q -batch -ex 'b main' -ex r -ex 'watch counter' -ex c -ex c dbt",
         "Old value = 7\nNew value = 21\n"),
        ("db -q -batch -ex 'b main' -ex r -ex 'watch counter' -ex c -ex c dbt",
         "exited with code 14]\nWatchpoint 2 deleted."),
        ("db -q -batch -ex 'b main' -ex r -ex 'awatch counter' -ex c dbt",
         "Hardware access (read/write) watchpoint 2: counter\n\n"),
        # make (user/bin/make.c) and ar (tcc -ar) build the same program from tests/tcc/Makefile
        # (copies of the sources: the Pi has no clock, so the image's files are dated in the future there)
        ("cp $T/calc.c $T/calc_main.c $T/calc.h .; make -f $T/Makefile T=.; ./calc2 '1 2 + 4 *'",
         "calc: 1 2 + 4 * = 12.00 (2 ops)"),
        ("make -f $T/Makefile T=.", "make: 'calc2' is up to date."),
        ("ar t libcalc.a", "calc.o"),
        ("make -f $T/Makefile version", "built with tcc 0.9.28rc"),
        ("make -f $T/Makefile T=. clean; make -n -f $T/Makefile T=.", "ar rcs libcalc.a calc.o"),
        ("make -f $T/Makefile nosuch; echo rc=$?", "No rule to make target 'nosuch'.  Stop.\nrc=2"),
        # make -j: two recipes at once (and one at a time without -j), a parallel build of the
        # calculator, and a failure that waits for the job still running
        ("rm -f j.log; make -f $T/Makefile jpar; rm -f j.log; make -j2 -f $T/Makefile jpar",
         "a1\na2\nb\na1\nb\na2"),
        ("make -f $T/Makefile T=. clean; make -j4 -f $T/Makefile T=. calc2 && ./calc2 '2 3 *'",
         "calc: 2 3 * = 6.00 (1 ops)"),
        ("make -j2 -f $T/Makefile jfail; echo rc=$?", "Waiting for unfinished jobs....\nslow job done\nrc=2"),
        # the job server: two sub-makes under make -j3 run three jobs at once, not two or four;
        # a sub-make given its own -j leaves it
        ("rm -f js.log; make -j3 -f $T/Makefile T=$T jsrv", "start\n+\n+\n+\n-"),
        ("rm -f js.log; make -j2 -f $T/Makefile jw1 jw2 jw3; echo start; cat js.log", "start\n+\n+\n-"),
        ("make -j3 -f $T/Makefile T=$T jforce",
         "make: warning: -j1 forced in submake: resetting jobserver mode.\nbuilt with tcc"),
        # VPATH and vpath find the sources in src/ and inc/ ($< is src/calc.c); lib(member)
        # targets are dated by the member's time in the archive; ar r replaces one member and
        # keeps the others
        ("mkdir vp; cd vp; mkdir src inc; cp $T/calc.c $T/calc_main.c src; cp $T/calc.h inc; "
         "make -f $T/vpath.mk; ./calc3 '3 4 +'",
         "tcc -Iinc -c -o calc.o src/calc.c\nar rcs libcalc3.a calc.o\ntcc -o calc3 calc_main.o libcalc3.a\n"
         "calc: 3 4 + = 7.00 (1 ops)"),
        ("make -f $T/vpath.mk", "make: 'calc3' is up to date."),
        ("sleep 1.2; echo >> src/calc.c; make -f $T/vpath.mk",
         "tcc -Iinc -c -o calc.o src/calc.c\nar rcs libcalc3.a calc.o\ntcc -o calc3 calc_main.o libcalc3.a"),
        ("make -f $T/vpath.mk both; ar t libcalc3.a; cd ..",
         "member calc_main.o of libcalc3.a from calc_main.o\nar rcs libcalc3.a calc_main.o\n"
         "calc.o\ncalc_main.o"),
        # GPATH: calc.o found in src/ is rebuilt in place; a member name of more than 15
        # characters goes into ar's long-name table and make reads its date from there
        ("mkdir gp; cd gp; mkdir src inc; cp $T/calc.c src; cp $T/calc.c calculator_long_name.c; "
         "cp $T/calc.h inc; tcc -Iinc -c -o src/calc.o src/calc.c; sleep 1.2; echo >> src/calc.c; "
         "make -f $T/gpath.mk",
         "tcc -Iinc -c -o src/calc.o src/calc.c\ntcc -Iinc -c -o calculator_long_name.o calculator_long_name.c\n"
         "ar rcs libgp.a calculator_long_name.o"),
        ("make -f $T/gpath.mk; ar t libgp.a; cd ..", "make: Nothing to be done for 'all'.\ncalculator_long_name.o"),
        # the display driver: its modes, and a mode change the compositor follows
        ("display", "driver:    %s" % {"pc": "bochs", "virt": "ramfb", "rpi3": "rpi"}.get(plat.machine, "?")),
        ("display -l | grep -c 640x480", "\n1\n"),
        # (only the mode line: the compositor's console message may come between the two outputs)
        ("display -s 800x600; display | grep mode:", "\nmode:      800x600, 32 bpp"),
        ("display -s 801x600", "not a mode of this display"),
        ("display -s 1024x768; dmesg | grep -c 'display: mode'", "display: 1024x768\n"),
        ("su user -c 'display -s 640x480'", "Operation not permitted"),
        # play (user/bin/play.c): these machines have no USB audio device (q35 and the virt PCIe boot do)
        ("play -t 440 100", "play: no USB audio device"),
        ("play /etc/passwd", "play: /etc/passwd: not a WAV file"),
        # the console's window size (stty, TIOCSWINSZ), then back to unknown for the tests after it
        ("stty rows 30 cols 100; stty size; stty rows 0 cols 0; stty", "30 100\nrows 0; columns 0; cooked"),
        # edit (user/bin/edit.c): type two lines, save with ^S, quit with ^Q
        ("edit /tmp/e.txt; echo rc=$?; cat /tmp/e.txt", "rc=0\nhello\nworld", (b"hello\rworld\x13\x11", 1.0)),
        ("tcc -o tcc2 /usr/src/tcc/tcc.c; ./tcc2 -v", "tcc version", 120),
        ("./tcc2 -o tcc3 /usr/src/tcc/tcc.c; cmp tcc2 tcc3; rm tcc2 tcc3", "identical", 120),
        # the manual (man/, tools/mkman.py) and the pager
        ("man -w printf", "/usr/share/man/man3/stdio.3"),
        ("man printf | head -n 1", "STDIO(3)"),
        ("man -k socket", "socket(3)"),
        ("man -f malloc", "malloc(3)"),
        ("man 2 syscall | grep SPAWN", "15  SPAWN"),
        ("man nosuchpage; echo rc=$?", "rc=1"),
        ("man ls", "--More--", (b"q", 1.0)),
        ("man sh | more", "--More--", (b"q", 1.0)),
        # the line editor (user/bin/sh.c): moving the cursor and inserting, Home, End, Delete,
        # ^A ^E ^K ^Y ^W ^U, history (Up, !! !$ !-N, history, ^R), Tab completion, aliases,
        # builtins with redirections and in pipelines, and ~/.shrc
        ("cd /tmp; echo abcd\x1b[D\x1b[DX", "\nabXcd\n"),
        ("hello world\x01echo \x05\x1b[D\x1b[D\x1b[D\x1b[D\x1b[D\x0bthere \x19", "\nhello there world\n"),
        ("xyz abc\x17\x15echo cleared", "\ncleared\n"),
        ("Xecho delete-ok\x1b[H\x1b[3~\x1b[F", "\ndelete-ok\n"),
        ("echo hist-one", "hist-one"),
        ("\x1b[A", "\nhist-one\n"),
        ("!!", "echo hist-one\nhist-one\n"),
        ("echo first second", "first second"),
        ("echo !$", "echo second\nsecond\n"),
        ("!-2", "echo first second\nfirst second\n"),
        ("history 3", "  echo second\n"),
        ("\x12hist-o", "\nhist-one\n"),
        ("history | grep -c 'echo first second'", "\n3\n"),
        ("!nosuchevent", "!nosuchevent: event not found"),
        ("ech\ttab-ok", "\ntab-ok\n"),
        ("mkdir -p tc; cd tc; touch 'sp ace.txt' sub1 sub2; export ZZVAR=var-ok", ""),
        ("ls sp\t", "\nsp ace.txt"),
        ("echo sub\t\t", "sub1  sub2\n"),
        ("echo $ZZV\t", "\nvar-ok\n"),
        ("cd ..; stty cols 20", ""),
        ("echo 0123456789abcdefghijklmn\x01\x1b[C\x1b[C\x1b[C\x1b[C\x1b[CX", "\nX0123456789abcdefghijklmn\n"),
        ("stty cols 0; alias greet='echo hi-alias'", ""),
        ("greet there", "\nhi-alias there\n"),
        ("alias", "alias greet='echo hi-alias'"),
        ("unalias greet", ""),
        ("greet", "command not found"),
        ("pwd > pwd.txt; cat pwd.txt", "\n/tmp\n"),
        ("help | grep unalias", "unalias NAME|-a"),
        ("echo \"alias rcok='echo shrc-ok'\" > ~/.shrc; sh", ""),
        ("rcok", "\nshrc-ok\n"),
        ("exit", ""),
        ("rm ~/.shrc", ""),
        # scripting (user/bin/sh.c): variables, $((...)), if/while/until/for/case, functions,
        # local, return, test and [, ${...}, set --, eval, read, subshells, groups, `...`,
        # 2> and 2>&1, lines typed in parts (the "> " prompt), and script files
        ("x=5; y=$((x * 2 + 1)); echo y=$y", "\ny=11\n"),
        ("if [ $x -gt 3 ]; then echo big; elif [ $x -eq 3 ]; then echo three; else echo small; fi", "\nbig\n"),
        ("i=0; while [ $i -lt 3 ]; do echo w$i; i=$((i+1)); done", "\nw0\nw1\nw2\n"),
        ("until [ $i -eq 0 ]; do i=$((i-1)); done; echo u$i", "\nu0\n"),
        ("for n in 1 2 3 4 5; do [ $n = 2 ] && continue; [ $n = 4 ] && break; echo n$n; done", "\nn1\nn3\n"),
        ("case hello.c in *.h) echo hdr;; *.c|*.cc) echo src;; *) echo other;; esac", "\nsrc\n"),
        ("add() { local s=$(( $1 + $2 )); echo sum $s; return 3; }; add 2 40; echo rc=$? s=$s.", "\nsum 42\nrc=3 s=.\n"),
        ("fact() { if [ $1 -le 1 ]; then echo 1; else echo $(( $1 * $(fact $(( $1 - 1 ))) )); fi; }; fact 6", "\n720\n"),
        ("p=/usr/lib/libc.a; echo ${p##*/} ${p%/*} ${#p} ${nosuch:-dflt} ${nosuch:=set} $nosuch", "\nlibc.a /usr/lib 15 dflt set set\n"),
        ("set -- one 'two three'; echo $#; for a in \"$@\"; do echo \"<$a>\"; done", "\n2\n<one>\n<two three>\n"),
        ("v='1 2   3'; for w in $v; do echo w=$w; done", "\nw=1\nw=2\nw=3\n"),
        ("test -d / && echo isdir; [ -z '' ] && echo empty; [ ! -f /nosuch ] && echo nofile", "\nisdir\nempty\nnofile\n"),
        ("echo 'a b' | while read p q; do echo \"[$q|$p]\"; done", "\n[b|a]\n"),
        ("eval 'echo ev-$((2+3))'; echo `echo bq` $(echo dollar)", "\nev-5\nbq dollar\n"),
        ("( echo sub; exit 4 ); echo sub=$?; { echo g1; echo g2; } | grep -c g", "\nsub\nsub=4\n2\n"),
        ("cat /nosuch 2>/dev/null || echo quiet; cat /nosuch 2>&1 | grep -c nosuch", "grep -c nosuch\nquiet\n1\n"),
        ("ZZ=temp sh -c 'echo in-$ZZ'; echo out-$ZZ.", "\nin-temp\nout-.\n"),
        ("if true\rthen echo ml-ok\rfi", "\nml-ok\n"),
        ("while true\r\x03echo after-cancel", "\nafter-cancel\n"),
        ("echo 'g() { echo script-$1-$#; }' > s.sh; echo 'g \"$@\"; exit 5' >> s.sh; sh s.sh a b; echo rc=$?", "\nscript-a-2\nrc=5\n"),
        # the root file system keeps what is written to it
        ("echo persist-%s > /root/p.txt; cat /root/p.txt" % plat.name, "persist-" + plat.name),
    ]
    if plat.machine == "rpi3":
        script += [("cat /mnt/usb0p1/NOTE.TXT", "hello-from-usb-stick")]
    if plat.gcc_make():   # GNU binutils and GCC for MOS (toolchain/build.sh, make GCC=1) in /usr/bin
        script += gcc_steps(plat)
    if plat.net:   # QEMU user network: host is 10.0.2.2; peers started by start_host_servers
        script += [
            ("ifconfig", "inet 10.0.2.15"),
            ("ping -c 2 10.0.2.2", "2 received"),
            ("ifconfig", "scope global (autoconf)"),
            ("ping6 -c 2 fec0::2", "2 received"),
            ("nslookup mos.test 10.0.2.2:%d" % DNS_PORT, "Address: 10.1.2.3"),
            ("nslookup mos.test 10.0.2.2:%d" % DNS_PORT, "Address: fd00::1:2:3"),
            ("echo hello-tcp | nc 10.0.2.2 %d" % TCP_ECHO_PORT, "hello-tcp"),
            ("udpsend 10.0.2.2 %d hi-udp" % UDP_ECHO_PORT, "hi-udp"),
            ("tcp_client 10.0.2.2 %d sdk-tcp" % TCP_ECHO_PORT, "sdk-tcp"),
            ("udp_echo client 10.0.2.2 %d sdk-udp" % UDP_ECHO_PORT, "udp echo reply: sdk-udp"),
            ("nc 10.0.2.2 %d < /bin/sh > /tmp/sh.copy; cmp /bin/sh /tmp/sh.copy" % TCP_ECHO_PORT, "identical"),
            ("nc -l 7 -e &", "["),
        ]
    for step in script:
        c, expect = step[0], step[1]
        extra = step[2] if len(step) > 2 else None
        key, interrupt_after = extra if isinstance(extra, tuple) else (b"\x03", extra if isinstance(extra, float) else None)
        answers = extra if isinstance(extra, list) else []
        limit = extra if isinstance(extra, int) else 30   # seconds (times plat.slow)
        if not booted:
            break
        mark = len(text())
        send_line(c)
        t0 = time.time()
        ok = False
        if interrupt_after is not None:   # type ^C (or the given key) while the command runs
            time.sleep(interrupt_after * slow)
            con.send(key)
        for prompt_text, answer in answers:   # answer interactive prompts (passwords...)
            t1 = time.time()
            while time.time() - t1 < 15 * slow and prompt_text not in text()[mark:]:
                time.sleep(0.1)
            mark2 = len(text())
            send_line(answer)
            while len(text()) == mark2 and time.time() - t1 < 15 * slow:   # let the program read it
                time.sleep(0.05)
        while time.time() - t0 < (10 if interrupt_after is not None else limit) * slow:
            out = text()[mark:]
            # kernel log lines ("[net] ...") can land after the prompt; ignore them, and the
            # compositor's line after a mode change, which can follow the prompt on its line
            tail = "\n".join(l for l in re.sub(r"compositor: \d+x\d+", "", out).rstrip().split("\n")
                             if not l.startswith("[")).rstrip()
            if expect in out and (tail.endswith(("$", "#")) or c.endswith("&")):
                ok = True
                break
            time.sleep(0.1)
        results.append(Result("sh: " + c, "shell", ok, "" if ok else repr(text()[mark:][-200:])))
    if booted and plat.net:
        check_inbound_tcp(results, plat.hostfwd)
    send_line("poweroff 0")
    code = con.wait(20 * slow)
    results.append(Result("shell_poweroff", "shell", code == plat.exit_status(0), "qemu exit %s" % code))
    open(os.path.join(plat.pout, "shell-session.log"), "w").write(text())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--platform", default="x86_64-pc",
                    help="platform(s) to test, comma-separated, or 'all': %s" % ", ".join(Platform.ALL))
    ap.add_argument("--build-type", default="debug", help="debug or release (build/<arch>-<type>)")
    ap.add_argument("--timeout", type=int, default=90, help="seconds without log output before a boot counts as hung")
    ap.add_argument("--no-host", action="store_true", help="skip the host-side tests")
    ap.add_argument("--no-build", action="store_true", help="test what is built (no make)")
    ap.add_argument("--only", help="comma-separated parts to run: host, fsx; on every platform test, shell, "
                                   "power, crash; x86_64-pc variant chains pc, q35, uefi, ramdisk, nvme, big, and kpad (the large-kernel boots)")
    ap.add_argument("--gcc", action="store_true", help="build the image with GNU binutils and GCC for MOS "
                    "(make GCC=1; toolchain/build.sh first) and test them in the shell session")
    a = ap.parse_args()
    if a.gcc:
        GCC_MAKE[:] = ["GCC=1", "IMG_MB=320"]
    names = Platform.ALL if a.platform == "all" else a.platform.split(",")
    for n in names:
        if n not in Platform.ALL:
            ap.error("unknown platform %s (known: %s)" % (n, ", ".join(Platform.ALL)))
    plats = [Platform(n, a.build_type, i) for i, n in enumerate(names)]
    uefi = os.path.exists(OVMF_CODE)
    host_build = os.path.join("build", "host")

    # Independent parts run at the same time, each with its own results and disk image. The
    # boots within one chain share an image and depend on each other: the boot counter must
    # advance from one to the next, whatever disk controller the image is attached to.
    def boot(plat, img, label, results):
        smp, mem, timeout, cpu, variant = 2, "512M", a.timeout, "qemu64,+apic", label
        if label.startswith("smp"):   # 1 CPU without SMEP/SMAP/RDRAND (fallback paths), 4 CPUs with them
            smp, variant = int(label[3:]), None
            cpu = "qemu64,+apic" if smp == 1 else SECURE_CPU
        elif label in ("laptop", "ramdisk") or label.startswith("nvme"):
            smp, mem, cpu = 8, "3G", LAPTOP_CPU
            variant = "nvme" if label.startswith("nvme") else label
        elif label == "big":   # RAM in 3..3.5 GiB and above 4 GiB, more than 32 CPUs, 32-bit DMA devices
            smp, mem, cpu = BIG_CPUS, "6G", SECURE_CPU
        elif label in ("q35", "uefi"):
            cpu = SECURE_CPU
        with cpus.take(smp):
            log = "serial-%s.log" % label
            try:
                run_qemu(img, smp, mem, timeout, os.path.join(WORK, log), [], results, label, variant=variant, cpu=cpu)
            finally:
                if os.path.exists(os.path.join(WORK, log)):
                    shutil.copyfile(os.path.join(WORK, log), os.path.join(plat.pout, log))

    def chain(plat, name, labels, results):
        img = os.path.join(WORK, "mos-test-%s.img" % name)
        shutil.copyfile(plat.test_image, img)
        for label in labels:
            boot(plat, img, label, results)
        if len(labels) == 1:   # a single boot: nothing to compare
            return
        counts = []
        for label in labels:
            p = os.path.join(plat.pout, "serial-%s.log" % label)
            m = re.search(r"PERSIST-COUNT (\d+)", open(p, errors="replace").read()) if os.path.exists(p) else None
            counts.append(int(m.group(1)) if m else None)
        ok = None not in counts and all(counts[i + 1] == counts[i] + 1 for i in range(len(counts) - 1))
        results.append(Result("disk_persistence_reboot_%s" % name, "fs", ok, "%s: boot counts %s" % (", ".join(labels), counts)))

    # builds first, one after another (the platforms share the host tools and SDK headers)
    failed_builds = []
    pre = []
    global FSXTOOL
    tool = os.path.join(host_build, "fsxtool")
    if subprocess.run(["make", "-s", tool], cwd=ROOT, capture_output=True).returncode == 0:
        FSXTOOL = os.path.join(ROOT, tool)
    for plat in plats:
        if a.no_build:
            continue
        r = plat.make()
        if r.returncode != 0:
            failed_builds.append(plat.name)
            pre.append(Result("build@" + plat.name, "build", False, (r.stdout + r.stderr)[-600:]))
        elif not plat.qemu:
            failed_builds.append(plat.name)
            pre.append(Result("qemu@" + plat.name, "build", False, "qemu-system-%s missing" % plat.arch))
        # every libc / libmosgui function, program and system call has a man page (tools/mkman.py)
        r = subprocess.run(["make", "-s", "ARCH=" + plat.arch, "MACHINE=" + plat.machine,
                            "BUILD=" + plat.build_type, "man-check"], cwd=ROOT, capture_output=True, text=True)
        pre.append(Result("man_coverage@" + plat.name, "man", r.returncode == 0, (r.stdout + r.stderr)[-600:]))

    cpus = CpuBudget(min(12, max(2, (os.cpu_count() or 2) * 3 // 4)))
    parts = []   # (part, platform or None, function, CPUs)
    if not a.no_host and os.path.exists(os.path.join(ROOT, "tests", "host")):
        parts.append(("host", None, lambda r: run_host_tests(host_build, r), 0))
    if not a.no_host:
        parts.append(("fsx", None, run_fsx_tests, 0))
    for plat in plats:
        if plat.name in failed_builds:
            continue
        if plat.name == "x86_64-pc":   # boots of the test image on many PC configurations
            parts.append(("pc", plat, lambda r, p=plat: chain(p, "pc", ["smp1", "smp4", "virtio", "ahci"], r), 0))
            parts.append(("q35", plat, lambda r, p=plat: chain(p, "q35", ["e1000e", "q35"], r), 0))
            if uefi:
                parts.append(("uefi", plat, lambda r, p=plat: chain(p, "uefi", ["uefi", "laptop"], r), 0))
                parts.append(("ramdisk", plat, lambda r, p=plat: chain(p, "ramdisk", ["ramdisk"], r), 0))
                parts.append(("nvme", plat, lambda r, p=plat: chain(p, "nvme", ["nvme", "nvme-reboot"], r), 0))
            parts.append(("big", plat, lambda r, p=plat: chain(p, "big", ["big"], r), 0))
            parts.append(("kpad", plat, lambda r, p=plat: run_large_kernel(p, r, uefi), 2))
        elif plat.machine == "virt":   # the test image on virtio-mmio, then on PCIe devices
            parts.append(("test", plat, lambda r, p=plat: run_virt_chain(p, r), 4))
        else:
            parts.append(("test", plat, lambda r, p=plat: run_test_boot(p, r), 4))
        parts.append(("shell", plat, lambda r, p=plat: run_shell_session(p, r), plat.smp))
        parts.append(("power", plat, lambda r, p=plat: run_power_sessions(p, r), plat.smp))
        parts.append(("crash", plat, lambda r, p=plat: run_crash_recovery(p, r), plat.smp))
    if a.only:
        only = a.only.split(",")
        parts = [p for p in parts if p[0] in only or (p[0] in ("pc", "q35", "uefi", "ramdisk", "nvme", "big") and "test" in only)]
    outcome = [[] for _ in parts]

    def run_part(i):
        part, plat, fn, ncpu = parts[i]
        try:
            with cpus.take(ncpu):
                fn(outcome[i])
        except Exception as e:   # a crashed part is a failure, not a shorter report
            outcome[i].append(Result("part-" + part, "runner", False, repr(e)))
        if plat:   # name@platform, and name@platform:variant for the PC's variant boots
            for r in outcome[i]:
                r.name = r.name.replace("@", "@%s:" % plat.name, 1) if "@" in r.name else r.name + "@" + plat.name

    threads = [threading.Thread(target=run_part, args=(i,)) for i in range(len(parts))]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    results = pre + [r for part in outcome for r in part]

    passed = sum(r.ok for r in results)
    failed = len(results) - passed
    lines = ["# MOS test report", "", "Generated %s; platforms: %s" % (time.strftime("%Y-%m-%d %H:%M:%S"), ", ".join(names)), "",
             "| Test | Subsystem | Result | Details |", "|---|---|---|---|"]
    for r in results:
        lines.append("| %s | %s | %s | %s |" % (r.name, r.subsystem, "PASS" if r.ok else "**FAIL**",
                                               r.details.replace("|", "/")))
    lines += ["", "**%d passed, %d failed**" % (passed, failed)]
    report = "\n".join(lines) + "\n"
    os.makedirs(os.path.join(ROOT, "build"), exist_ok=True)
    open(os.path.join(ROOT, "build", "test-report.md"), "w").write(report)
    for r in results:
        print("%-4s %-10s %s %s" % ("PASS" if r.ok else "FAIL", r.subsystem, r.name, r.details))
    print("%d passed, %d failed" % (passed, failed))
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
