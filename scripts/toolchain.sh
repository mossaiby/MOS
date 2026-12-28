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
apt-get -o Acquire::ForceIPv4=true download lld-22 qemu-system-arm binutils-aarch64-linux-gnu \
    qemu-system-gui qemu-system-modules-opengl qemu-system-common \
    libgcc-$GCCV-dev-arm64-cross libstdc++-$GCCV-dev-arm64-cross qemu-efi-aarch64 \
    libgcc-$GCCV-dev-armhf-cross libstdc++-$GCCV-dev-armhf-cross
for d in *.deb; do dpkg -x "$d" "$DEST"; done
echo "ld.lld:              $(ls "$DEST"/usr/lib/llvm-22/bin/ld.lld)"
echo "qemu-system-aarch64: $(ls "$DEST"/usr/bin/qemu-system-aarch64)"
echo "libgcc (aarch64):    $(ls "$DEST"/usr/lib/gcc-cross/aarch64-linux-gnu/*/libgcc.a)"
echo "libgcc (armv7):      $(ls "$DEST"/usr/lib/gcc-cross/arm-linux-gnueabihf/*/libgcc.a)"
"$DEST"/usr/bin/qemu-system-aarch64 --version | head -1
