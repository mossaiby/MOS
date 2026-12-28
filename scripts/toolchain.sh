#!/bin/bash
# Installs the tools MOS needs for every architecture. Run inside WSL or Linux:
#   bash scripts/toolchain.sh
#
# x86_64: the distribution's gcc, g++, nasm, binutils and qemu-system-x86 (installed with apt,
#   which needs root; this script only checks that they are there).
# aarch64: downloads Ubuntu packages and unpacks them without root into ~/mos-tools/root, where
#   mk/arch/aarch64.mk looks: ld.lld, qemu-system-aarch64 with its GTK and virtio-gpu display modules, GCC's
#   AArch64 runtime archives (libgcc, libgcc_eh, libsupc++) and the AAVMF UEFI firmware.
#   The host clang (any recent version) compiles for --target=aarch64-none-elf as it is.
# armv7: qemu-system-arm (the same package) and GCC's 32-bit ARM hard-float runtime archives
#   (libgcc-N-dev-armhf-cross, libstdc++-N-dev-armhf-cross); clang --target=armv7a-none-eabihf.
set -e
for t in gcc g++ nasm ld objcopy qemu-system-x86_64 clang python3; do
    command -v "$t" >/dev/null || echo "missing: $t (sudo apt install gcc g++ nasm binutils qemu-system-x86 clang python3)"
done

DEST=${TOOLS:-$HOME/mos-tools/root}   # the same TOOLS variable as mk/arch/aarch64.mk
DEBS=$(dirname "$DEST")/debs
GCCV=${GCCV:-15}
mkdir -p "$DEST" "$DEBS"
cd "$DEBS"
LOG=$(dirname "$DEST")/toolchain.log
: > "$LOG"
# One package at a time, so a single missing version (a stale apt index gives 404s) does not stop
# the rest; packages already downloaded are kept.
failed=""
for pkg in lld-22 qemu-system-arm binutils-aarch64-linux-gnu \
    qemu-system-gui qemu-system-modules-opengl qemu-system-common \
    libgcc-$GCCV-dev-arm64-cross libstdc++-$GCCV-dev-arm64-cross qemu-efi-aarch64 \
    libgcc-$GCCV-dev-armhf-cross libstdc++-$GCCV-dev-armhf-cross; do
    if ls "${pkg}"_*.deb >/dev/null 2>&1; then echo "have: $pkg" | tee -a "$LOG"; continue; fi
    if apt-get -o Acquire::ForceIPv4=true download "$pkg" >>"$LOG" 2>&1; then
        echo "got:  $pkg" | tee -a "$LOG"
    else
        echo "FAILED: $pkg" | tee -a "$LOG"; failed="$failed $pkg"
    fi
done
if [ -n "$failed" ]; then
    echo "could not download:$failed" | tee -a "$LOG"
    echo "  (details in $LOG; a 404 means the apt index is stale: run 'sudo apt-get update' and retry)"
fi
for d in *.deb; do dpkg -x "$d" "$DEST"; done
set +e
echo "ld.lld:              $(ls "$DEST"/usr/lib/llvm-22/bin/ld.lld)"
echo "qemu-system-aarch64: $(ls "$DEST"/usr/bin/qemu-system-aarch64)"
echo "libgcc (aarch64):    $(ls "$DEST"/usr/lib/gcc-cross/aarch64-linux-gnu/*/libgcc.a)"
echo "libgcc (armv7):      $(ls "$DEST"/usr/lib/gcc-cross/arm-linux-gnueabihf/*/libgcc.a)"
"$DEST"/usr/bin/qemu-system-aarch64 --version | head -1
