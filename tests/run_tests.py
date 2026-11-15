#!/usr/bin/env python3
"""MOS automated test runner.

1. Host unit tests (tests/host/*, built with the host compiler).
2. QEMU boot of the test image (boot flag bit 0): the kernel runs its KTEST
   suites, prints results on COM1 and exits QEMU through isa-debug-exit.

Writes build/<cfg>/test-report.md and exits non-zero on any failure."""
import argparse
import os
import re
import subprocess
import sys
import time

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


def run_qemu(image, smp, mem, timeout, log_path, extra, results, label):
    cmd = ["qemu-system-x86_64", "-machine", "pc", "-cpu", "qemu64,+apic", "-smp", str(smp), "-m", mem,
           "-drive", "file=%s,format=raw,if=ide" % image,
           "-serial", "file:" + log_path, "-display", "none", "-no-reboot",
           "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04"] + extra
    t0 = time.time()
    try:
        p = subprocess.run(cmd, timeout=timeout, capture_output=True, text=True)
        code = p.returncode
        timed_out = False
    except subprocess.TimeoutExpired:
        code = None
        timed_out = True
    dt = time.time() - t0
    log = open(log_path, errors="replace").read() if os.path.exists(log_path) else ""
    for m in re.finditer(r"^KTEST (\S+) (PASS|FAIL)", log, re.M):
        results.append(Result(m.group(1), "kernel", m.group(2) == "PASS",
                              "" if m.group(2) == "PASS" else "see %s" % log_path))
    panic = re.search(r"KERNEL PANIC: (.*)", log)
    ok = (code == 1) and "KTEST-DONE" in log and not panic
    detail = "%.1fs" % dt
    if timed_out:
        detail += ", timeout"
    if panic:
        detail += ", panic: " + panic.group(1).strip()
    if code not in (1, None):
        detail += ", qemu exit %s" % code
    results.append(Result("boot-" + label, "boot", ok, detail))


ANSI = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")


def run_shell_session(build, results):
    """Boot the normal image, drive /bin/sh over the serial console, check outputs."""
    import shutil
    import threading
    src = os.path.join(build, "mos.img")
    img = os.path.join(build, "mos-shelltest.img")
    if not os.path.exists(src):
        results.append(Result("shell-image", "shell", False, "mos.img missing"))
        return
    shutil.copyfile(src, img)
    cmd = ["qemu-system-x86_64", "-machine", "pc", "-smp", "2", "-m", "512M",
           "-drive", "file=%s,format=raw,if=ide" % img, "-serial", "stdio", "-display", "none",
           "-no-reboot", "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04"]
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

    booted = wait_for("$ ", 60)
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
        ("ps", "sh"),
        ("export MOS_TEST=1; utest hello > /tmp/u.log; grep -c FAIL /tmp/u.log", "\n0\n"),
        # SDK examples, compiled on the host with moscc / mosc++
        ("hello a b", "Hello from C on MOS"),
        ("hellocpp", "caught: exceptions work"),
        ("threads", "(correct)"),
        ("process", "said: message from child"),
        ("files", "files demo done"),
        ("memory", "mapped 8 MiB"),
    ]
    for c, expect in script:
        if not booted:
            break
        mark = len(text())
        p.stdin.write((c + "\r").encode())
        p.stdin.flush()
        t0 = time.time()
        ok = False
        while time.time() - t0 < 30:
            out = text()[mark:]
            if expect in out and out.rstrip().endswith("$"):
                ok = True
                break
            time.sleep(0.1)
        results.append(Result("sh: " + c, "shell", ok, "" if ok else repr(text()[mark:][-200:])))
    p.stdin.write(b"poweroff 0\r")
    p.stdin.flush()
    try:
        code = p.wait(timeout=20)
    except subprocess.TimeoutExpired:
        p.kill()
        code = None
    results.append(Result("shell_poweroff", "shell", code == 1, "qemu exit %s" % code))
    open(os.path.join(build, "shell-session.log"), "w").write(text())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", default="build/debug")
    ap.add_argument("--timeout", type=int, default=120)
    ap.add_argument("--no-host", action="store_true")
    a = ap.parse_args()
    build = os.path.join(ROOT, a.build)
    results = []
    if not a.no_host and os.path.exists(os.path.join(ROOT, "tests", "host")):
        run_host_tests(a.build, results)
    image = os.path.join(build, "mos-test.img")
    for smp in (1, 4):
        run_qemu(image, smp, "512M", a.timeout, os.path.join(build, "serial-smp%d.log" % smp), [], results,
                 "smp%d" % smp)

    run_shell_session(build, results)

    # Disk persistence: both boots used the same image; the boot counter must have advanced.
    counts = []
    for smp in (1, 4):
        p = os.path.join(build, "serial-smp%d.log" % smp)
        m = re.search(r"PERSIST-COUNT (\d+)", open(p, errors="replace").read()) if os.path.exists(p) else None
        counts.append(int(m.group(1)) if m else None)
    ok = None not in counts and counts[1] == counts[0] + 1
    results.append(Result("disk_persistence_reboot", "fs", ok, "boot counts %s" % counts))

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
