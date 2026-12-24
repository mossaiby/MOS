#!/usr/bin/env python3
"""MOS automated test runner.

1. Host unit tests (tests/host/*, built with the host compiler).
2. QEMU boot of the test image (boot flag bit 0): the kernel runs its KTEST
   suites, prints results on COM1 and exits QEMU through isa-debug-exit.

Writes build/<cfg>/test-report.md and exits non-zero on any failure."""
import argparse
import atexit
import contextlib
import os
import re
import shutil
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


BIG_CPUS = 40
# Disk images and serial logs of running machines. The build tree may be on /mnt/<drive>, where
# every guest disk write and log character is a round trip to Windows: boots took minutes.
WORK = tempfile.mkdtemp(prefix="mos-test-")
atexit.register(shutil.rmtree, WORK, ignore_errors=True)
HARD_LIMIT = 600   # seconds for one test boot


def usb_input_injector(log_path, qmp_path, deadline):
    """When the kernel's usb_hid_reports test prints USB-INPUT-READY, inject a key press into
    the USB keyboard and an absolute move into the USB tablet through QMP. (No "device"
    argument: with -display none QEMU 10 aborts on it; QEMU routes the events to the USB
    keyboard and tablet, its most recently activated keyboard/absolute handlers.)"""
    import json
    import socket
    while time.time() < deadline:
        try:
            if "USB-INPUT-READY" in open(log_path, errors="replace").read():
                break
        except OSError:
            pass
        time.sleep(0.2)
    else:
        return
    try:
        s = socket.socket(socket.AF_UNIX)
        s.connect(qmp_path)
        f = s.makefile("rw")
        f.readline()                                   # greeting

        def cmd(obj):
            f.write(json.dumps(obj) + "\n")
            f.flush()
            while True:                                # skip asynchronous events
                reply = json.loads(f.readline())
                if "return" in reply or "error" in reply:
                    return reply

        cmd({"execute": "qmp_capabilities"})
        for down in (True, False):
            cmd({"execute": "input-send-event", "arguments": {"events": [
                {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": "x"}}}]}})
            time.sleep(0.1)
        cmd({"execute": "input-send-event", "arguments": {"events": [
            {"type": "abs", "data": {"axis": "x", "value": 20000}},
            {"type": "abs", "data": {"axis": "y", "value": 10000}}]}})
        s.close()
    except (OSError, ValueError):
        pass


def run_qemu(image, smp, mem, timeout, log_path, extra, results, label, variant=None, cpu="qemu64,+apic"):
    virtio = variant is not None
    if variant == "virtio":   # VirtIO disk + NIC instead of IDE + e1000 (no USB controller)
        devices = ["-drive", "file=%s,format=raw,if=virtio" % image,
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
                   "-device", "usb-kbd,bus=xhci.0,port=1.1,id=ukbd", "-device", "usb-tablet,bus=xhci.0,port=2,id=utab"]
    else:
        devices = ["-drive", "file=%s,format=raw,if=ide" % image,
                   "-netdev", "user,id=n0", "-device", "e1000,netdev=n0",
                   "-device", "piix3-usb-uhci,id=uhci", "-device", "usb-hub,bus=uhci.0,port=1",
                   "-device", "usb-kbd,bus=uhci.0,port=1.1,id=ukbd", "-device", "usb-tablet,bus=uhci.0,port=2,id=utab"]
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
        injector = threading.Thread(target=usb_input_injector, args=(log_path, qmp_path, t0 + HARD_LIMIT), daemon=True)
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
    if variant in ("uefi", "laptop", "ramdisk", "nvme"):   # really started by the UEFI loader, not by the BIOS path
        ok = ok and "MOS uefi: loader started" in log and "] UEFI boot" in log
    if variant == "laptop":
        ok = ok and "root file system on usb0p1" in log and "nvme0n1: 16 MiB" in log
    if variant == "nvme":
        ok = ok and "root file system on nvme0n1p1" in log and "nvme0: shut down" in log
    if variant == "big":
        ok = ok and "[smp] %d CPU(s) online" % BIG_CPUS in log
    if variant == "ramdisk":
        ok = ok and "root file system on rd0" in log
    detail = "%.1fs" % dt
    if timed_out:
        detail += ", timeout"
    if panic:
        detail += ", panic: " + panic.group(1).strip()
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


def start_host_servers():
    import socket
    import threading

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
            if name == "mos.test":
                ans = b"\xc0\x0c\x00\x01\x00\x01\x00\x00\x00\x3c\x00\x04" + bytes([10, 1, 2, 3])
                r = hdr + b"\x00\x01\x00\x00\x00\x00" + q[12:qend] + ans
            else:
                r = q[:2] + b"\x81\x83" + q[4:6] + b"\x00\x00\x00\x00\x00\x00" + q[12:qend]
            s.sendto(r, a)

    for fn in (tcp_echo, udp_echo, dns):
        threading.Thread(target=fn, daemon=True).start()
    time.sleep(0.2)


def check_inbound_tcp(results):
    """Host connects through the QEMU port forward to 'nc -l 7 -e' running on MOS."""
    import socket
    ok, detail = False, ""
    for _ in range(20):
        try:
            c = socket.create_connection(("127.0.0.1", HOSTFWD_PORT), timeout=5)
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


MOSFS_OFFSET = 16384 * 512   # MOSFS partition start inside the disk image (tools/mkimage.py)
ROOT_PASSWORD = os.environ.get("ROOT_PASSWORD", "root")   # build defaults (Makefile)
USER_PASSWORD = os.environ.get("USER_PASSWORD", "user")


def console_login(send, wait_for, user="root", password=None):
    """Log in at the serial console (MOS login: / Password:). Returns True at the shell prompt."""
    if password is None:
        password = ROOT_PASSWORD if user == "root" else USER_PASSWORD
    if not wait_for("MOS login:", 60):
        return False
    send(user)
    if not wait_for("Password:", 15):
        return False
    send(password)
    return wait_for("# " if user == "root" else "$ ", 20)


def run_power_sessions(build, results):
    """ACPI: `reboot` must reset the machine (with -no-reboot QEMU then exits with status 0),
    and the virtual power button (QMP system_powerdown) must shut MOS down in an orderly way
    (sync, then the debug-exit device: status 1)."""
    import json
    import socket
    src = os.path.join(build, "mos.img")
    if not os.path.exists(src):
        return
    for case in ("reboot", "button"):
        img = os.path.join(WORK, "mos-power.img")
        shutil.copyfile(src, img)
        qmp_path = "/tmp/mos-qmp-%d-power.sock" % os.getpid()
        if os.path.exists(qmp_path):
            os.remove(qmp_path)
        cmd = ["qemu-system-x86_64", "-machine", "pc", "-cpu", SECURE_CPU, "-smp", "2", "-m", "512M",
               "-drive", "file=%s,format=raw,if=ide" % img, "-serial", "stdio", "-display", "none",
               "-no-reboot", "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04", "-nic", "none",
               "-qmp", "unix:%s,server,nowait" % qmp_path]
        p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        buf = bytearray()
        lock = threading.Lock()

        def reader():
            while True:
                b = p.stdout.read1(4096)
                if not b:
                    break
                with lock:
                    buf.extend(b)

        threading.Thread(target=reader, daemon=True).start()

        def text():
            with lock:
                return ANSI.sub("", buf.decode("utf-8", "replace")).replace("\r", "")

        def wait_for(s, timeout=30):
            t0 = time.time()
            while time.time() - t0 < timeout:
                if s in text():
                    return True
                time.sleep(0.1)
            return False

        def send_line(s):
            p.stdin.write((s + "\r").encode())
            p.stdin.flush()

        booted = console_login(send_line, wait_for)
        detail = ""
        if case == "reboot":
            if booted:
                send_line("reboot")
            want, name = 0, "acpi_reboot"
        else:
            want, name = 1, "acpi_power_button"
            if booted:
                try:
                    q = socket.socket(socket.AF_UNIX)
                    q.connect(qmp_path)
                    f = q.makefile("rw")
                    f.readline()
                    for c in ({"execute": "qmp_capabilities"}, {"execute": "system_powerdown"}):
                        f.write(json.dumps(c) + "\n")
                        f.flush()
                        f.readline()
                    q.close()
                except (OSError, ValueError) as e:
                    detail = "QMP: %s" % e
        try:
            code = p.wait(timeout=30)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()
            code = None
        out = text()
        ok = booted and code == want
        if case == "reboot":
            ok = ok and "reboot requested" in out
        else:
            ok = ok and "power button enabled" in out and "power button: shutting down" in out
        if not ok:
            detail = (detail + " qemu exit %s; " % code + repr(out[-300:])).strip()
        results.append(Result(name, "shell", ok, detail))
        if os.path.exists(qmp_path):
            os.remove(qmp_path)


def run_crash_recovery(build, results):
    """Power-cut test: QEMU is killed while the shell copies, renames and deletes files.
    After every cut, (1) the host tool recovers a copy of the disk (journal replay with the
    same core code) and checks it, (2) MOS boots the crashed disk itself: it must replay,
    find no inconsistency and reach the shell prompt."""
    src = os.path.join(build, "mos.img")
    img = os.path.join(WORK, "mos-crash.img")
    snap = os.path.join(WORK, "mos-crash-snapshot.img")
    tool = os.path.join(build, "host", "mosfs")
    if not os.path.exists(src) or not os.path.exists(tool):
        return
    shutil.copyfile(src, img)
    full_log = []

    def work(i):
        bins = ("sh", "ls", "ptest", "utest", "cxxtest", "editor", "files")
        steps = ["mkdir /tmp/c%d" % i] + ["cp /bin/%s /tmp/c%d/%s" % (b, i, b) for b in bins]
        steps += ["rm /tmp/c%d/ls" % i, "mv /tmp/c%d/sh /tmp/c%d/sh2" % (i, i), "rm /tmp/c%d/utest" % i]
        return "; ".join(steps)

    delays = (0.5, 1.5, 3.0, 6.5, None)   # None: final verification boot only
    for rnd, delay in enumerate(delays):
        cmd = ["qemu-system-x86_64", "-machine", "pc", "-smp", "2", "-m", "512M",
               "-drive", "file=%s,format=raw,if=ide" % img, "-serial", "stdio", "-display", "none",
               "-no-reboot", "-netdev", "user,id=n0", "-device", "e1000,netdev=n0"]
        p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        buf = bytearray()

        def reader():
            while True:
                b = p.stdout.read1(4096) if hasattr(p.stdout, "read1") else p.stdout.read(1)
                if not b:
                    break
                buf.extend(b)

        threading.Thread(target=reader, daemon=True).start()

        def wait_buf(s, timeout):
            t0 = time.time()
            while time.time() - t0 < timeout:
                if s.encode() in buf:
                    return True
                time.sleep(0.1)
            return False

        def send_line(s):
            p.stdin.write((s + "\r").encode())
            p.stdin.flush()

        logged_in = console_login(send_line, wait_buf)
        log = buf.decode(errors="replace")
        if rnd > 0:   # this boot recovers from the previous power cut
            m = re.search(r"check after unclean shutdown: (\d+) problem", log)
            replay = re.search(r"journal replayed (\d+)", log)
            ok = logged_in and (m is None or m.group(1) == "0")
            results.append(Result("crash_boot_after_cut_%d" % rnd, "fs", ok,
                                  "MOS: replayed %s transaction(s), check %s" %
                                  (replay.group(1) if replay else "0", m.group(1) + " problem(s)" if m else "skipped (clean)")))
        if delay is not None and logged_in:
            p.stdin.write((work(rnd) + "\r").encode())
            p.stdin.flush()
            time.sleep(delay)
        p.kill()   # power cut
        p.wait()
        full_log.append(buf.decode(errors="replace"))
        if delay is None:
            break
        shutil.copyfile(img, snap)
        r = subprocess.run([tool, "--offset", str(MOSFS_OFFSET), "check", snap], capture_output=True, text=True)
        results.append(Result("crash_host_recovery_%d" % (rnd + 1), "fs", r.returncode == 0,
                              "cut after %.1fs: %s" % (delay, (r.stdout + r.stderr).strip().replace("\n", "; ")[-160:])))
    open(os.path.join(build, "crash-recovery.log"), "w").write("\n----\n".join(full_log))


def run_shell_session(build, results):
    """Boot the normal image, drive /bin/sh over the serial console, check outputs."""
    src = os.path.join(build, "mos.img")
    img = os.path.join(WORK, "mos-shelltest.img")
    if not os.path.exists(src):
        results.append(Result("shell-image", "shell", False, "mos.img missing"))
        return
    shutil.copyfile(src, img)
    cmd = ["qemu-system-x86_64", "-machine", "pc", "-cpu", SECURE_CPU, "-smp", "2", "-m", "512M",
           "-drive", "file=%s,format=raw,if=ide" % img, "-serial", "stdio", "-display", "none",
           "-no-reboot", "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04",
           "-netdev", "user,id=n0,hostfwd=tcp:127.0.0.1:%d-:7" % HOSTFWD_PORT, "-device", "e1000,netdev=n0"]
    servers = start_host_servers()
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    buf = bytearray()
    lock = threading.Lock()

    def reader():
        while True:
            b = p.stdout.read1(4096) if hasattr(p.stdout, "read1") else p.stdout.read(1)
            if not b:
                break
            with lock:
                buf.extend(b)

    threading.Thread(target=reader, daemon=True).start()

    def text():
        with lock:
            return ANSI.sub("", buf.decode("utf-8", "replace")).replace("\r", "")

    def wait_for(s, timeout=30):
        t0 = time.time()
        while time.time() - t0 < timeout:
            if s in text():
                return True
            time.sleep(0.1)
        return False

    def send_line(s):
        p.stdin.write((s + "\r").encode())
        p.stdin.flush()

    booted = console_login(send_line, lambda s, t: wait_for(s, t))
    results.append(Result("console_login_root", "accounts", booted, "" if booted else text()[-300:]))
    # Kernel log lines share the serial console; let DHCP finish so its message cannot land
    # inside a command's output (the network commands need the address anyway).
    wait_for("[dhcp]", 15)
    wait_for("[ipv6] global address", 10)
    results.append(Result("shell_prompt", "shell", booted, "" if booted else text()[-300:]))
    # (command, expected substring in the output that follows)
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
        ("cpuinfo", "CPUs:    2"),
        ("free", "Mem:"),
        ("dmesg | head -n 2", "kernel starting"),
        ("ps", "sh"),
        # /proc
        ("cat /proc/version", "MOS version"),
        ("grep MemTotal /proc/meminfo", "MemTotal:"),
        ("grep proc /proc/mounts", "proc /proc proc ro"),
        ("grep -c processor /proc/cpuinfo", "\n2\n"),
        ("head -n 1 /proc/self/status", "Name:\thead"),
        ("grep stack /proc/self/maps", "[stack]"),
        ("ls /proc", "self"),
        ("grep PPid /proc/1/status", "PPid:\t0"),
        ("export MOS_TEST=1; utest hello > /tmp/u.log; grep -c FAIL /tmp/u.log", "\n0\n"),
        # process model: fork/exec/signals run as a child of the shell; ^C sends SIGINT
        ("ptest > /tmp/p.log; grep -c FAIL /tmp/p.log", "\n0\n"),
        ("kill -l", "15 SIGTERM"),
        # users and permissions (root shell; passwords typed at the prompts, not echoed)
        ("id", "uid=0(root) gid=0(root)"),
        ("ls -l /etc/shadow", "-rw------- root   root"),
        ("su user -c id", "uid=1000(user) gid=100(users) groups=100(users),10(wheel)"),
        ("su user -c 'cat /etc/shadow'", "Permission denied"),
        ("passwd user", "password updated", [("New password:", "mos-pw-2"), ("Retype new password:", "mos-pw-2")]),
        ("login", "user@mos:/home/user", [("MOS login:", "user"), ("Password:", "mos-pw-2")]),
        ("whoami; cat /etc/shadow", "Permission denied"),
        ("su -c id", "authentication failure", [("Password:", "wrong-password")]),
        ("su -c id", "uid=0(root)", [("Password:", ROOT_PASSWORD)]),
        ("exit", "root@mos"),
        ("sleep 25", "^C", 1.0),
        ("echo status=$?", "status=130"),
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
        # SDK examples, compiled on the host with moscc / mosc++
        ("hello a b", "Hello from C on MOS"),
        ("hellocpp", "caught: exceptions work"),
        ("threads", "(correct)"),
        ("process", "said: message from child"),
        ("fileio", "fileio demo done"),
        ("memory", "mapped 8 MiB"),
        # networking (QEMU user network: host is 10.0.2.2; peers started by start_host_servers)
        ("ifconfig", "inet 10.0.2.15"),
        ("ping -c 2 10.0.2.2", "2 received"),
        ("ifconfig", "scope global (autoconf)"),
        ("ping6 -c 2 fec0::2", "2 received"),
        ("nslookup mos.test 10.0.2.2:%d" % DNS_PORT, "Address: 10.1.2.3"),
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
        if not booted:
            break
        mark = len(text())
        p.stdin.write((c + "\r").encode())
        p.stdin.flush()
        t0 = time.time()
        ok = False
        if interrupt_after is not None:   # type ^C (or the given key) while the command runs
            time.sleep(interrupt_after)
            p.stdin.write(key)
            p.stdin.flush()
        for prompt_text, answer in answers:   # answer interactive prompts (passwords...)
            t1 = time.time()
            while time.time() - t1 < 15 and prompt_text not in text()[mark:]:
                time.sleep(0.1)
            mark2 = len(text())
            send_line(answer)
            while len(text()) == mark2 and time.time() - t1 < 15:   # let the program read it
                time.sleep(0.05)
        while time.time() - t0 < (10 if interrupt_after is not None else 30):
            out = text()[mark:]
            # kernel log lines ("[net] ...") can land after the prompt; ignore them
            tail = "\n".join(l for l in out.rstrip().split("\n") if not l.startswith("[")).rstrip()
            if expect in out and (tail.endswith(("$", "#")) or c.endswith("&")):
                ok = True
                break
            time.sleep(0.1)
        results.append(Result("sh: " + c, "shell", ok, "" if ok else repr(text()[mark:][-200:])))
    if booted:
        check_inbound_tcp(results)
    p.stdin.write(b"poweroff 0\r")
    p.stdin.flush()
    try:
        code = p.wait(timeout=20)
    except subprocess.TimeoutExpired:
        p.kill()
        code = None
    results.append(Result("shell_poweroff", "shell", code == 1, "qemu exit %s" % code))
    open(os.path.join(build, "shell-session.log"), "w").write(text())


A64_QEMU = os.path.expanduser("~/mos-tools/root/usr/bin/qemu-system-aarch64")


def run_arm64(results):
    """AArch64 port: the kernel test boot on QEMU virt, then the Raspberry Pi 3 model (raspi3b)
    with the SD card root, a USB hub with keyboard, tablet and stick on DWC2, and a shell session."""
    out = os.path.join(ROOT, "build", "aarch64-debug")
    qemu = A64_QEMU if os.path.exists(A64_QEMU) else shutil.which("qemu-system-aarch64")
    r = subprocess.run(["make", "-s", "-j8", "arm64", os.path.join("build", "aarch64-debug", "disk.img"),
                        os.path.join("build", "aarch64-debug", "sd-qemu.img")], cwd=ROOT, capture_output=True, text=True)
    if r.returncode != 0 or not qemu:
        results.append(Result("arm64-build", "arm64", False, (r.stdout + r.stderr)[-400:] or "qemu-system-aarch64 missing"))
        return
    # 1. Kernel test suites on virt (4 cores, GICv2, virtio-mmio disk, network, ramfb, input).
    disk = os.path.join(WORK, "arm-virt.img")
    shutil.copyfile(os.path.join(out, "disk.img"), disk)
    log_path = os.path.join(out, "serial-arm64-virt.log")
    with open(log_path, "wb") as log:
        try:
            p = subprocess.run([qemu, "-M", "virt", "-cpu", "cortex-a53", "-smp", "4", "-m", "1024", "-nodefaults",
                                "-display", "none", "-semihosting", "-serial", "stdio", "-monitor", "none",
                                "-global", "virtio-mmio.force-legacy=false", "-kernel", os.path.join(out, "Image"),
                                "-append", "test", "-drive", "file=%s,format=raw,if=none,id=d0" % disk,
                                "-device", "virtio-blk-device,drive=d0", "-netdev", "user,id=n0",
                                "-device", "virtio-net-device,netdev=n0", "-device", "ramfb",
                                "-device", "virtio-keyboard-device", "-device", "virtio-tablet-device"],
                               stdout=log, stderr=subprocess.STDOUT, timeout=600)
            code = p.returncode
        except subprocess.TimeoutExpired:
            code = "timeout"
    text = open(log_path, errors="replace").read()
    for m in re.finditer(r"^(KTEST|UTEST|PTEST|GTEST) (\S+) (PASS|FAIL)", text, re.M):
        results.append(Result(m.group(2) + "@arm64", "arm64", m.group(3) == "PASS", ""))
    ok = code == 0 and "KTEST-DONE" in text and "KERNEL PANIC" not in text
    stages = ", ".join(re.findall(r"KTEST-STAGE (\S+ pass=\d+ fail=\d+)", text))
    results.append(Result("boot-arm64-virt", "arm64", ok, "exit %s; %s" % (code, stages)))

    # 2. Raspberry Pi 3: built-in device tree, BCM interrupt controllers, mailbox framebuffer,
    # SDHCI root file system, DWC2 USB. The mini UART console is QEMU's second serial port.
    sd = os.path.join(WORK, "arm-sd.img")
    stick = os.path.join(WORK, "arm-stick.img")
    shutil.copyfile(os.path.join(out, "sd-qemu.img"), sd)
    note = os.path.join(WORK, "usb-note.txt")
    open(note, "w").write("hello-from-usb-stick\n")
    subprocess.run([sys.executable, "tools/mkfat.py", stick + ".fat", "16384", "2048", "/NOTE.TXT=" + note],
                   cwd=ROOT, check=True, capture_output=True)
    subprocess.run([sys.executable, "tools/mkdisk.py", "--out", stick, "--size-mb", "16", "--part", "06:%s.fat:16384" % stick],
                   cwd=ROOT, check=True, capture_output=True)
    cmd = [qemu, "-M", "raspi3b", "-nodefaults", "-display", "none", "-monitor", "none",
           "-kernel", os.path.join(out, "Image"), "-serial", "null", "-serial", "stdio",
           "-drive", "file=%s,if=sd,format=raw" % sd,
           "-device", "usb-hub,bus=usb-bus.0,port=1", "-device", "usb-kbd,port=1.1", "-device", "usb-tablet,port=1.2",
           "-drive", "if=none,id=stick,format=raw,file=%s" % stick, "-device", "usb-storage,drive=stick,port=1.3"]
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    buf = bytearray()
    lock = threading.Lock()

    def reader():
        while True:
            b = p.stdout.read1(4096)
            if not b:
                break
            with lock:
                buf.extend(b)

    threading.Thread(target=reader, daemon=True).start()

    def txt():
        with lock:
            return ANSI.sub("", buf.decode("utf-8", "replace")).replace("\r", "")

    def wait_for(s, timeout=30, start=0):
        t0 = time.time()
        while time.time() - t0 < timeout:
            if s in txt()[start:]:
                return True
            time.sleep(0.1)
        return False

    def send_line(s):
        p.stdin.write((s + "\n").encode())
        p.stdin.flush()

    try:
        booted = console_login(send_line, lambda s, t: wait_for(s, t * 3))
        boot_log = txt()
        checks = [
            ("rpi3_boot", booted and "MOS: boot OK" in boot_log, "MOS: boot OK"),
            ("rpi3_irq_bcm2836", "BCM2836 local controller" in boot_log, "BCM2836/2835 interrupt controllers"),
            ("rpi3_smp", "[smp] 4 CPU(s) online" in boot_log, "4 cores via the spin table"),
            ("rpi3_framebuffer", "[boot] framebuffer" in boot_log, "mailbox framebuffer"),
            ("rpi3_sdhci_root", "root file system on mmcblk0p1" in boot_log, "SD card root (SDHCI)"),
            ("rpi3_usb_hub", "hub with 8 port(s)" in boot_log, "DWC2 root port, hub"),
            ("rpi3_usb_hid", "HID keyboard" in boot_log and "HID tablet" in boot_log, "keyboard and tablet behind the hub"),
            ("rpi3_usb_storage", "[block] usb0p1" in boot_log, "USB stick partitions read through DWC2 bulk transfers"),
        ]
        for name, ok, detail in checks:
            results.append(Result(name, "arm64", ok, detail))
        script = [
            ("uname -a", "aarch64"),
            ("cat /proc/cpuinfo | grep model", "Cortex-A53"),
            ("echo arm-persist > /root/arm.txt; cat /root/arm.txt", "arm-persist"),
            ("cat /mnt/usb0p1/NOTE.TXT", "hello-from-usb-stick"),
        ]
        for c, want in script:
            mark = len(txt())
            send_line(c)
            wait_for("# ", 20, mark + len(c) + 1)
            got = txt()[mark:]
            got = got[got.find(c) + len(c):] if c in got else got   # past the echoed command line
            results.append(Result("rpi3_shell: " + c, "arm64", booted and want in got and "not found" not in got,
                                  got.strip()[-120:].replace("\n", " / ")))
    finally:
        p.kill()
        p.wait()
        with open(os.path.join(out, "serial-rpi3.log"), "w") as f:
            f.write(txt())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", default="build/debug")
    ap.add_argument("--timeout", type=int, default=90, help="seconds without log output before a boot counts as hung")
    ap.add_argument("--no-host", action="store_true")
    ap.add_argument("--only", help="comma-separated parts to run (host, fsx, pc, q35, uefi, ramdisk, nvme, big, shell, crash, arm64)")
    a = ap.parse_args()
    build = os.path.join(ROOT, a.build)
    image = os.path.join(build, "mos-test.img")
    uefi = os.path.exists(OVMF_CODE)

    # Independent parts run at the same time, each with its own results and disk image. The
    # boots within one chain share an image and depend on each other: the boot counter must
    # advance from one to the next, whatever disk controller the image is attached to.
    def boot(img, label, results):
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
                    shutil.copyfile(os.path.join(WORK, log), os.path.join(build, log))

    def chain(name, labels, results):
        img = os.path.join(WORK, "mos-test-%s.img" % name)
        shutil.copyfile(image, img)
        for label in labels:
            boot(img, label, results)
        if len(labels) == 1:   # a single boot: nothing to compare
            return
        counts = []
        for label in labels:
            p = os.path.join(build, "serial-%s.log" % label)
            m = re.search(r"PERSIST-COUNT (\d+)", open(p, errors="replace").read()) if os.path.exists(p) else None
            counts.append(int(m.group(1)) if m else None)
        ok = None not in counts and all(counts[i + 1] == counts[i] + 1 for i in range(len(counts) - 1))
        results.append(Result("disk_persistence_reboot_%s" % name, "fs", ok, "%s: boot counts %s" % (", ".join(labels), counts)))

    global FSXTOOL
    tool = os.path.join(a.build, "host", "fsxtool")
    if subprocess.run(["make", "-s", tool], cwd=ROOT, capture_output=True).returncode == 0:
        FSXTOOL = os.path.join(ROOT, tool)
    cpus = CpuBudget(min(12, max(2, (os.cpu_count() or 2) * 3 // 4)))
    parts = []
    if not a.no_host and os.path.exists(os.path.join(ROOT, "tests", "host")):
        parts.append(("host", lambda r: run_host_tests(a.build, r)))
    if not a.no_host:
        parts.append(("fsx", run_fsx_tests))
    parts.append(("pc", lambda r: chain("pc", ["smp1", "smp4", "virtio", "ahci"], r)))
    parts.append(("q35", lambda r: chain("q35", ["e1000e", "q35"], r)))
    if uefi:
        parts.append(("uefi", lambda r: chain("uefi", ["uefi", "laptop"], r)))
        parts.append(("ramdisk", lambda r: chain("ramdisk", ["ramdisk"], r)))
        parts.append(("nvme", lambda r: chain("nvme", ["nvme", "nvme-reboot"], r)))
    parts.append(("big", lambda r: chain("big", ["big"], r)))
    parts.append(("shell", lambda r: run_shell_session(build, r)))
    parts.append(("shell", lambda r: run_power_sessions(build, r)))
    parts.append(("crash", lambda r: run_crash_recovery(build, r)))
    parts.append(("arm64", run_arm64))
    if a.only:
        parts = [p for p in parts if p[0] in a.only.split(",")]
    outcome = [[] for _ in parts]

    def run_part(i):
        try:
            with cpus.take({"shell": 2, "crash": 2, "arm64": 4}.get(parts[i][0], 0)):   # one 2-CPU machine each
                parts[i][1](outcome[i])
        except Exception as e:   # a crashed part is a failure, not a shorter report
            outcome[i].append(Result("part-" + parts[i][0], "runner", False, repr(e)))

    threads = [threading.Thread(target=run_part, args=(i,)) for i in range(len(parts))]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    results = [r for part in outcome for r in part]

    passed = sum(r.ok for r in results)
    failed = len(results) - passed
    lines = ["# MOS test report", "", "Generated %s" % time.strftime("%Y-%m-%d %H:%M:%S"), "",
             "| Test | Subsystem | Result | Details |", "|---|---|---|---|"]
    for r in results:
        lines.append("| %s | %s | %s | %s |" % (r.name, r.subsystem, "PASS" if r.ok else "**FAIL**",
                                               r.details.replace("|", "/")))
    lines += ["", "**%d passed, %d failed**" % (passed, failed)]
    report = "\n".join(lines) + "\n"
    open(os.path.join(build, "test-report.md"), "w").write(report)
    for r in results:
        print("%-4s %-10s %s %s" % ("PASS" if r.ok else "FAIL", r.subsystem, r.name, r.details))
    print("%d passed, %d failed" % (passed, failed))
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
