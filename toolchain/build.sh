#!/bin/sh
# Build the GNU toolchain for MOS (see toolchain/README):
#
#   toolchain/build.sh [STEP...]       steps: cross-binutils cross-gcc native-binutils native-gcc
#                                      (default: all, in that order)
#
# Environment: ARCH (x86_64), TC_WORK (build/toolchain; sources from
# scripts/fetch-toolchain.sh $TC_WORK), OUT (the MOS build directory with devroot/,
# default build/$ARCH-debug), JOBS (nproc).
#   $TC_WORK/cross     the cross toolchain ($TARGET-gcc, ...) that runs on the build machine
#   $TC_WORK/sysroot   MOS headers and libraries it compiles against (a copy of $OUT/devroot)
#   $TC_WORK/native    binutils and gcc that run on MOS, installed under /usr
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
ARCH=${ARCH:-x86_64}
case $ARCH in x86_64) TARGET=x86_64-pc-mos ;; aarch64) TARGET=aarch64-unknown-mos ;; esac
TC_WORK=${TC_WORK:-$root/build/toolchain}
OUT=${OUT:-$root/build/$ARCH-debug}
JOBS=${JOBS:-$(nproc)}
src=$TC_WORK/src
BINUTILS=binutils-2.44 GCC=gcc-15.2.0
cross=$TC_WORK/cross
sysroot=$TC_WORK/sysroot
native=$TC_WORK/native
# a plain PATH: configure scripts choke on Windows directories with spaces (WSL)
export PATH=$cross/bin:/usr/local/bin:/usr/bin:/bin
export LC_ALL=C
# GCC 15 is C++17 code: newer host compilers default to C++20 (char8_t breaks libcody)
HOST_CXX="g++ -std=gnu++17"

log() { echo "toolchain: $*"; }
run() { # dir logname command...
    d=$1 l=$2; shift 2
    mkdir -p "$d"
    ( cd "$d" && "$@" ) >"$d/$l.log" 2>&1 || { log "failed: see $d/$l.log"; tail -20 "$d/$l.log"; exit 1; }
}

COMMON="--disable-nls --disable-werror"
GCC_OPTS="--enable-languages=c,c++ --enable-initfini-array --disable-shared --enable-threads=posix --disable-multilib
          --disable-libssp --disable-libquadmath --disable-libgomp --disable-libsanitizer --disable-libvtv
          --disable-libitm --disable-libatomic --disable-lto --disable-bootstrap --enable-default-pie
          --disable-libstdcxx-pch --enable-cxx-flags=-ffunction-sections --with-system-zlib=no"

sysroot() {
    [ -d "$OUT/devroot/usr/lib" ] || { log "no $OUT/devroot: run make ARCH=$ARCH tcc first"; exit 1; }
    rm -rf "$sysroot"; mkdir -p "$sysroot"
    cp -r "$OUT/devroot/usr" "$sysroot/"
    rm -rf "$sysroot/usr/src" "$sysroot/usr/share"
}

cross_binutils() {
    log "cross binutils ($TARGET)"
    b=$TC_WORK/b-binutils-cross
    run "$b" configure "$src/$BINUTILS/configure" --target=$TARGET --prefix="$cross" --with-sysroot="$sysroot" \
        $COMMON --disable-gdb --disable-gdbserver --disable-gprofng --disable-sim
    run "$b" make make -j"$JOBS"
    run "$b" install make install
}

cross_gcc() {
    log "cross gcc ($TARGET)"
    sysroot
    b=$TC_WORK/b-gcc-cross
    run "$b" configure env CXX="$HOST_CXX" "$src/$GCC/configure" --target=$TARGET --prefix="$cross" --with-sysroot="$sysroot" \
        $COMMON $GCC_OPTS
    run "$b" make make -j"$JOBS" all-gcc all-target-libgcc ${CXX_LIBS-all-target-libstdc++-v3}
    run "$b" install make install-gcc install-target-libgcc ${CXX_LIBS-install-target-libstdc++-v3}
    # fixincludes freezes copies of MOS libc headers (stdio.h) that then hide later libc changes
    find "$cross/lib/gcc/$TARGET" -path '*/include-fixed/*' ! -name README ! -name limits.h ! -name syslimits.h -delete
}

