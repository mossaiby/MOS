#!/bin/bash
# Installs the AArch64 cross tools for MOS without root: downloads the Ubuntu packages
# (lld-22, qemu-system-arm with its GTK display modules, binutils-aarch64-linux-gnu) and unpacks them into
# ~/mos-tools/root, where mk/aarch64.mk looks for ld.lld and qemu-system-aarch64.
# The host clang (any recent version) compiles for --target=aarch64-none-elf as it is.
# Run inside WSL or Linux:  bash scripts/arm64-tools.sh
set -e
DEST=${A64_TOOLS:-$HOME/mos-tools/root}
DEBS=$(dirname "$DEST")/debs
mkdir -p "$DEST" "$DEBS"
cd "$DEBS"
apt-get -o Acquire::ForceIPv4=true download lld-22 qemu-system-arm binutils-aarch64-linux-gnu \
    qemu-system-gui qemu-system-modules-opengl   # the window (make run-arm64-gui); same build as qemu-system-arm
for d in *.deb; do dpkg -x "$d" "$DEST"; done
echo "ld.lld:              $(ls "$DEST"/usr/lib/llvm-22/bin/ld.lld)"
echo "qemu-system-aarch64: $(ls "$DEST"/usr/bin/qemu-system-aarch64)"
"$DEST"/usr/bin/qemu-system-aarch64 --version | head -1
