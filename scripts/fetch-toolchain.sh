#!/bin/sh
# Fetch, verify, unpack and patch the GNU toolchain sources for MOS (binutils, GCC and GCC's
# prerequisites GMP, MPFR, MPC, isl). The upstream trees are not kept in git: only the MOS
# patches in toolchain/patches/ are.
#
#   scripts/fetch-toolchain.sh [WORKDIR]
#
# Tarballs already in build/toolchain-src/ are used as they are; missing ones are downloaded
# from ftp.gnu.org / gcc.gnu.org. Signed tarballs are checked with gpg against
# build/toolchain-src/gnu-keyring.gpg (https://ftp.gnu.org/gnu/gnu-keyring.gpg), the
# prerequisites against GCC's contrib/prerequisites.sha512. Unpacked and patched trees go to
# WORKDIR/src (default build/toolchain; a Linux file system is much faster than /mnt/*).
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
dl=$root/build/toolchain-src
work=${1:-$root/build/toolchain}
src=$work/src

BINUTILS=binutils-2.44
GCC=gcc-15.2.0
GMP=gmp-6.2.1 MPFR=mpfr-4.1.0 MPC=mpc-1.2.1 ISL=isl-0.24

mkdir -p "$dl" "$src"
fetch() { # url file
    [ -f "$dl/$2" ] || curl -fL --retry 3 -o "$dl/$2.part" "$1" && { [ -f "$dl/$2" ] || mv "$dl/$2.part" "$dl/$2"; }
}
fetch https://ftp.gnu.org/gnu/gnu-keyring.gpg gnu-keyring.gpg
for f in $BINUTILS.tar.xz $BINUTILS.tar.xz.sig; do fetch https://ftp.gnu.org/gnu/binutils/$f $f; done
for f in $GCC.tar.xz $GCC.tar.xz.sig; do fetch https://ftp.gnu.org/gnu/gcc/$GCC/$f $f; done
for f in $GMP.tar.bz2 $MPFR.tar.bz2 $MPC.tar.gz $ISL.tar.bz2; do
    fetch https://gcc.gnu.org/pub/gcc/infrastructure/$f $f
done

for t in $BINUTILS.tar.xz $GCC.tar.xz; do
    gpg -q --no-default-keyring --keyring "$dl/gnu-keyring.gpg" --verify "$dl/$t.sig" "$dl/$t" 2>/dev/null \
        || { echo "fetch-toolchain: bad signature: $t" >&2; exit 1; }
    echo "fetch-toolchain: $t: good signature"
done

# Unpack (and patch) into a scratch directory and move the tree into place only when complete,
# so an interrupted run never leaves a partial tree that later runs would take as done.
unpack() { # tarball dir [patch-set]
    [ -d "$src/$2" ] && return 0
    echo "fetch-toolchain: unpacking $1"
    tmp=$src/.unpack-$2
    rm -rf "$tmp"
    mkdir -p "$tmp"
    tar -C "$tmp" -xf "$dl/$1"
    if [ -n "${3-}" ] && [ -d "$root/toolchain/patches/$3" ]; then
        for p in "$root/toolchain/patches/$3"/*.patch; do
            [ -f "$p" ] || continue
            echo "fetch-toolchain: applying $(basename "$p")"
            patch -s -d "$tmp/$2" -p1 < "$p"
        done
    fi
    mv "$tmp/$2" "$src/$2"
    rmdir "$tmp"
}
unpack $BINUTILS.tar.xz $BINUTILS binutils
unpack $GCC.tar.xz $GCC gcc

# the prerequisites, checked against the list GCC ships
for t in $GMP.tar.bz2 $MPFR.tar.bz2 $MPC.tar.gz $ISL.tar.bz2; do
    want=$(awk -v f="$t" '$2 == f { print $1 }' "$src/$GCC/contrib/prerequisites.sha512")
    got=$(sha512sum "$dl/$t" | cut -d' ' -f1)
    [ -n "$want" ] && [ "$want" = "$got" ] || { echo "fetch-toolchain: bad checksum: $t" >&2; exit 1; }
    echo "fetch-toolchain: $t: checksum ok"
done
for d in $GMP:gmp $MPFR:mpfr $MPC:mpc $ISL:isl; do
    n=${d%%:*} l=${d##*:}
    case $n in mpc-*) t=$n.tar.gz ;; *) t=$n.tar.bz2 ;; esac
    unpack $t $n
    ln -sfn "../$n" "$src/$GCC/$l"
    # their own config.sub predates the mos system name: take GCC's patched one
    find "$src/$n" -name config.sub -exec cp "$src/$GCC/config.sub" {} \;
done
echo "fetch-toolchain: sources ready in $src"