# Programs for MOS: static, by the cross compiler
NATIVE_ENV="CC=$TARGET-gcc CXX=$TARGET-g++ AR=$TARGET-ar RANLIB=$TARGET-ranlib CFLAGS=-O2 CXXFLAGS=-O2"

native_binutils() {
    log "binutils for MOS"
    b=$TC_WORK/b-binutils-native
    run "$b" configure env $NATIVE_ENV "$src/$BINUTILS/configure" --host=$TARGET --target=$TARGET --prefix=/usr \
        --with-sysroot=/ $COMMON --disable-gdb --disable-gdbserver --disable-gprofng --disable-sim \
        --disable-plugins --disable-shared --enable-static --without-zstd --without-debuginfod --disable-libctf
    run "$b" make make -j"$JOBS" all-binutils all-gas all-ld
    rm -rf "$native/binutils"
    run "$b" install make DESTDIR="$native/binutils" install-binutils install-gas install-ld
}

native_gcc() {
    log "gcc for MOS"
    b=$TC_WORK/b-gcc-native
    run "$b" configure env $NATIVE_ENV CXX_FOR_BUILD="$HOST_CXX" "$src/$GCC/configure" --build="$(sh "$src/$GCC/config.guess")" \
        --host=$TARGET --target=$TARGET --prefix=/usr --with-sysroot=/ --with-build-sysroot="$sysroot" \
        $COMMON $GCC_OPTS --disable-plugin --enable-host-pie
    run "$b" make make -j"$JOBS" all-gcc
    rm -rf "$native/gcc"
    run "$b" install make DESTDIR="$native/gcc" install-gcc
}

# The tree the image takes with GCC=1: binutils and gcc for MOS, stripped, without docs or
# cross-target leftovers; the image's own libc and headers come from the devroot.
stage() {
    log "stage $native/root"
    rm -rf "$native/root"
    mkdir -p "$native/root"
    for d in "$native/binutils" "$native/gcc"; do [ -d "$d" ] && cp -a "$d/." "$native/root/"; done
    r=$native/root/usr
    # usr/$TARGET/bin repeats usr/bin (gcc finds as and ld on PATH); libbfd and friends are for gdb-style tools
    rm -rf "$r/share" "$r/include" "$r/lib/bfd-plugins" "$r/$TARGET" "$r"/lib/libbfd.* "$r"/lib/libopcodes.* "$r"/lib/libsframe.* "$r"/lib/libctf*
    rm -f "$r/bin/ld.bfd" "$r/bin/$TARGET"-* "$r"/bin/gcov* && rm -rf "$r/libexec/gcc/$TARGET"/*/install-tools "$r/lib/gcc/$TARGET"/*/install-tools
    find "$r/lib/gcc" -path "*/include-fixed/*" ! -name README ! -name limits.h ! -name syslimits.h -delete 2>/dev/null || true
    # the target libraries come from the cross build: libgcc and crt files next to cc1, libstdc++
    # in /usr/lib and its headers in /usr/include/c++ where the native g++ looks for them
    if [ -d "$native/gcc" ]; then
        v=$(ls "$cross/lib/gcc/$TARGET")
        mkdir -p "$r/lib/gcc/$TARGET/$v" "$r/include"
        cp "$cross/lib/gcc/$TARGET/$v"/*.a "$r/lib/gcc/$TARGET/$v/"  # MOS programs start from libc's crt0.o only
        cp "$cross/$TARGET/lib/libstdc++.a" "$cross/$TARGET/lib/libsupc++.a" "$r/lib/"
        cp -r "$cross/$TARGET/include/c++" "$r/include/"
        "$TARGET-strip" -g "$r"/lib/*.a "$r/lib/gcc/$TARGET/$v"/*.a
    fi
    # only programs: on a Windows-mounted tree every file looks executable
    find "$r/bin" "$r/libexec" -type f 2>/dev/null | while read -r f; do
        "$TARGET-strip" "$f" 2>/dev/null || true
    done
    du -sh "$native/root" >&2
}

steps=${*:-cross-binutils cross-gcc native-binutils native-gcc stage}
for s in $steps; do
    case $s in
        sysroot) sysroot ;;
        cross-binutils) [ -d "$sysroot" ] || sysroot; cross_binutils ;;
        cross-gcc) cross_gcc ;;
        native-binutils) native_binutils ;;
        native-gcc) native_gcc ;;
        stage) stage ;;
        *) log "unknown step $s"; exit 1 ;;
    esac
done
log "done: $steps"
